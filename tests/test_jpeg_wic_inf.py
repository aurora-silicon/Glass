#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""AppleJpeg.inx must register the WIC JPEG decoder plug-in exactly as DllRegisterServer does.

The driver package installs AuroraJpegWic.dll into the DriverStore (%13%) and
writes the exact HKLM COM/WIC registry entries that ``regsvr32 AuroraJpegWic.dll``
would write. Both descriptions — AppleJpeg.inx and DllRegisterServer() in
wic/AuroraJpegWic.cpp — are parsed here and compared byte-for-byte as registry
contents: any drift in GUIDs, patterns, masks, pixel formats, extensions, MIME
types, flags, or DriverStore isolation fails the test.
"""

from __future__ import annotations

import importlib.util
import re
import sys
import unittest
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
INX = REPO / "drivers/AppleJpeg/AppleJpeg.inx"
CPP = REPO / "drivers/AppleJpeg/wic/AuroraJpegWic.cpp"
HEADER = REPO / "drivers/AppleJpeg/wic/AuroraJpegWic.h"
DLL = r"%13%\AuroraJpegWic.dll"

# Canonical Windows SDK WIC GUIDs (wincodec.h), formatted as StringFromGUID2 produces.
SDK_GUIDS = {
    "GUID_ContainerFormatJpeg": "{19E4A5AA-5662-4FC5-A0C0-1758028E1057}",
    "GUID_WICPixelFormat24bppBGR": "{6FDDC324-4E03-4BFE-B185-3D77768DC90C}",
    "GUID_WICPixelFormat8bppGray": "{6FDDC324-4E03-4BFE-B185-3D77768DC908}",
    "CATID_WICBitmapDecoders": "{7ED96837-96F0-4812-B211-F13C24117ED3}",
}

# One registry value: (type, contents). Keys and value names are compared in lower case, as Windows does.
Registry = dict[tuple[str, str], tuple[str, object]]


def _parse_c_guid(body: str) -> str:
    nums = [int(x, 0) for x in re.findall(r"0x[0-9a-fA-F]+|\d+", body)]
    assert len(nums) == 11, f"expected 11 GUID integers, got {nums!r}"
    val = uuid.UUID(
        fields=(
            nums[0],
            nums[1],
            nums[2],
            nums[3],
            nums[4],
            int.from_bytes(bytes(nums[5:]), "big"),
        )
    )
    return "{" + str(val).upper() + "}"


def _unescape_c_wide(literal: str) -> str:
    return literal.replace(r"\\", "\\").replace(r"\"", '"')


def _parse_source_guids(cpp_text: str, hdr_text: str) -> dict[str, str]:
    guids = dict(SDK_GUIDS)
    pattern = re.compile(
        r"static\s+const\s+GUID\s+(\w+)\s*=\s*\{\s*([^;]+?)\s*\}\s*;",
        re.S,
    )
    for src in (hdr_text, cpp_text):
        for name, body in pattern.findall(src):
            guids[name] = _parse_c_guid(body)
    return guids


def _parse_byte_arrays(block: str) -> dict[str, bytes]:
    arrays: dict[str, bytes] = {}
    for name, body in re.findall(r"(\w+)\[\]\s*=\s*\{([^}]+)\}", block):
        vals = [int(x, 0) for x in body.split(",") if x.strip()]
        arrays[name] = bytes(vals)
    return arrays


def _resolve_string_expr(expr: str, constants: dict[str, str]) -> str:
    expr = expr.strip()
    if expr == "nullptr":
        return ""
    if expr in constants:
        return constants[expr]
    m = re.fullmatch(r'L"((?:[^"\\]|\\.)*)"', expr)
    if m:
        return _unescape_c_wide(m.group(1))
    raise AssertionError(f"unsupported string expression in DllRegisterServer: {expr!r}")


def _resolve_dword_expr(expr: str, arrays: dict[str, bytes]) -> int:
    expr = expr.strip()
    m = re.fullmatch(r"sizeof\((\w+)\)", expr)
    if m:
        return len(arrays[m.group(1)])
    return int(expr, 0)


def registry_from_source(cpp_text: str, hdr_text: str) -> Registry:
    guids = _parse_source_guids(cpp_text, hdr_text)
    str_consts: dict[str, str] = {"File": DLL}
    for name, val in re.findall(r'static\s+const\s+wchar_t\s+(\w+)\[\]\s*=\s*L"((?:[^"\\]|\\.)*)"\s*;', cpp_text):
        str_consts[name] = _unescape_c_wide(val)

    base = str_consts["kClasses"]
    m_fn = re.search(r"STDAPI\s+DllRegisterServer\(\)\n\{(.*?)\n\}", cpp_text, re.S)
    assert m_fn is not None, "DllRegisterServer() not found in AuroraJpegWic.cpp"
    body = m_fn.group(1)

    arrays = _parse_byte_arrays(body)
    want: Registry = {}

    # Walk each Key declaration and its member calls in order.
    key_paths: dict[str, str] = {}
    key_touched: set[str] = set()
    key_decl = re.compile(
        r'Key\s+(\w+)\(\s*Path\(\s*(\w+)(?:\s*,\s*L"((?:[^"\\]|\\.)*)"(?:\s*,\s*&(\w+))?)?\s*\)\s*,\s*&Status\s*\)\s*;'
    )
    text_call = re.compile(r'^(\w+)\.Text\(\s*([^,]+?)\s*,\s*(.+?)\s*\)\s*;$')
    id_call = re.compile(r'^(\w+)\.Id\(\s*([^,]+?)\s*,\s*(\w+)\s*\)\s*;$')
    num_call = re.compile(r'^(\w+)\.Number\(\s*([^,]+?)\s*,\s*(.+?)\s*\)\s*;$')
    set_call = re.compile(
        r'^(\w+)\.Set\(\s*([^,]+?)\s*,\s*(REG_\w+)\s*,\s*(\w+)\s*,\s*sizeof\((\w+)\)\s*\)\s*;$'
    )

    for raw_line in body.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("//") or line.startswith("/*"):
            continue
        m = key_decl.search(line)
        if m:
            var, cls_name, below, last_name = m.groups()
            sub = _unescape_c_wide(below) if below else ""
            tail = guids[last_name] if last_name else ""
            key_paths[var] = (base + guids[cls_name] + sub + tail).lower()
            continue
        m = text_call.search(line)
        if m:
            var, val_name_expr, val_expr = m.groups()
            key = key_paths[var]
            vname = _resolve_string_expr(val_name_expr, str_consts).lower()
            vdata = _resolve_string_expr(val_expr, str_consts)
            want[(key, vname)] = ("sz", vdata)
            key_touched.add(var)
            continue
        m = id_call.search(line)
        if m:
            var, val_name_expr, guid_name = m.groups()
            key = key_paths[var]
            vname = _resolve_string_expr(val_name_expr, str_consts).lower()
            want[(key, vname)] = ("sz", guids[guid_name])
            key_touched.add(var)
            continue
        m = num_call.search(line)
        if m:
            var, val_name_expr, num_expr = m.groups()
            key = key_paths[var]
            vname = _resolve_string_expr(val_name_expr, str_consts).lower()
            want[(key, vname)] = ("dword", _resolve_dword_expr(num_expr, arrays))
            key_touched.add(var)
            continue
        m = set_call.search(line)
        if m:
            var, val_name_expr, reg_type, arr_name, sz_name = m.groups()
            assert reg_type == "REG_BINARY", f"unexpected reg type {reg_type}"
            assert arr_name == sz_name
            key = key_paths[var]
            vname = _resolve_string_expr(val_name_expr, str_consts).lower()
            want[(key, vname)] = ("binary", arrays[arr_name])
            key_touched.add(var)
            continue
        m_any = re.match(r"^(\w+)\.", line)
        if m_any and m_any.group(1) in key_paths:
            raise AssertionError(f"unrecognized Key call in DllRegisterServer: {line!r}")

    # Keys constructed with no values set (Formats\{GUID}) are KEYONLY entries.
    for var, key in key_paths.items():
        if var not in key_touched:
            want[(key, "")] = ("key", None)

    return want


def _catalog_tool():
    path = REPO / "tools/internal/driver/batch-sign-and-catalog.py"
    spec = importlib.util.spec_from_file_location("jpeg_inf_catalog_tool", path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def registry_from_inf(path: Path) -> tuple[Registry, dict[str, list[str]]]:
    tool = _catalog_tool()
    sections: dict[str, list[str]] = {}
    current: list[str] = []
    for line in tool._logical_inf_lines(tool._decode_inf_bytes(path.read_bytes())):
        if line.startswith("[") and line.endswith("]"):
            current = sections.setdefault(line[1:-1].lower(), [])
        else:
            current.append(line)
    strings = tool.parse_inf(path).strings
    install = dict(re.split(r"\s*=\s*", line, maxsplit=1) for line in sections["applejpeg_install.nt"])
    got: Registry = {}
    for name in re.split(r"\s*,\s*", install["AddReg"]):
        for line in sections[name.lower()]:
            f = [
                tool._unquote_inf_value(tool._expand_inf_strings(x, strings))
                for x in tool._split_csv_respecting_quotes(line)
            ]
            assert f[0] == "HKLM", line
            key = f[1].lower()
            value = (f[2] if len(f) > 2 else "").lower()
            flags = int(f[3], 0) if len(f) > 3 and f[3] else 0
            data = f[4:]
            if flags == 0x10:
                entry = ("key", None)
            elif flags == 0x00010001:
                assert len(data) == 1, line
                entry = ("dword", int(data[0], 0))
            elif flags == 0x00000001:
                assert all(re.fullmatch(r"[0-9a-f]{2}", x) for x in data), line
                entry = ("binary", bytes(int(x, 16) for x in data))
            elif flags == 0:
                assert len(data) == 1, line
                entry = ("sz", data[0])
            else:
                raise AssertionError(f"unexpected AddReg flags {flags:#x}: {line}")
            assert (key, value) not in got, f"duplicate entry in INF: {line}"
            got[(key, value)] = entry
    return got, sections


class JpegWicInfTests(unittest.TestCase):
    maxDiff = None

    def test_inf_writes_what_the_plugin_registers(self) -> None:
        got, _ = registry_from_inf(INX)
        want = registry_from_source(
            CPP.read_text(encoding="utf-8"),
            HEADER.read_text(encoding="utf-8"),
        )
        self.assertEqual(got, want)

    def test_driverstore_isolation_pnplockdown_and_driverver(self) -> None:
        got, sections = registry_from_inf(INX)
        version = dict(re.split(r"\s*=\s*", line, maxsplit=1) for line in sections["version"])
        self.assertEqual(version.get("PnpLockdown"), "1")
        self.assertEqual(sections["destinationdirs"], ["DefaultDestDir = 13"])

        # DriverVer must be bumped monotonically over 0.3.0.0 (>= 0.3.1.0).
        ver_str = version["DriverVer"].split(",", 1)[1].strip()
        ver_tuple = tuple(int(p) for p in ver_str.split("."))
        self.assertGreaterEqual(ver_tuple, (0, 3, 1, 0), f"DriverVer not bumped: {version['DriverVer']}")

        self.assertIn("CopyFiles = DriverCopyFiles", sections["applejpeg_install.nt"])
        self.assertIn("AddReg = AppleJpeg_Wic_AddReg", sections["applejpeg_install.nt"])
        self.assertIn("AuroraJpegWic.dll", sections["drivercopyfiles"])
        self.assertIn("AuroraJpegWic.dll = 1,,", sections["sourcedisksfiles"])

        # Verify batch-sign-and-catalog INF parser sees both members cleanly.
        meta = _catalog_tool().parse_inf(INX)
        self.assertEqual(meta.catalog_file, "AppleJpeg.cat")
        self.assertEqual(meta.source_files, ["AppleJpeg.sys", "AuroraJpegWic.dll"])

        # Verify InprocServer32 points strictly into DriverStore (%13%) and never System32 (%11%).
        inproc_key = r"software\classes\clsid\{8c1f6a52-3d0b-4e57-9f16-2a7c4b90d3e8}\inprocserver32"
        self.assertEqual(got[(inproc_key, "")], ("sz", DLL))
        self.assertEqual(got[(inproc_key, "threadingmodel")], ("sz", "Both"))
        for (_, _), (rtype, val) in got.items():
            if rtype == "sz":
                self.assertNotIn("%11%", str(val))
                self.assertNotIn("system32", str(val).lower())

    def test_pattern_mask_extensions_mime_and_category_values(self) -> None:
        got, _ = registry_from_inf(INX)
        clsid = r"software\classes\clsid\{8c1f6a52-3d0b-4e57-9f16-2a7c4b90d3e8}"
        self.assertEqual(got[(clsid, "mimetypes")], ("sz", "image/jpeg,image/jpe,image/jpg"))
        self.assertEqual(got[(clsid, "fileextensions")], ("sz", ".jpeg,.jpe,.jpg,.jfif"))
        self.assertEqual(got[(clsid + r"\patterns\0", "position")], ("dword", 0))
        self.assertEqual(got[(clsid + r"\patterns\0", "length")], ("dword", 3))
        self.assertEqual(got[(clsid + r"\patterns\0", "pattern")], ("binary", b"\xff\xd8\xff"))
        self.assertEqual(got[(clsid + r"\patterns\0", "mask")], ("binary", b"\xff\xff\xff"))
        self.assertEqual(
            got[(clsid + r"\formats\{6fddc324-4e03-4bfe-b185-3d77768dc90c}", "")],
            ("key", None),
        )
        self.assertEqual(
            got[(clsid + r"\formats\{6fddc324-4e03-4bfe-b185-3d77768dc908}", "")],
            ("key", None),
        )
        inst = (
            r"software\classes\clsid\{7ed96837-96f0-4812-b211-f13c24117ed3}"
            r"\instance\{8c1f6a52-3d0b-4e57-9f16-2a7c4b90d3e8}"
        )
        self.assertEqual(got[(inst, "clsid")], ("sz", "{8C1F6A52-3D0B-4E57-9F16-2A7C4B90D3E8}"))
        self.assertEqual(got[(inst, "friendlyname")], ("sz", "Aurora JPEG Decoder"))

    def test_build_scripts_package_plugin_and_benchmark(self) -> None:
        build = (REPO / "drivers/AppleJpeg/build-macos.sh").read_text(encoding="utf-8")
        self.assertLess(
            build.index('"$driver/wic/build.sh" "$out"'),
            build.index("aurora_kmdf_build_driver AppleJpeg"),
        )
        self.assertIn('KMDF_EXTRA_HASH_FILES=("$out/AuroraJpegWic.dll")', build)

        wic_build = (REPO / "drivers/AppleJpeg/wic/build.sh").read_text(encoding="utf-8")
        self.assertIn("AuroraJpegWic.dll", wic_build)
        self.assertIn("wic-decode-test.exe", wic_build)
        self.assertIn("wic-bench.exe", wic_build)


if __name__ == "__main__":
    unittest.main()
