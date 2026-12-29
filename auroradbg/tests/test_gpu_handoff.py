# SPDX-License-Identifier: MIT
"""ABG-side AGX preboot initdata handoff.

The point of every test here is the same: publishing the six /arm-io/sgx
properties is the act that makes Windows feed these bytes to GPU firmware, and
it must happen ONLY when the stamp identifies them as the exact initdata graph
AppleAgxGpu was built for. "Non-zero" is not an identification.
"""

import struct
import sys
import unittest
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
M1N1_PROXYCLIENT = REPO.parent / "m1n1" / "proxyclient"
if str(M1N1_PROXYCLIENT) not in sys.path:
    sys.path.insert(0, str(M1N1_PROXYCLIENT))

from m1n1 import gpu_handoff as helper  # noqa: E402

from auroradbg.gpu_handoff import install  # noqa: E402


PHYS_BASE = 0x1000_0000_0000
MEM_SIZE_ACTUAL = 0x4_0000_0000
GUEST_MEM_SIZE = 0x3_D000_0000
DEVTREE_SIZE = 0x2_0000


def build_reservation(base, **overrides):
    payload = {
        key: bytes((0x11 * (index + 1) + i) & 0xFF
                   for i in range(helper.EXPECTED[f"{key}_size"]))
        for index, key in enumerate(("hwdata_a", "hwdata_b", "globals"))
    }
    fields = {name: 0 for name in helper.STAMP_FIELDS}
    fields.update(
        signature=helper.SIGNATURE,
        version=helper.VERSION,
        structure_size=helper.STAMP_SIZE,
        gpu_rev_id=4,
        num_cores=19,
        reservation_base=base,
        reservation_size=helper.RESERVATION_SIZE,
        hwdata_a_base=base + helper.HWDATA_A_OFFSET,
        hwdata_b_base=base + helper.HWDATA_B_OFFSET,
        globals_base=base + helper.GLOBALS_OFFSET,
        hwdata_a_crc32=zlib.crc32(payload["hwdata_a"]) & 0xFFFFFFFF,
        hwdata_b_crc32=zlib.crc32(payload["hwdata_b"]) & 0xFFFFFFFF,
        globals_crc32=zlib.crc32(payload["globals"]) & 0xFFFFFFFF,
    )
    fields.update(helper.EXPECTED)
    fields.update(overrides)

    raw = bytearray(helper.RESERVATION_SIZE)
    for role, _label, offset, map_size, key in helper.APERTURES:
        blob = payload[key]
        raw[offset:offset + len(blob)] = blob
        fields["role"] = role
        fields["stamp_crc32"] = 0
        stamp = bytearray(struct.pack(
            helper.STAMP_FORMAT, *[fields[n] for n in helper.STAMP_FIELDS]))
        struct.pack_into("<I", stamp, helper.STAMP_SIZE - 4,
                         zlib.crc32(bytes(stamp)) & 0xFFFFFFFF)
        at = offset + helper.stamp_offset(map_size, len(blob))
        raw[at:at + helper.STAMP_SIZE] = stamp
    return bytes(raw)


class FakeBootArgs:
    def __init__(self, phys_base, mem_size, mem_size_actual, devtree_size=DEVTREE_SIZE):
        self.phys_base = phys_base
        self.mem_size = mem_size
        self.mem_size_actual = mem_size_actual
        self.devtree_size = devtree_size


class FakeSgx:
    def __init__(self):
        object.__setattr__(self, "_properties", {})

    def getprop(self, name, default=None):
        return self._properties.get(name, default)

    def __setattr__(self, attr, value):
        self._properties[attr.replace("_", "-").replace("--", "_")] = value

    def __delattr__(self, attr):
        del self._properties[attr.replace("_", "-").replace("--", "_")]


class FakeAdt:
    def __init__(self, sgx, extra_bytes=0):
        self.sgx = sgx
        self.extra_bytes = extra_bytes

    def __getitem__(self, name):
        if name == "arm-io":
            return {"sgx": self.sgx}
        raise KeyError(name)

    def build(self):
        # Each ADT property costs a 32-byte name + 4-byte size + padded value.
        size = 0x1_0000 + self.extra_bytes
        size += 44 * len(self.sgx._properties)
        return bytes(size)


class FakeProxy:
    def __init__(self, status=0):
        self.status = status
        self.calls = []

    def gpu_initdata_fill(self, base, size):
        self.calls.append((base, size))
        return self.status


class FakeIface:
    def __init__(self, memory):
        self.memory = memory
        self.reads = []

    def readmem(self, base, size):
        self.reads.append((base, size))
        return self.memory[:size]


class FakeHv:
    def __init__(self, raw, *, status=0, adt_extra=0, devtree_size=DEVTREE_SIZE):
        self.p = FakeProxy(status)
        self.iface = FakeIface(raw)
        self.sgx = FakeSgx()
        self.adt = FakeAdt(self.sgx, adt_extra)

        class _U:
            pass

        self.u = _U()
        self.u.ba = FakeBootArgs(PHYS_BASE, GUEST_MEM_SIZE, MEM_SIZE_ACTUAL,
                                 devtree_size)
        self.tba = FakeBootArgs(PHYS_BASE, GUEST_MEM_SIZE, MEM_SIZE_ACTUAL,
                                devtree_size)


def canonical_base():
    base, _size = helper.derive_reservation(PHYS_BASE, GUEST_MEM_SIZE, MEM_SIZE_ACTUAL)
    return base


class GateTests(unittest.TestCase):
    def test_disabled_by_default_and_touches_nothing(self):
        hv = FakeHv(build_reservation(canonical_base()))
        self.assertIsNone(install(hv, environment={}))
        self.assertEqual(hv.p.calls, [])
        self.assertEqual(hv.sgx._properties, {})

    def test_invalid_flag_value_is_rejected(self):
        hv = FakeHv(build_reservation(canonical_base()))
        with self.assertRaises(RuntimeError):
            install(hv, environment={"AURORADBG_GPU_INITDATA": "yes"})

    def test_enabled_path_fills_verifies_and_publishes(self):
        base = canonical_base()
        hv = FakeHv(build_reservation(base))
        state = install(hv, environment={"AURORADBG_GPU_INITDATA": "1"})

        self.assertEqual(hv.p.calls, [(base, helper.RESERVATION_SIZE)])
        self.assertEqual(state.reservation_base, base)
        self.assertEqual(state.builder_arm, helper.BUILDER_G14X_V13_5)
        self.assertEqual(state.firmware_compat, (13, 5))

        # The six properties Mu's NtasiReserveGpuAdtCarveout() probes, as bare
        # native UINT64 scalars.
        for name, expected in (
            ("hw-data-a-base", base + helper.HWDATA_A_OFFSET),
            ("hw-data-a-size", helper.HWDATA_A_MAP_SIZE),
            ("hw-data-b-base", base + helper.HWDATA_B_OFFSET),
            ("hw-data-b-size", helper.HWDATA_B_MAP_SIZE),
            ("gpu-globals-base", base + helper.GLOBALS_OFFSET),
            ("gpu-globals-size", helper.GLOBALS_MAP_SIZE),
        ):
            raw = hv.sgx.getprop(name)
            self.assertEqual(len(raw), 8, name)
            self.assertEqual(struct.unpack("<Q", raw)[0], expected, name)

    def test_m1n1_refusal_publishes_nothing(self):
        hv = FakeHv(build_reservation(canonical_base()), status=-3)
        with self.assertRaises(RuntimeError):
            install(hv, environment={"AURORADBG_GPU_INITDATA": "1"})
        self.assertEqual(hv.sgx._properties, {})

    def test_wrong_variant_publishes_nothing(self):
        """The decisive case: non-zero blobs for another GPU/firmware.

        Nothing may reach the ADT. Not publishing leaves Mu's placeholder path
        and the driver's existing non-destructive stop exactly as they are, so
        the failure costs a refusal rather than a firmware crash.
        """
        base = canonical_base()
        for override in (
            {"builder_arm": helper.BUILDER_G14_V13_5},
            {"firmware_compat_min": 3},
            {"gpu_variant": ord("C")},
            {"chip_id": 0x6021},
            {"generator_abi": 2},
        ):
            with self.subTest(override=override):
                hv = FakeHv(build_reservation(base, **override))
                with self.assertRaises(Exception):
                    install(hv, environment={"AURORADBG_GPU_INITDATA": "1"})
                self.assertEqual(hv.sgx._properties, {})

    def test_placeholder_publishes_nothing(self):
        hv = FakeHv(bytes(helper.RESERVATION_SIZE))
        with self.assertRaises(Exception):
            install(hv, environment={"AURORADBG_GPU_INITDATA": "1"})
        self.assertEqual(hv.sgx._properties, {})

    def test_adt_growth_past_its_window_is_refused_and_rolled_back(self):
        """HV.start() writes the ADT into align(devtree_size) bytes and no more.

        An oversized ADT would run into the TrustCache region load_raw() placed
        after it, so the growth is checked here rather than discovered as guest
        memory corruption.
        """
        base = canonical_base()
        # Leave less than six properties' worth of room in the window.
        hv = FakeHv(build_reservation(base), adt_extra=0xFFF0, devtree_size=0x1_0000)
        with self.assertRaises(RuntimeError) as caught:
            install(hv, environment={"AURORADBG_GPU_INITDATA": "1"})
        self.assertIn("guest ADT", str(caught.exception))
        self.assertEqual(hv.sgx._properties, {})


class DriverMirrorTests(unittest.TestCase):
    """The Windows driver's copy of the stamp ABI must be the same ABI.

    Three independent implementations write and read these bytes (m1n1 C, this
    host in Python, AppleAgxGpu in C). A silent divergence between any two of
    them would either reject a good handoff or -- far worse -- accept a
    mis-identified one.
    """

    HEADER = REPO / "drivers" / "AppleAgxWddm" / "legacy-cores" / "agx-initdata-core" / "agx_initdata.h"

    def setUp(self):
        self.text = self.HEADER.read_text(encoding="utf-8")

    def _define(self, name):
        import re

        match = re.search(
            rf"^#define\s+{name}\s+(0[xX][0-9a-fA-F]+|\d+)u?\s*(?:/\*.*)?$",
            self.text, re.MULTILINE)
        self.assertIsNotNone(match, f"{name} missing from {self.HEADER}")
        return int(match.group(1), 0)

    def test_constants_agree_with_the_host(self):
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_SIGNATURE"), helper.SIGNATURE)
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_VERSION"), helper.VERSION)
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_STAMP_SIZE"), helper.STAMP_SIZE)
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_GENERATOR_ABI"),
                         helper.GENERATOR_ABI)
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_BUILDER_G14X_V13_5"),
                         helper.BUILDER_G14X_V13_5)

    def test_expected_identity_agrees_with_the_host(self):
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_EXPECT_CHIP_ID"),
                         helper.EXPECTED["chip_id"])
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_EXPECT_GPU_GEN"),
                         helper.EXPECTED["gpu_gen"])
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_EXPECT_GPU_VARIANT"),
                         helper.EXPECTED["gpu_variant"])
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_EXPECT_GPU_CORE"),
                         helper.EXPECTED["gpu_core"])
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_EXPECT_FW_MAJ"),
                         helper.EXPECTED["firmware_compat_maj"])
        self.assertEqual(self._define("NTASI_AGX_HANDOFF_EXPECT_FW_MIN"),
                         helper.EXPECTED["firmware_compat_min"])

    def test_payload_and_aperture_sizes_agree_with_the_host(self):
        self.assertEqual(self._define("NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE"),
                         helper.EXPECTED["hwdata_a_size"])
        self.assertEqual(self._define("NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE"),
                         helper.EXPECTED["hwdata_b_size"])
        self.assertEqual(self._define("NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE"),
                         helper.EXPECTED["globals_size"])
        self.assertEqual(self._define("NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE"),
                         helper.HWDATA_A_MAP_SIZE)
        self.assertEqual(self._define("NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE"),
                         helper.HWDATA_B_MAP_SIZE)
        self.assertEqual(self._define("NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE"),
                         helper.GLOBALS_MAP_SIZE)

    def test_struct_field_order_matches_the_host_decoder(self):
        import re

        body = self.text.split("struct ntasi_agx_handoff_stamp_v1 {", 1)[1]
        body = body.split("\n}", 1)[0]
        body = re.sub(r"/\*.*?\*/", "", body, flags=re.DOTALL)
        fields = re.findall(r"^\s*uint(?:16|32|64)_t\s+(\w+);", body, re.MULTILINE)
        self.assertEqual(fields, list(helper.STAMP_FIELDS))


class MuMirrorTests(unittest.TestCase):
    """Mu must reserve the exact geometry m1n1 generated and ABG published."""

    HEADER = (
        REPO.parent / "mu" / "Silicon" / "Apple" / "AppleSiliconPkg"
        / "Drivers" / "AcpiPlatformDxe" / "NtasiGpuReservationGuard.h"
    )

    def _define(self, name):
        import re

        text = self.HEADER.read_text(encoding="utf-8")
        match = re.search(
            rf"^#define\s+{name}\s+(0[xX][0-9a-fA-F]+|\d+)U?L?L?\s*$",
            text,
            re.MULTILINE,
        )
        self.assertIsNotNone(match, f"{name} missing from {self.HEADER}")
        return int(match.group(1), 0)

    def test_mu_canonical_reservation_constants_match_m1n1(self):
        for name, expected in (
            ("NTASI_GPU_HANDOFF_PAGE_SIZE", helper.PAGE_SIZE),
            ("NTASI_GPU_HANDOFF_TOP_MARGIN", helper.TOP_MARGIN),
            ("NTASI_GPU_HANDOFF_HWDATA_A_SIZE", helper.HWDATA_A_MAP_SIZE),
            ("NTASI_GPU_HANDOFF_HWDATA_B_SIZE", helper.HWDATA_B_MAP_SIZE),
            ("NTASI_GPU_HANDOFF_GLOBALS_SIZE", helper.GLOBALS_MAP_SIZE),
        ):
            with self.subTest(constant=name):
                self.assertEqual(self._define(name), expected)

    def test_mu_checks_canonical_geometry_before_marking_handoff_present(self):
        acpi = self.HEADER.parent / "AcpiPlatform.c"
        source = acpi.read_text(encoding="utf-8")
        geometry = source.index("NtasiGpuHandoffGeometryIsCanonical")
        present = source.index("Handoff->PrebootHandoffPresent =")
        self.assertLess(geometry, present)


if __name__ == "__main__":
    unittest.main()
