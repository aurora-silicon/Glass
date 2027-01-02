#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Bind fresh DXVK builds to their inputs and the installed shader compiler."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def file_record(path):
    invoked = str(Path(path).absolute())
    path = Path(path).resolve(strict=True)
    return {"path": str(path), "invoked_as": invoked,
            "size": path.stat().st_size, "sha256": digest(path)}


def executable(value):
    found = shutil.which(value)
    if not found:
        raise ValueError(f"executable unavailable: {value}")
    return str(Path(found).resolve(strict=True))


def shader_compiler(toolchains):
    explicit = os.environ.get("GLSLANG")
    if explicit is not None:
        return executable(explicit)  # An invalid explicit choice never falls back.
    for name in ("glslang", "glslangValidator"):
        local = toolchains / "glslang-native" / "bin" / name
        if local.is_file() and os.access(local, os.X_OK):
            return executable(str(local))
    for name in ("glslang", "glslangValidator"):
        if shutil.which(name):
            return executable(name)
    raise ValueError("no installed glslang; set GLSLANG to an existing executable")


def git(source, *args):
    return subprocess.check_output(["git", "-C", str(source), *args], text=True).strip()


def snapshot(args):
    port = Path(__file__).resolve().parent
    toolchains = Path(args.toolchains).resolve(strict=True)
    source = Path(args.source).resolve(strict=True)
    triple = "aarch64-w64-mingw32" if args.arch == "arm64" else "x86_64-w64-mingw32"
    if os.environ.get("CCACHE"):
        raise ValueError("unset CCACHE: a cached compiler result is not part of this build receipt")
    compiler = shader_compiler(toolchains)
    version = subprocess.check_output([compiler, "--version"], text=True,
                                      stderr=subprocess.STDOUT).strip()
    tools = {"glslang": file_record(compiler)}
    tools["glslang"]["version"] = version
    for name in ("clang", "clang++", "windres"):
        tools[name + "-target-wrapper"] = file_record(toolchains / "llvm-mingw/bin" / f"{triple}-{name}")
    for name in ("clang", "ld.lld", "lld-link", "llvm-ar", "llvm-ranlib", "llvm-dlltool"):
        tools[name] = file_record(executable(str(toolchains / "llvm-mingw/bin" / name)))
    configs = [file_record(p) for p in sorted((toolchains / "llvm-mingw/bin").glob("*.cfg"))]
    for name in ("libclang-cpp.dylib", "libLLVM.dylib"):
        library = toolchains / "llvm-mingw/lib" / name
        if library.exists():
            tools[name] = file_record(library)
    for assignment in args.tool:
        name, value = assignment.split("=", 1)
        tools[name] = file_record(executable(value))
    inputs = [Path(args.script), Path(args.cross), Path(__file__)]
    if args.variant == "umd":
        inputs += sorted(p for p in (port / "patches").glob("*.patch")
                         if p.name != "0024-rgb10-scanout-primaries.patch"
                         or os.environ.get("ASI_J416S_PANEL", "0") not in ("", "0"))
    return {
        "schema": "aurora-dxvk-build-inputs-v1", "architecture": args.arch,
        "variant": args.variant, "source": {"path": str(source),
        "commit": git(source, "rev-parse", "HEAD"),
        "submodules": git(source, "submodule", "status", "--recursive")},
        "inputs": [file_record(p) for p in inputs], "tools": tools,
        "compiler_configs": configs,
        "tool_scope": "executable/wrapper bytes and compiler configs; interpreter packages and sysroot are not hermetically reconstructed",
        "wrap_mode": "nodownload", "build_type": "release", "ndebug": True,
    }


def write_json(path, value):
    Path(path).write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")


def prepare(args):
    scratch = Path(args.scratch)
    if scratch.exists() and any(scratch.iterdir()):
        raise ValueError(f"scratch must be empty: {scratch}; cached builds are not source proof")
    scratch.mkdir(parents=True, exist_ok=True)
    before = snapshot(args)
    # Meson's find_program('glslang', 'glslangValidator') must use this exact
    # executable, including on a host with another compiler earlier on PATH.
    compiler = before["tools"]["glslang"]["path"]
    if any(c in compiler + args.toolchains for c in "\n\r'\\"):
        raise ValueError("toolchain paths contain unsupported Meson string characters")
    cross = Path(args.cross).read_text().replace("$TOOLCHAINS", str(Path(args.toolchains).resolve()))
    cross = cross.replace("[binaries]", f"[binaries]\nglslang = '{compiler}'\nglslangValidator = '{compiler}'", 1)
    resolved = scratch / f"cross-{args.arch}.txt"
    resolved.write_text(cross)
    before["resolved_cross"] = file_record(resolved)
    write_json(scratch / "build-inputs.json", before)
    print(f"Shader compiler: {compiler}\n{before['tools']['glslang']['version']}")


def finalize(args):
    scratch = Path(args.scratch)
    before = json.loads((scratch / "build-inputs.json").read_text())
    now = snapshot(args)
    now["resolved_cross"] = file_record(scratch / f"cross-{args.arch}.txt")
    if now != before:
        raise ValueError("build inputs changed during compilation; refusing provenance receipt")
    out = Path(args.output)
    outputs = {str(p.relative_to(out)): file_record(p) for folder in ("bin", "symbols")
               for p in sorted((out / folder).glob("*.dll"))}
    if not outputs:
        raise ValueError("no DXVK outputs to bind")
    receipt = {"schema": "aurora-dxvk-build-receipt-v1", "inputs": before,
               "outputs": outputs, "proof": "build/link/import/export only; hardware unqualified"}
    write_json(out / "BUILD-RECEIPT.json", receipt)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("prepare", "finalize"))
    for name in ("source", "toolchains", "cross", "script", "scratch", "variant"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--arch", choices=("arm64", "x64"), required=True)
    parser.add_argument("--tool", action="append", default=[])
    parser.add_argument("--output")
    args = parser.parse_args()
    try:
        (prepare if args.action == "prepare" else finalize)(args)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(2, f"DXVK provenance refused: {error}\n")


if __name__ == "__main__":
    main()
