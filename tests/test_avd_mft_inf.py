#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""AppleAvd.inx must register the decoder plug-in exactly as the plug-in registers itself.

The driver package installs AuroraVideoDecMft.dll and writes the entries that
``regsvr32 AuroraVideoDecMft.dll`` would write. Both descriptions are parsed
here, the INF and DllRegisterServer in the C++ source, and compared as registry
contents: a name, class id, format or flag changed on one side only fails.
"""

from __future__ import annotations

import importlib.util
import re
import struct
import sys
import unittest
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
INX = REPO / "drivers/AppleAvd/AppleAvd.inx"
CPP = REPO / "drivers/AppleAvd/mft/AuroraVideoDecMft.cpp"
DLL = r"%13%\AuroraVideoDecMft.dll"

BASE = "00000000-0000-0010-8000-00aa00389b71"
FOURCC = {
    "MFMediaType_Video": b"vids",
    "MFVideoFormat_NV12": b"NV12",
    "AURORA_MFVideoFormat_P010": b"P010",
    "MFVideoFormat_H264": b"H264",
    "AURORA_MFVideoFormat_AVC1": b"AVC1",
    "AURORA_MFVideoFormat_HEVC": b"HEVC",
    "AURORA_MFVideoFormat_HEVC_ES": b"HEVS",
    "AURORA_MFVideoFormat_HVC1": b"HVC1",
    "AURORA_MFVideoFormat_VP90": b"VP90",
    "AURORA_MFVideoFormat_AV1": b"AV01",
}
MEDIA_GUID = {
    "AURORA_MFVideoFormat_H264_ES": "3f40f4f0-5622-4ff8-b6d8-a17a584bee5e",
}
CATEGORY = {"MFT_CATEGORY_VIDEO_DECODER": "d6c02d4b-6833-45b4-971a-05a4b04bab91"}
FLAG = {"MFT_ENUM_FLAG_HARDWARE": 4}
ATTRIBUTE = {
    "MFT_ENUM_HARDWARE_URL_Attribute": "2fb866ac-b078-4942-ab6c-003d05cda674",
    "MFT_ENUM_HARDWARE_VENDOR_ID_Attribute": "3aecb0cc-035b-4bcc-8185-2b8d551ef3af",
    "MF_TRANSFORM_ASYNC": "f81a699a-649a-497d-8c73-29f8fed6ad7a",
}

# One registry value: (type, contents). Keys and value names are compared in lower case, as Windows does.
Registry = dict[tuple[str, str], tuple[str, object]]


def guid(text: str) -> bytes:
    return uuid.UUID(text).bytes_le


def media_type(name: str) -> bytes:
    if name in MEDIA_GUID:
        return guid(MEDIA_GUID[name])
    return FOURCC[name] + guid(BASE)[4:]


def attribute_blob(url: str, vendor: str) -> bytes:
    """MFGetAttributesAsBlob, as Windows 11 writes it: hardware URL, vendor and async=1, then UTF-16LE strings."""
    texts = [(t + "\0").encode("utf-16-le") for t in (url, vendor)]
    first = 8 + 3 * 32
    table = guid(ATTRIBUTE["MFT_ENUM_HARDWARE_URL_Attribute"]) + struct.pack("<IIII", 31, 0, len(texts[0]), first)
    table += guid(ATTRIBUTE["MFT_ENUM_HARDWARE_VENDOR_ID_Attribute"])
    table += struct.pack("<IIII", 31, 0, len(texts[1]), first + len(texts[0]))
    table += guid(ATTRIBUTE["MF_TRANSFORM_ASYNC"]) + struct.pack("<IIII", 19, 0, 1, 0)
    return b"AFMI" + struct.pack("<I", 3) + table + b"".join(texts)


def registry_from_source(source: str) -> Registry:
    clsids = {}
    for name, args in re.findall(r"DEFINE_GUID\((CLSID_\w+),\s*([^)]*)\)", source):
        n = [int(x, 16) for x in args.split(",")]
        clsids[name] = str(uuid.UUID(fields=(n[0], n[1], n[2], n[3], n[4], int.from_bytes(bytes(n[5:]), "big"))))

    one = re.search(r"static HRESULT RegisterOneDecoder\(.*?\n}", source, re.S).group(0)
    outputs = re.findall(r"\{\s*(\w+),\s*(\w+)\s*\}", re.search(r"outTypes\[\d+\] = \{(.*?)\n    \};", one, re.S).group(1))
    category, flag = re.search(
        r"MFTRegister\(clsid,\s*(\w+),.*?,\s*(\w+),\s*inCount,.*?,\s*outCount,\s*outTypes,\s*attrs\)", one, re.S
    ).groups()
    assert len(outputs) == 2
    assert re.findall(r"attrs->Set(\w+)\((\w+), (\w+)\)", one) == [
        ("String", "MFT_ENUM_HARDWARE_URL_Attribute", "hwUrl"),
        ("UINT32", "MF_TRANSFORM_ASYNC", "TRUE"),
        ("String", "MFT_ENUM_HARDWARE_VENDOR_ID_Attribute", "kHardwareVendorId"),
    ]
    vendor = re.search(r'kHardwareVendorId\[\] = L"(\w+)"', source).group(1)
    threading = re.search(r'model = L"(\w+)"', source).group(1)

    server = re.search(r"DllRegisterServer\(\)\n\{.*?\n\}", source, re.S).group(0)
    policy = re.search(r'HKEY_LOCAL_MACHINE,\s*L"([^"]+)"', server).group(1).replace("\\\\", "\\")
    value = re.search(r'RegSetValueExW\(hPolicy, L"(\w+)", 0, REG_DWORD', server).group(1)
    want: Registry = {(policy.lower(), value.lower()): ("dword", 1)}

    in_arrays: dict[str, list[tuple[str, str]]] = {}
    for arr_name, arr_len, body in re.findall(
        r"MFT_REGISTER_TYPE_INFO\s+(\w+)\[(\d+)\]\s*=\s*\{(.*?)\n    \};", server, re.S
    ):
        pairs = re.findall(r"\{\s*(\w+),\s*(\w+)\s*\}", body)
        assert len(pairs) == int(arr_len), (arr_name, len(pairs), arr_len)
        in_arrays[arr_name] = pairs

    decoders = re.findall(
        r'RegisterOneDecoder\((\w+),\s*L"([^"]+)",\s*L"([^"]+)",\s*(\w+),\s*(\d+),\s*(true|false),\s*dllPath\)',
        server,
    )
    assert len(decoders) == 4
    for clsid, name, url, in_arr, in_count, support_p010 in decoders:
        inputs = in_arrays[in_arr]
        assert int(in_count) == len(inputs)
        cls = clsids[clsid]
        com = rf"software\classes\clsid\{{{cls}}}"
        mft = rf"software\classes\mediafoundation\transforms\{cls}"
        out_pairs = outputs if support_p010 == "true" else outputs[:1]
        want[(com, "")] = ("sz", name)
        want[(com + r"\inprocserver32", "")] = ("sz", DLL)
        want[(com + r"\inprocserver32", "threadingmodel")] = ("sz", threading)
        want[(mft, "")] = ("sz", name)
        want[(mft, "mftflags")] = ("dword", FLAG[flag])
        want[(mft, "inputtypes")] = ("binary", b"".join(media_type(t) for pair in inputs for t in pair))
        want[(mft, "outputtypes")] = ("binary", b"".join(media_type(t) for pair in out_pairs for t in pair))
        want[(mft, "attributes")] = ("binary", attribute_blob(url, vendor))
        want[(rf"software\classes\mediafoundation\transforms\categories\{CATEGORY[category]}\{cls}", "")] = ("key", None)
    return want


def _catalog_tool():
    path = REPO / "tools/internal/driver/batch-sign-and-catalog.py"
    spec = importlib.util.spec_from_file_location("avd_inf_catalog_tool", path)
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
    install = dict(re.split(r"\s*=\s*", line, maxsplit=1) for line in sections["appleavd_install.nt"])
    got: Registry = {}
    for name in re.split(r"\s*,\s*", install["AddReg"]):
        for line in sections[name.lower()]:
            f = [tool._unquote_inf_value(tool._expand_inf_strings(x, strings)) for x in tool._split_csv_respecting_quotes(line)]
            assert f[0] == "HKLM", line
            key, value, flags = f[1].lower(), (f[2] if len(f) > 2 else "").lower(), int(f[3], 0) if len(f) > 3 and f[3] else 0
            data = f[4:]
            if flags == 0x10:
                entry = ("key", None)
            elif flags == 0x00010001:
                entry = ("dword", int(data[0], 0))
            elif flags == 0x00000001:
                assert all(re.fullmatch(r"[0-9a-f]{2}", x) for x in data), line
                entry = ("binary", bytes(int(x, 16) for x in data))
            elif flags == 0:
                assert len(data) == 1, line
                entry = ("sz", data[0])
            else:
                raise AssertionError(f"unexpected AddReg flags {flags:#x}: {line}")
            assert (key, value) not in got, f"twice in the INF: {line}"
            got[(key, value)] = entry
    return got, sections


class AvdMftInfTests(unittest.TestCase):
    maxDiff = None

    def test_inf_writes_what_the_plugin_registers(self) -> None:
        got, _ = registry_from_inf(INX)
        self.assertEqual(got, registry_from_source(CPP.read_text(encoding="utf-8")))

    def test_the_file_is_installed_where_the_entries_point(self) -> None:
        _, sections = registry_from_inf(INX)
        self.assertIn("CopyFiles = DriverCopyFiles", sections["appleavd_install.nt"])
        self.assertIn("AuroraVideoDecMft.dll", sections["drivercopyfiles"])
        self.assertIn("AuroraVideoDecMft.dll = 1,,", sections["sourcedisksfiles"])
        self.assertEqual(sections["destinationdirs"], ["DefaultDestDir = 13"])

    def test_the_build_puts_the_plugin_into_the_package(self) -> None:
        build = (REPO / "drivers/AppleAvd/build-macos.sh").read_text(encoding="utf-8")
        self.assertLess(build.index('OUT_DIR=$out "$driver/mft/build-macos.sh"'), build.index("aurora_kmdf_build_driver AppleAvd"))
        self.assertIn('KMDF_EXTRA_HASH_FILES=("$out/AuroraVideoDecMft.dll")', build)
        self.assertIn('OUT_DIR="${OUT_DIR:-', (REPO / "drivers/AppleAvd/mft/build-macos.sh").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
