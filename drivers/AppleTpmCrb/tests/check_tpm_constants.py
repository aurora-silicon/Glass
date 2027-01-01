#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-check the TPM 2.0 CRB constants stated in Glass, Mu and m1n1.

Glass drivers/AppleTpmCrb/AppleTpmCrbCore.h states the contract once.
Mu Silicon/Apple/AppleSiliconPkg/Include/IndustryStandard/AuraTpmCrbAcpi.h
copies the constants it needs because Mu cannot include the Glass header.
m1n1 src/hv_tpm.c owns the EL2 register file, and its proxy client publishes
the CRB locality page base in /chosen/<NTASI_TPM_ADT_BASE_PROP> as 8-byte
little-endian data. This script reads the Mu header (and the m1n1 tree when
present) and asserts the three sides agree. Read-only on Mu and m1n1.

usage: check_tpm_constants.py <path/to/AuraTpmCrbAcpi.h> [<path/to/src/hv_tpm.c>]
"""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def _load_parity():
    spec = importlib.util.spec_from_file_location(
        "check_hv_tpm_parity", HERE / "check_hv_tpm_parity.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


_parity = _load_parity()
HEADER = _parity.HEADER

# Mu-only define: the /chosen handoff property name. It is checked against
# the m1n1 proxy client below, not against the Glass header.
MU_PROPERTY = "NTASI_TPM_ADT_BASE_PROP"
PROPERTY_NAME = "aura,tpm-base"


def fail(message):
    print("apple-tpm-crb cross-repo: FAIL: %s" % message)
    raise SystemExit(1)


def define_value(name, defines):
    raw = defines[name].strip()
    if raw.startswith('"') and raw.endswith('"') and raw.count('"') == 2:
        return raw[1:-1]
    return _parity.c_value(name, defines)


def check_mu_and_glass(mu_header):
    glass_defs = _parity.c_defines(HEADER.read_text(encoding="utf-8"))
    mu_defs = _parity.c_defines(mu_header.read_text(encoding="utf-8"))
    checked = 0
    for name in mu_defs:
        if name == MU_PROPERTY:
            continue
        if name not in glass_defs:
            fail("%s is in Mu's %s but not in Glass's %s"
                 % (name, mu_header.name, HEADER.name))
        mu_value = define_value(name, mu_defs)
        glass_value = define_value(name, glass_defs)
        if mu_value != glass_value:
            fail("%s = %r in Mu but %r in Glass" % (name, mu_value, glass_value))
        checked += 1
    if MU_PROPERTY not in mu_defs:
        fail("%s missing from Mu's %s" % (MU_PROPERTY, mu_header.name))
    prop = define_value(MU_PROPERTY, mu_defs)
    if prop != PROPERTY_NAME:
        fail("%s = %r in Mu but m1n1 publishes %r"
             % (MU_PROPERTY, prop, PROPERTY_NAME))
    return checked


def check_m1n1(hv_path, prop_name):
    try:
        hv_defs = _parity.c_defines(hv_path.read_text(encoding="utf-8"))
    except OSError as exc:
        fail("cannot read %s: %s" % (hv_path, exc))
    glass_defs = _parity.c_defines(HEADER.read_text(encoding="utf-8"))
    for hv_name, glass_name in (
            ("TPM_CTRL_REQ", "NTASI_TPM_CTRL_REQ"),
            ("TPM_LOCALITY_SIZE", "NTASI_TPM_LOCALITY_SIZE")):
        if hv_name not in hv_defs:
            fail("%s missing from m1n1 hv_tpm.c" % hv_name)
        hv_value = _parity.c_value(hv_name, hv_defs)
        glass_value = _parity.c_value(glass_name, glass_defs)
        if hv_value != glass_value:
            fail("%s = %d in m1n1 hv_tpm.c but %s = %d in Glass"
                 % (hv_name, hv_value, glass_name, glass_value))
    if _parity.c_value("NTASI_TPM_CTRL_AREA_OFFSET", glass_defs) != \
            _parity.c_value("TPM_CTRL_REQ", hv_defs):
        fail("Glass control area offset is not m1n1 hv_tpm.c TPM_CTRL_REQ")

    m1n1_root = hv_path.resolve().parents[1]
    hv_init = m1n1_root / "proxyclient" / "m1n1" / "hv" / "__init__.py"
    adt_py = m1n1_root / "proxyclient" / "m1n1" / "adt.py"
    if not hv_init.is_file() or not adt_py.is_file():
        # M1N1_TPM_SOURCE may point at an extracted hv_tpm.c outside a full
        # m1n1 checkout: the hv_tpm.c constants were checked above.
        print("apple-tpm-crb cross-repo: SKIP m1n1 property check "
              "(no proxyclient tree at %s)" % m1n1_root)
        return
    hv_text = hv_init.read_text(encoding="utf-8")
    # The property is set as "aura,tpm_base"; ADTNode maps '_' to '-', so
    # the ADT name is prop_name. The value is explicit 8-byte little-endian.
    setter_name = "aura,tpm_base"
    tokens = (
        'setattr(chosen, "%s", prop_bytes)' % setter_name,
        'prop_bytes = struct.pack("<Q", base)',
        'getprop("%s")' % prop_name,
    )
    for token in tokens:
        if token not in hv_text:
            fail("m1n1 proxy client hv/__init__.py does not contain: %s" % token)
    if setter_name.replace("_", "-") != prop_name:
        fail("m1n1 setter property name %r does not map to %r"
             % (setter_name, prop_name))
    adt_text = adt_py.read_text(encoding="utf-8")
    if 'attr = attr.replace("_", "-")' not in adt_text:
        fail("m1n1 adt.py no longer maps '_' to '-' in property names")


def main():
    if len(sys.argv) not in (2, 3):
        print("usage: check_tpm_constants.py <AuraTpmCrbAcpi.h> [<src/hv_tpm.c>]")
        return 2
    mu_header = Path(sys.argv[1])
    if not mu_header.is_file():
        fail("Mu TPM header not found: %s" % mu_header)
    checked = check_mu_and_glass(mu_header)

    if len(sys.argv) == 3:
        hv_path = Path(sys.argv[2])
        check_m1n1(hv_path, PROPERTY_NAME)
        m1n1_note = " and m1n1 hv_tpm.c + /chosen/%s" % PROPERTY_NAME
    else:
        m1n1_note = " (m1n1 hv_tpm.c not given: checked Mu and Glass only)"
    print("apple-tpm-crb cross-repo: Mu %s matches Glass %s (%d constants)%s"
          % (mu_header.name, HEADER.name, checked, m1n1_note))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
