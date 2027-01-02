# SPDX-License-Identifier: MIT
import struct
import unittest
from unittest.mock import patch

from auroradbg.windows_storage import (
    HCCPARAMS1_MAX_PSA_MASK,
    HCCPARAMS1_OFFSET,
    NT_PS_LOADED_MODULE_LIST_RVA,
    UASP_BRANCH_RVAS,
    UASP_FIND_ADAPTER_RVA,
    UASP_FIND_ADAPTER_SHA256,
    UASP_FIND_ADAPTER_SIZE,
    UASP_HVCALL_ID,
    UASP_ORIGINAL,
    UASP_REPLACEMENT,
    UASP_SIGNATURES,
    STORPORT_ORIGINAL,
    STORPORT_REPLACEMENT,
    STORPORT_VARIANTS,
    UASP_VARIANTS,
    WindowsStorageHandoff,
    XHCI_CONTROLLERS,
    XHCI_STREAM_GUARD_LABELS,
    _canonical_uasp_hash,
)


class FakeProxy:
    def __init__(self):
        self.values = {}

    def read32(self, address):
        return self.values.get(address, 0x0238FFCD)


class FakeAdtNode:
    def __init__(self, pipehandler):
        self.pipehandler = pipehandler

    def get_reg(self, index):
        if index != 3:
            raise IndexError(index)
        return self.pipehandler, 0x1000


class FakeHv:
    def __init__(self):
        self.p = FakeProxy()
        self.hooks = []
        self.vm_hooks = []
        self.hvcall_handlers = {}
        self.shell_locals = {}
        self.handle_msr = lambda ctx, iss=None: (ctx, iss)
        self.adt = {
            "/arm-io/usb-drd1": FakeAdtNode(0x11100000),
            "/arm-io/usb-drd2": FakeAdtNode(0x22200000),
        }

    def map_hook(self, address, size, **kwargs):
        self.hooks.append((address, size, kwargs))
        self.vm_hooks.append((
            kwargs.get("read"), kwargs.get("write"), address,
            {
                name: value for name, value in kwargs.items()
                if name not in ("read", "write")
            },
        ))


class WindowsStorageTests(unittest.TestCase):
    def test_install_hooks_only_boot_storage_controller(self):
        hv = FakeHv()
        original_handle_msr = hv.handle_msr
        handoff = WindowsStorageHandoff(hv)
        checkpoints = []
        handoff._early_windows_checkpoint = lambda: checkpoints.append("msr")
        state = handoff.install()

        self.assertEqual(
            state.hooks,
            [
                guest + HCCPARAMS1_OFFSET
                for label, guest, _ in XHCI_CONTROLLERS
                if label in XHCI_STREAM_GUARD_LABELS
            ],
        )
        self.assertIsNot(hv.handle_msr, original_handle_msr)
        self.assertEqual(hv.handle_msr("ctx", 0x42), ("ctx", 0x42))
        self.assertEqual(checkpoints, ["msr"])

        handoff.disable()
        self.assertIs(hv.handle_msr, original_handle_msr)
        self.assertEqual(hv.handle_msr("ctx2"), ("ctx2", None))
        self.assertEqual(checkpoints, ["msr"])

    def test_public_status_is_json_friendly_and_read_only(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.hooks.append(0x10)
        handoff.state.reported.add("right")

        status = handoff.status()
        status["hooks"].append(0x20)
        status["reported"].append("left")

        self.assertEqual(handoff.state.hooks, [0x10])
        self.assertEqual(handoff.state.reported, {"right"})
        self.assertFalse(status["disabled"])

    def test_disable_restores_patches_removes_hvcall_and_passes_hcc_read(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        hcc = XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET
        physical = XHCI_CONTROLLERS[0][2]
        uasp_address = 0xFFFFF80000100000
        storport_address = 0xFFFFF80000200000
        handoff.state.hooks = [hcc]
        handoff.state.uasp = {"address": uasp_address, "armed": True}
        handoff.state.storport = {"address": storport_address}
        hv.hvcall_handlers[UASP_HVCALL_ID] = object()
        hv.vm_hooks = [(lambda *_args, **_kwargs: 0, None, hcc, {})]
        memory = {
            uasp_address: UASP_REPLACEMENT,
            storport_address: STORPORT_REPLACEMENT,
        }
        handoff._read = lambda address, size: memory.get(address)
        writes = []

        def write(address, expected, replacement, label):
            self.assertEqual(memory[address], expected)
            memory[address] = replacement
            writes.append(label)
            return address & 0xFFFFFFFF

        handoff._write_executable = write
        hv.p.values[physical + HCCPARAMS1_OFFSET] = 0x1234ABCD

        first = handoff.disable()
        second = handoff.disable()

        self.assertEqual(memory[uasp_address], UASP_ORIGINAL)
        self.assertEqual(memory[storport_address], STORPORT_ORIGINAL)
        self.assertNotIn(UASP_HVCALL_ID, hv.hvcall_handlers)
        self.assertEqual(writes, [
            "UASPStor Full64 hook disable",
            "Storport ForwardIo guard disable",
        ])
        self.assertTrue(first["disabled"])
        self.assertTrue(second["disabled"])
        self.assertFalse(handoff.state.uasp["armed"])
        self.assertFalse(handoff.state.storport["armed"])
        passthrough = hv.vm_hooks[0][0]
        self.assertEqual(passthrough(hcc, 0, 32), 0x1234ABCD)

    def test_disable_fails_closed_on_foreign_patch_or_hook_shape(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        address = 0xFFFFF80000100000
        handoff.state.uasp = {"address": address, "armed": True}
        handoff._read = lambda _address, _size: b"foreign!"
        with self.assertRaisesRegex(RuntimeError, "foreign bytes"):
            handoff.disable()

        handoff.state.uasp = None
        hcc = XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET
        handoff.state.hooks = [hcc]
        hv.vm_hooks = []
        with self.assertRaisesRegex(RuntimeError, "match count is 0"):
            handoff.disable()

    def test_public_module_validates_and_copies_result(self):
        handoff = WindowsStorageHandoff(FakeHv())
        source = {"name": "storport.sys", "base": 0x1000, "size": 0x2000}
        handoff._find_module = lambda name: source if name in (
            "storport.sys", "UASPStor.sys"
        ) else None

        found = handoff.module(" storport.sys ")
        found["base"] = 0

        self.assertEqual(source["base"], 0x1000)
        self.assertIsNone(handoff.module("missing.sys"))
        with self.assertRaisesRegex(ValueError, "non-empty"):
            handoff.module("  ")

        source["name"] = "UASPStor.sys"
        self.assertEqual(handoff.uasp_module()["name"], "UASPStor.sys")

    def test_module_list_head_accepts_only_zero_or_kernel_list_pointers(self):
        handoff = WindowsStorageHandoff(FakeHv())
        kernel_base = 0xFFFFF80000000000
        list_head = kernel_base + NT_PS_LOADED_MODULE_LIST_RVA

        handoff._u64 = lambda address: 0
        self.assertEqual(handoff._loaded_module_list_head(kernel_base), 0)

        handoff._u64 = lambda address: list_head
        self.assertEqual(
            handoff._loaded_module_list_head(kernel_base), list_head
        )

        handoff._u64 = lambda address: 0xFFFFF80000001000
        self.assertEqual(
            handoff._loaded_module_list_head(kernel_base),
            0xFFFFF80000001000,
        )

        handoff._u64 = lambda address: None
        with self.assertRaisesRegex(RuntimeError, "cannot read"):
            handoff._loaded_module_list_head(kernel_base)

        handoff._u64 = lambda address: 0x1234
        with self.assertRaisesRegex(RuntimeError, "invalid"):
            handoff._loaded_module_list_head(kernel_base)

    def test_pe_identity_parses_only_bounded_arm64_pe32_plus_images(self):
        handoff = WindowsStorageHandoff(FakeHv())
        base = 0xFFFFF80001000000
        dos = bytearray(64)
        dos[:2] = b"MZ"
        struct.pack_into("<I", dos, 60, 0x100)
        coff = bytearray(24)
        coff[:4] = b"PE\0\0"
        struct.pack_into("<H", coff, 4, 0xAA64)
        struct.pack_into("<I", coff, 8, 0xE35F8AD4)
        struct.pack_into("<H", coff, 20, 0xF0)
        optional = bytearray(0xF0)
        struct.pack_into("<H", optional, 0, 0x20B)
        struct.pack_into("<I", optional, 56, 0x262000)
        struct.pack_into("<I", optional, 64, 0x263A59)
        reads = {
            (base, 64): bytes(dos),
            (base + 0x100, 24): bytes(coff),
            (base + 0x118, 0xF0): bytes(optional),
        }
        handoff._read = lambda address, size: reads.get((address, size))

        self.assertEqual(handoff._pe_identity(base), {
            "base": base,
            "size": 0x262000,
            "timestamp": 0xE35F8AD4,
            "checksum": 0x263A59,
        })
        struct.pack_into("<H", coff, 4, 0x8664)
        reads[(base + 0x100, 24)] = bytes(coff)
        self.assertIsNone(handoff._pe_identity(base))

    def test_controller_snapshot_is_read_only_and_decodes_right_port(self):
        hv = FakeHv()
        physical = XHCI_CONTROLLERS[1][2]
        hv.p.values.update({
            physical: 0x01100020,
            physical + 0x04: 0x02000420,
            physical + 0x18: 0x1000,
            physical + 0x20: 0x1,
            physical + 0x24: 0x4,
            physical + 0x420: 0x00000C03,
            physical + 0x430: 0,
            physical + 0xC118: 0x11,
            physical + 0xC120: 0x55330001,
            physical + 0xC130: 0x55667788,
            physical + 0xC134: 0x11223344,
            physical + 0xC200: 1 << 6,
            physical + 0xC2C0: 1 << 17,
            0x22200000 + 0x0C: 0x08,
        })

        report = WindowsStorageHandoff(hv).controller("xhc2")

        self.assertEqual(report["name"], "XHC2")
        self.assertTrue(report["ports"][0]["connected"])
        self.assertTrue(report["ports"][0]["enabled"])
        self.assertEqual(report["ports"][0]["speed"], 3)
        self.assertEqual(report["ports"][0]["speed_name"], "high-speed-usb2")
        self.assertEqual(report["ports"][0]["transport"], "usb2")
        self.assertEqual(report["negotiated_links"], [{
            "port": 1,
            "speed": "high-speed-usb2",
            "transport": "usb2",
        }])
        self.assertEqual(report["gbuserraddr"], 0x1122334455667788)
        self.assertTrue(report["dwc3_identity_ok"])
        self.assertTrue(report["xhci_host_system_error"])
        self.assertTrue(report["dwc3_bus_error_address_valid"])
        self.assertTrue(report["usb2_phy_suspended"])
        self.assertTrue(report["usb3_phy_suspended"])
        self.assertFalse(report["usb2_phy_soft_reset"])
        self.assertFalse(report["usb3_phy_soft_reset"])
        self.assertEqual(report["pipehandler"], 0x22200000)
        self.assertEqual(report["pipe_mux_ctrl"], 0x08)
        self.assertEqual(report["pipe_backend"], "usb3")
        self.assertIsNone(report["classification"])

    def test_boot_controller_dma_fabric_error_is_classified(self):
        hv = FakeHv()
        physical = XHCI_CONTROLLERS[0][2]
        hv.p.values.update({
            physical: 0x01100020,
            physical + 0x04: 0x02000420,
            physical + 0x24: 0x4,
            physical + 0xC118: 0x10,
        })

        report = WindowsStorageHandoff(hv).controller("xhc1")

        self.assertEqual(report["classification"], "boot-controller-dma-fabric-error")

    def test_hccparams_masks_static_streams_after_full64_guard(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.uasp = {"armed": True}
        handoff.state.storport = {"armed": True}

        value = handoff._read_hccparams1(
            XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
            0,
            32,
            label=XHCI_CONTROLLERS[0][0],
            physical=XHCI_CONTROLLERS[0][2],
        )

        self.assertEqual(value, 0x0238FFCD & ~HCCPARAMS1_MAX_PSA_MASK)

    def test_hccparams_prelinked_path_installs_both_guards_before_read(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff._loaded_module_list_head = lambda: 0
        calls = []

        def prepare():
            calls.append("prepare")
            handoff.state.storport = {"armed": True}
            handoff.state.uasp = {"armed": True}

        handoff.prepare_prelinked_boot_guards = prepare

        value = handoff._read_hccparams1(
            XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
            0,
            32,
            label=XHCI_CONTROLLERS[0][0],
            physical=XHCI_CONTROLLERS[0][2],
        )

        self.assertEqual(value, 0x0238FFCD & ~HCCPARAMS1_MAX_PSA_MASK)
        self.assertEqual(calls, ["prepare"])

    def test_hccparams_retries_storport_after_module_list_initializes(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.uasp = {"armed": True}
        handoff._loaded_module_list_head = lambda: 0xFFFFF80000001000
        checkpoints = []

        def checkpoint():
            checkpoints.append("hccparams1")
            handoff.state.storport = {"armed": True}

        handoff._early_windows_checkpoint = checkpoint

        value = handoff._read_hccparams1(
            XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
            0,
            32,
            label=XHCI_CONTROLLERS[0][0],
            physical=XHCI_CONTROLLERS[0][2],
        )

        self.assertEqual(checkpoints, ["hccparams1"])
        self.assertEqual(value, 0x0238FFCD & ~HCCPARAMS1_MAX_PSA_MASK)

    def test_missing_uasp_fails_closed_at_capability_read(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.storport = {"armed": True}
        handoff._loaded_module_list_head = lambda: 0xFFFFF80000001000
        handoff._find_module = lambda name: None

        with self.assertRaisesRegex(RuntimeError, "missed the pre-enumeration"):
            handoff._read_hccparams1(
                XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
                0,
                32,
                label=XHCI_CONTROLLERS[0][0],
                physical=XHCI_CONTROLLERS[0][2],
            )

    def test_new_storport_variant_requires_every_shifted_anchor(self):
        handoff = WindowsStorageHandoff(FakeHv())
        variant = STORPORT_VARIANTS[1]
        module = {
            "base": 0xFFFFF80001000000,
            "size": variant["size"],
            "timestamp": variant["timestamp"],
            "checksum": variant["checksum"],
        }
        words = dict(variant["signatures"])
        handoff._u32 = lambda address: words.get(address - module["base"])

        self.assertIs(handoff._storport_variant(module), variant)
        words[variant["patch_rva"]] ^= 1
        self.assertIsNone(handoff._storport_variant(module))

    def test_new_uasp_variant_requires_pe_identity_signatures_and_hash(self):
        handoff = WindowsStorageHandoff(FakeHv())
        variant = UASP_VARIANTS[1]
        module = {
            "base": 0xFFFFF80002000000,
            "size": variant["size"],
            "timestamp": variant["timestamp"],
            "checksum": variant["checksum"],
        }
        words = dict(UASP_SIGNATURES)
        handoff._u32 = lambda address: words.get(address - module["base"])
        handoff._read = lambda address, size: bytes(UASP_FIND_ADAPTER_SIZE)

        with patch(
            "auroradbg.windows_storage._canonical_uasp_hash",
            return_value=variant["function_sha256"],
        ):
            self.assertIs(handoff._uasp_variant(module), variant)

        module["checksum"] ^= 1
        with patch(
            "auroradbg.windows_storage._canonical_uasp_hash",
            return_value=variant["function_sha256"],
        ):
            self.assertIsNone(handoff._uasp_variant(module))

    def test_prelinked_scan_requires_one_exact_match_for_each_driver(self):
        handoff = WindowsStorageHandoff(FakeHv())
        del handoff._prelinked_modules_cache  # Simulate in-place live upgrade.
        kernel_base = 0xFFFFF80008000000
        storport_base = kernel_base - 0x400000
        uasp_base = kernel_base - 0x200000
        handoff._kernel_base = lambda: kernel_base
        handoff._pe_identity = lambda base: (
            {"base": base, "size": 1, "timestamp": 2, "checksum": 3}
            if base in (storport_base, uasp_base)
            else None
        )
        handoff._storport_variant = lambda module: (
            STORPORT_VARIANTS[0] if module["base"] == storport_base else None
        )
        handoff._uasp_variant = lambda module: (
            UASP_VARIANTS[0] if module["base"] == uasp_base else None
        )
        with patch(
            "auroradbg.windows_storage.STORPORT_VARIANTS",
            ({"size": 1},),
        ), patch(
            "auroradbg.windows_storage.UASP_VARIANTS",
            ({"size": 1},),
        ):
            modules = handoff._scan_prelinked_modules()

        self.assertEqual(modules["storport.sys"]["base"], storport_base)
        self.assertEqual(modules["uaspstor.sys"]["base"], uasp_base)

    def test_prelinked_scan_rejects_ambiguous_exact_identity(self):
        handoff = WindowsStorageHandoff(FakeHv())
        kernel_base = 0xFFFFF80008000000
        candidates = {kernel_base - 0x400000, kernel_base - 0x300000}
        handoff._kernel_base = lambda: kernel_base
        handoff._pe_identity = lambda base: (
            {"base": base, "size": 1} if base in candidates else None
        )
        handoff._storport_variant = lambda module: STORPORT_VARIANTS[0]
        handoff._uasp_variant = lambda module: UASP_VARIANTS[0]
        with patch(
            "auroradbg.windows_storage.STORPORT_VARIANTS",
            ({"size": 1},),
        ), patch(
            "auroradbg.windows_storage.UASP_VARIANTS",
            ({"size": 1},),
        ), self.assertRaisesRegex(RuntimeError, "match count is 2"):
            handoff._scan_prelinked_modules()

    def test_prepare_prelinked_boot_guards_is_idempotent_and_returns_identity(self):
        handoff = WindowsStorageHandoff(FakeHv())
        modules = {
            "storport.sys": {"name": "storport.sys", "base": 0x10000},
            "uaspstor.sys": {"name": "UASPStor.sys", "base": 0x20000},
        }
        handoff._loaded_module_list_head = lambda: 0
        handoff._scan_prelinked_modules = lambda: modules
        installs = []

        def install(module):
            installs.append(module["name"])
            handoff.state.storport = {"armed": True}

        def ensure():
            installs.append("UASPStor.sys")
            handoff.state.uasp = {"armed": True}

        handoff._install_storport_guard = install
        handoff._ensure_uasp_full64 = ensure

        first = handoff.prepare_prelinked_boot_guards()
        second = handoff.prepare_prelinked_boot_guards()

        self.assertEqual(installs, ["storport.sys", "UASPStor.sys"])
        self.assertEqual(first["modules"], modules)
        self.assertEqual(second["storport"], {"armed": True})

    def test_canonical_hash_accepts_direct_bl_and_winpe_blr(self):
        function = bytearray(UASP_FIND_ADAPTER_SIZE)
        for index, rva in enumerate(UASP_BRANCH_RVAS):
            offset = rva - UASP_FIND_ADAPTER_RVA
            word = 0xD63F0100 if index == 0 else 0x94000000 | index
            struct.pack_into("<I", function, offset, word)
        first = _canonical_uasp_hash(bytes(function))
        for rva in UASP_BRANCH_RVAS:
            struct.pack_into(
                "<I", function, rva - UASP_FIND_ADAPTER_RVA, 0x94000000
            )
        self.assertEqual(first, _canonical_uasp_hash(bytes(function)))

    def test_patch_is_register_preserving_hvcall_pair(self):
        mov, brk = struct.unpack("<2I", UASP_REPLACEMENT)
        self.assertEqual((mov >> 5) & 0xFFFF, UASP_HVCALL_ID)
        self.assertEqual(brk & 0xFFE0001F, 0xD4200000)
        self.assertEqual(len(UASP_FIND_ADAPTER_SHA256), 64)

    def test_storport_patch_takes_existing_null_fallback(self):
        self.assertEqual(STORPORT_ORIGINAL, bytes.fromhex("681240f9280300b4"))
        self.assertEqual(STORPORT_REPLACEMENT, bytes.fromhex("7f1200f919000014"))

    def test_hccparams_fails_if_early_storport_checkpoint_missed(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.uasp = {"armed": True}
        handoff._loaded_module_list_head = lambda: 0xFFFFF80000001000
        checkpoints = []
        handoff._early_windows_checkpoint = lambda: checkpoints.append(
            "hccparams1"
        )

        with self.assertRaisesRegex(RuntimeError, "pre-adapter checkpoint"):
            handoff._read_hccparams1(
                XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
                0,
                32,
                label=XHCI_CONTROLLERS[0][0],
                physical=XHCI_CONTROLLERS[0][2],
            )
        self.assertEqual(checkpoints, ["hccparams1"])


if __name__ == "__main__":
    unittest.main()
