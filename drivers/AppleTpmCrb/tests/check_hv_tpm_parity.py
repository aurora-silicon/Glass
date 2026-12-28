#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-check AppleTpmCrbCore.h and tpm_host.py against m1n1's hv_tpm.c.

m1n1 owns the EL2 CRB register file; this repository owns the shared contract
it names. The two live in separate trees, so this script reads the m1n1
source given on the command line and asserts every shared constant and rule
agrees. Run from the driver host-test script when a sibling m1n1 checkout is
present; read-only on the m1n1 tree.
"""

from __future__ import annotations

import importlib.util
import re
import sys
from pathlib import Path

DRIVER = Path(__file__).resolve().parents[1]
HEADER = DRIVER / "AppleTpmCrbCore.h"
HOST = DRIVER / "host" / "tpm_host.py"

PAIRS = [
    ("TPM_LOC_STATE", "NTASI_TPM_LOC_STATE"),
    ("TPM_LOC_CTRL", "NTASI_TPM_LOC_CTRL"),
    ("TPM_LOC_STS", "NTASI_TPM_LOC_STS"),
    ("TPM_INTF_ID", "NTASI_TPM_INTF_ID"),
    ("TPM_CTRL_EXT", "NTASI_TPM_CTRL_EXT"),
    ("TPM_CTRL_REQ", "NTASI_TPM_CTRL_REQ"),
    ("TPM_CTRL_STS", "NTASI_TPM_CTRL_STS"),
    ("TPM_CTRL_CANCEL", "NTASI_TPM_CTRL_CANCEL"),
    ("TPM_CTRL_START", "NTASI_TPM_CTRL_START"),
    ("TPM_INT_ENABLE", "NTASI_TPM_INT_ENABLE"),
    ("TPM_INT_STS", "NTASI_TPM_INT_STS"),
    ("TPM_CTRL_CMD_SIZE", "NTASI_TPM_CTRL_CMD_SIZE"),
    ("TPM_CMD_LADDR", "NTASI_TPM_CMD_LADDR"),
    ("TPM_CMD_HADDR", "NTASI_TPM_CMD_HADDR"),
    ("TPM_CTRL_RSP_SIZE", "NTASI_TPM_CTRL_RSP_SIZE"),
    ("TPM_CTRL_RSP_ADDR", "NTASI_TPM_CTRL_RSP_ADDR"),
    ("TPM_DATA_BUFFER", "NTASI_TPM_DATA_BUFFER"),
    ("TPM_LOCALITY_SIZE", "NTASI_TPM_LOCALITY_SIZE"),
    ("TPM_DATA_SIZE", "NTASI_TPM_DATA_SIZE"),
    ("INTF_ID_VALUE", "NTASI_TPM_INTF_ID_VALUE"),
    ("REQ_CMD_READY", "NTASI_TPM_REQ_CMD_READY"),
    ("REQ_GO_IDLE", "NTASI_TPM_REQ_GO_IDLE"),
    ("STS_TPM_STS", "NTASI_TPM_STS_TPM_STS"),
    ("STS_TPM_IDLE", "NTASI_TPM_STS_TPM_IDLE"),
    ("START_START", "NTASI_TPM_START_START"),
    ("CANCEL_CANCEL", "NTASI_TPM_CANCEL_CANCEL"),
    ("LOC_CTRL_REQUEST_ACCESS", "NTASI_TPM_LOC_CTRL_REQUEST_ACCESS"),
    ("LOC_CTRL_RELINQUISH", "NTASI_TPM_LOC_CTRL_RELINQUISH"),
    ("LOC_STS_GRANTED", "NTASI_TPM_LOC_STS_GRANTED"),
    ("LOC_STATE_LOC_ASSIGNED", "NTASI_TPM_LOC_STATE_LOC_ASSIGNED"),
    ("LOC_STATE_VALID_STS", "NTASI_TPM_LOC_STATE_VALID_STS"),
    ("TPM_ST_NO_SESSIONS", "NTASI_TPM_ST_NO_SESSIONS"),
    ("TPM_ST_SESSIONS", "NTASI_TPM_ST_SESSIONS"),
    ("TPM_RC_FAILURE", "NTASI_TPM_RC_FAILURE"),
    ("TPM_RSP_HEADER_LEN", "NTASI_TPM_HEADER_LEN"),
]

FUNCTIONS_NAMED_BY_HV_TPM = (
    "ntasi_tpm_cmd_frame_check",
    "ntasi_tpm_rsp_frame_check",
    "ntasi_tpm_backend_finalize",
)


def fail(message):
    print("apple-tpm-crb parity: FAIL: %s" % message)
    raise SystemExit(1)


def c_defines(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    text = text.replace("\\\n", " ")
    defines = {}
    for match in re.finditer(
            r"^[ \t]*#define[ \t]+([A-Za-z_][A-Za-z0-9_]*)[ \t]+(.+?)[ \t]*$",
            text, re.MULTILINE):
        defines[match.group(1)] = match.group(2).strip()
    return defines


def c_value(name, defines, seen=()):
    if name in seen:
        raise ValueError("recursive define %s" % name)
    if name not in defines:
        raise ValueError("define %s not found" % name)
    expression = defines[name]
    expression = re.sub(r"BIT\((\w+)\)", r"(1 << \1)", expression)
    expression = re.sub(r"\(\s*u?int(?:8|16|32|64)_t\s*\)", "", expression)
    expression = re.sub(r"\b(0x[0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", expression)

    def replace_identifier(match):
        token = match.group(0)
        if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", token):
            return token
        return "(%d)" % c_value(token, defines, seen + (name,))

    expression = re.sub(r"\b[A-Za-z_][A-Za-z0-9_]*\b|\b0x[0-9a-fA-F]+\b|\b\d+\b",
                        replace_identifier, expression)
    if not re.fullmatch(r"[0-9a-fA-FxX()|<>&~+\-*/%\s]+", expression):
        raise ValueError("cannot evaluate %s = %s" % (name, defines[name]))
    return int(eval(expression, {"__builtins__": {}}, {}))


def load_host_module():
    spec = importlib.util.spec_from_file_location("ntasi_tpm_host", HOST)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    if len(sys.argv) != 2:
        print("usage: check_hv_tpm_parity.py <path/to/src/hv_tpm.c>")
        return 2
    hv_path = Path(sys.argv[1])
    hv_text = hv_path.read_text(encoding="utf-8")
    header_defs = c_defines(HEADER.read_text(encoding="utf-8"))
    hv_defs = c_defines(hv_text)

    def value(name, defines):
        try:
            return c_value(name, defines)
        except ValueError as exc:
            fail(str(exc))

    for hv_name, header_name in PAIRS:
        hv_value = value(hv_name, hv_defs)
        header_value = value(header_name, header_defs)
        if hv_value != header_value:
            fail("%s = %d in hv_tpm.c but %s = %d in AppleTpmCrbCore.h"
                 % (hv_name, hv_value, header_name, header_value))

    # The ACPI control area is TPM_CTRL_REQ, not the locality base.
    if value("NTASI_TPM_CTRL_AREA_OFFSET", header_defs) != \
            value("TPM_CTRL_REQ", hv_defs):
        fail("NTASI_TPM_CTRL_AREA_OFFSET is not hv_tpm.c's TPM_CTRL_REQ")
    # INTF_ID (edk2 TpmPtp.h PTP_CRB_INTERFACE_IDENTIFIER):
    # InterfaceSelector = CRB (1) is bit 17, inside bits [18:17].
    # CapLocality is bit 8 and CapCRBIdleBypass is bit 9.
    # Bits 16 and 15 are CapIFRes and must stay clear: a selector placed on
    # bit 16 sets a CapIFRes bit, which is the bug m1n1 PR #76 fixed.
    intf = value("NTASI_TPM_INTF_ID_VALUE", header_defs)
    if intf & (1 << 17) == 0 or intf & (1 << 15) or intf & (1 << 16):
        fail("NTASI_TPM_INTF_ID_VALUE has the wrong selector/capability bits")

    for name in FUNCTIONS_NAMED_BY_HV_TPM:
        if name not in hv_text:
            fail("hv_tpm.c does not name %s" % name)

    host = load_host_module()
    host_pins = [
        ("TPM_RSP_HEADER_LEN", "NTASI_TPM_HEADER_LEN"),
        ("TPM_DATA_SIZE", "NTASI_TPM_DATA_SIZE"),
        ("TPM_ST_NO_SESSIONS", "NTASI_TPM_ST_NO_SESSIONS"),
        ("TPM_ST_SESSIONS", "NTASI_TPM_ST_SESSIONS"),
        ("TPM_RC_FAILURE", "NTASI_TPM_RC_FAILURE"),
        ("TPM_RC_INITIALIZE", "NTASI_TPM_RC_INITIALIZE"),
        ("TPM_RC_SUCCESS", "NTASI_TPM_RC_SUCCESS"),
        ("TPM2_CC_GET_CAPABILITY", "NTASI_TPM_CC_GET_CAPABILITY"),
        ("TPM_CAP_TPM_PROPERTIES", "NTASI_TPM_CAP_TPM_PROPERTIES"),
        ("TPM_PT_MANUFACTURER", "NTASI_TPM_PT_MANUFACTURER"),
    ]
    for host_name, header_name in host_pins:
        if getattr(host, host_name) != value(header_name, header_defs):
            fail("tpm_host.%s disagrees with AppleTpmCrbCore.h %s"
                 % (host_name, header_name))

    expected_probe = (
        value("NTASI_TPM_ST_NO_SESSIONS", header_defs).to_bytes(2, "big") +
        value("NTASI_TPM_PROBE_LEN", header_defs).to_bytes(4, "big") +
        value("NTASI_TPM_CC_GET_CAPABILITY", header_defs).to_bytes(4, "big") +
        value("NTASI_TPM_CAP_TPM_PROPERTIES", header_defs).to_bytes(4, "big") +
        value("NTASI_TPM_PT_MANUFACTURER", header_defs).to_bytes(4, "big") +
        (1).to_bytes(4, "big")
    )
    if host.probe_command() != expected_probe:
        fail("tpm_host.probe_command() disagrees with the header constants")
    expected_failure = (
        value("NTASI_TPM_ST_NO_SESSIONS", header_defs).to_bytes(2, "big") +
        value("NTASI_TPM_HEADER_LEN", header_defs).to_bytes(4, "big") +
        value("NTASI_TPM_RC_FAILURE", header_defs).to_bytes(4, "big")
    )
    if host.failure_response() != expected_failure:
        fail("tpm_host.failure_response() disagrees with the header constants")

    # The m1n1 proxy client loads tpm_host.py from this path convention and
    # validates responses with parse_response.
    m1n1_root = hv_path.resolve().parents[1]
    tpm_py = m1n1_root / "proxyclient" / "m1n1" / "hv" / "tpm.py"
    if tpm_py.is_file():
        tpm_text = tpm_py.read_text(encoding="utf-8")
        for token in ("drivers", "AppleTpmCrb", "host", "tpm_host.py",
                      "parse_response"):
            if token not in tpm_text:
                fail("m1n1 proxyclient tpm.py does not reference %s" % token)

    print("apple-tpm-crb parity: AppleTpmCrbCore.h and tpm_host.py match "
          "m1n1 hv_tpm.c")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
