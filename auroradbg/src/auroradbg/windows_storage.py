# SPDX-License-Identifier: MIT
"""Boot-critical Windows USB storage policy installed before ``hv.start()``.

The J414s guest has no RAM below 4 GiB.  Windows 26200's ARM64 UASPStor leaves
Storport's DMA capability at ``SCSI_DMA64_SYSTEM_SUPPORTED`` (0x80), causing a
32-bit allocation ceiling and INACCESSIBLE_BOOT_DEVICE.  This module carries
only the hardware-proven, exact-image guarded correction and the paired xHCI
software-stream policy; it is not a general Windows debugger.
"""
from __future__ import annotations

import hashlib
import json
import struct
from dataclasses import dataclass, field


XHCI_CONTROLLERS = (
    ("left / boot", 0x60000000, 0xB02280000),
    ("right", 0x61000000, 0xF02280000),
)

XHCI_SPEED_NAMES = {
    0: "undefined",
    1: "full-speed",
    2: "low-speed",
    3: "high-speed-usb2",
    4: "superspeed-usb3",
    5: "superspeed-plus",
}
XHCI_INTERRUPT_LINES = {"left / boot": (37, 1274), "right": (39, 1292)}
XHCI_DRD_PATHS = {
    "left / boot": "/arm-io/usb-drd1",
    "right": "/arm-io/usb-drd2",
}
HCCPARAMS1_OFFSET = 0x10
HCCPARAMS1_MAX_PSA_MASK = 0xF << 12
HCCPARAMS1_AC64 = 1

# Only the boot controller carries UASP storage and needs the software-stream
# guard.  Keep XHC2 native: masking its capability did not restore Ethernet or
# desktop startup and was the sole handoff delta from the known-good boot.
XHCI_STREAM_GUARD_LABELS = frozenset(("left / boot",))

# Exact 26200.8037 ntkrnlmp public-symbol layout used by the qualified image.
NT_VECTORS_RVA = 0x62F800
NT_KERNEL_WINDOW = 0x2000000
NT_PS_LOADED_MODULE_LIST_RVA = 0xD6A7E0
CANONICAL_MASK = 0xFFFF000000000000

UASP_IMAGE_SIZE = 0x1A000
UASP_FIND_ADAPTER_RVA = 0x3220
UASP_FIND_ADAPTER_SIZE = 0x178
UASP_PATCH_RVA = 0x3308
UASP_FIND_ADAPTER_SHA256 = (
    "02c87289013fec3132bd0369704669fabaabda0c305a267b7b039c409065c933"
)
UASP_BRANCH_RVAS = (0x3258, 0x3264, 0x3330, 0x3354, 0x3378)
UASP_SIGNATURES = {
    0x3220: 0xD503237F,
    0x3250: 0xAA0503F3,
    0x3254: 0xAA0603F8,
    0x32D8: 0x52800068,
    0x3308: 0x39024E7F,
    0x330C: 0x3900031F,
    0x3310: 0xF9403682,
    0x3314: 0xB4000342,
    0x332C: 0x528005A0,
    0x337C: 0x52800020,
    0x3394: 0xD65F03C0,
    0x3398: 0x000005B8,
}
UASP_HVCALL_ID = 0x5355
UASP_ORIGINAL = struct.pack("<2I", 0x39024E7F, 0x3900031F)
UASP_REPLACEMENT = struct.pack(
    "<2I",
    0x52800000 | (UASP_HVCALL_ID << 5),
    0xD4200000 | (0x4242 << 5),
)

STORPORT_IMAGE_SIZE = 0x25C000
STORPORT_PATCH_RVA = 0x92AD4
STORPORT_ORIGINAL = bytes.fromhex("681240f9280300b4")
STORPORT_REPLACEMENT = bytes.fromhex("7f1200f919000014")
STORPORT_SIGNATURES = {
    0x928A0: 0xD503237F,
    0x92ACC: 0x91210260,
    0x92AD4: 0xF9401268,
    0x92AD8: 0xB4000328,
    0x92ADC: 0x91006100,
    0x92AE0: 0x90000688,
    0x92AE4: 0xF940B108,
    0x92AEC: 0xF9400300,
    0x92B3C: 0xF94002CA,
}

# Windows can reach xHCI capability probing while boot drivers are resident as
# prelinked images but PsLoadedModuleList.Flink is still zero.  The second
# qualified 26200 image set has padded PE images and a shifted Storport
# function.  Each variant is accepted only by its complete independent
# identity: PE dimensions/provenance plus every instruction anchor (and, for
# UASPStor, the canonical whole-function digest).
STORPORT_VARIANTS = (
    {
        "size": STORPORT_IMAGE_SIZE,
        "patch_rva": STORPORT_PATCH_RVA,
        "signatures": STORPORT_SIGNATURES,
    },
    {
        "size": 0x262000,
        "timestamp": 0xE35F8AD4,
        "checksum": 0x263A59,
        "patch_rva": 0x949A4,
        "signatures": {
            0x94770: 0xD503237F,
            0x9499C: 0x91210260,
            0x949A4: 0xF9401268,
            0x949A8: 0xB4000328,
            0x949AC: 0x91006100,
            0x949B0: 0xB0000688,
            0x949B4: 0xF940B508,
            0x949BC: 0xF9400300,
            0x94A0C: 0xF94002CA,
        },
    },
)
UASP_VARIANTS = (
    {
        "size": UASP_IMAGE_SIZE,
        "function_sha256": UASP_FIND_ADAPTER_SHA256,
    },
    {
        "size": 0x1B000,
        "timestamp": 0xC54F0901,
        "checksum": 0x1E79E,
        "function_sha256": (
            "436628e6b12bb298647e48e54a5a7eac23102fdeb4c278f9a741217494c9f640"
        ),
    },
)
PRELINKED_SCAN_WINDOW = 0x8000000
PE_IMAGE_ALIGNMENT = 0x10000
PE_MACHINE_ARM64 = 0xAA64
PE32_PLUS_MAGIC = 0x20B


def _canonical_uasp_hash(function_bytes: bytes) -> str:
    if len(function_bytes) != UASP_FIND_ADAPTER_SIZE:
        raise RuntimeError("short UaspFindAdapter identity read")
    canonical = bytearray(function_bytes)
    for branch_rva in UASP_BRANCH_RVAS:
        offset = branch_rva - UASP_FIND_ADAPTER_RVA
        word = struct.unpack_from("<I", canonical, offset)[0]
        if (word & 0xFC000000) == 0x94000000:
            canonical_word = 0x94000000
        elif word == 0xD63F0100:  # WinPE resolves the same import as BLR x8.
            canonical_word = 0x94000000
        else:
            raise RuntimeError(
                f"UASPStor loader branch identity mismatch at RVA "
                f"{branch_rva:#x}: got {word:#010x}"
            )
        struct.pack_into("<I", canonical, offset, canonical_word)
    return hashlib.sha256(canonical).hexdigest()


@dataclass(slots=True)
class WindowsStorageState:
    hooks: list[int] = field(default_factory=list)
    uasp: dict | None = None
    storport: dict | None = None
    reported: set[str] = field(default_factory=set)


class WindowsStorageHandoff:
    def __init__(self, hv):
        self.hv = hv
        self.p = hv.p
        self.state = WindowsStorageState()
        self._prelinked_modules_cache = None
        self._original_handle_msr = None

    def install(self) -> WindowsStorageState:
        # Storport can materialize the provisional boot unit before xHCI's
        # first capability read.  Use the same early Windows-only checkpoint
        # as the qualified storage baseline: an AP's trapped ID-register/MSR
        # access after NT installs a canonical VBAR.  The HCCPARAMS hook below
        # refuses to continue unless this early patch actually landed.
        original_handle_msr = self.hv.handle_msr
        self._original_handle_msr = original_handle_msr

        def handle_msr(ctx, iss=None):
            if not getattr(self, "_disabled", False):
                self._early_windows_checkpoint()
            if iss is None:
                return original_handle_msr(ctx)
            return original_handle_msr(ctx, iss)

        self.hv.handle_msr = handle_msr
        for label, guest, physical in XHCI_CONTROLLERS:
            if label not in XHCI_STREAM_GUARD_LABELS:
                continue
            address = guest + HCCPARAMS1_OFFSET

            def read(base, offset, width, *, _label=label, _physical=physical):
                return self._read_hccparams1(
                    base, offset, width, label=_label, physical=_physical
                )

            self.hv.map_hook(address, 4, read=read)
            self.state.hooks.append(address)
        print("Windows USB storage: Full64 guard and software-stream policy armed")
        return self.state

    def status(self) -> dict:
        """Return the current boot-storage guard state without changing it."""
        return {
            "disabled": bool(getattr(self, "_disabled", False)),
            "hooks": list(self.state.hooks),
            "reported": sorted(self.state.reported),
            "storport": self.state.storport,
            "uasp": self.state.uasp,
        }

    def disable(self) -> dict:
        """Restore binary patches and make armed HCC hooks pass through.

        This is for an already-paused legacy boot. It is exact and idempotent:
        executable bytes must be either our replacement or qualified original,
        the UASP hvcall is removed only after its site is restored, and every
        recorded HCC hook must resolve uniquely. The current hook PTE remains
        in place but becomes a raw physical read so the faulting instruction
        can retry without a reboot; future boots do not install it at all.
        """
        restored = []
        uasp = self.state.uasp
        if uasp is not None:
            address = uasp["address"]
            current = self._read(address, len(UASP_REPLACEMENT))
            if current == UASP_REPLACEMENT:
                self._write_executable(
                    address, UASP_REPLACEMENT, UASP_ORIGINAL,
                    "UASPStor Full64 hook disable",
                )
                restored.append("UASPStor Full64 hook")
            elif current != UASP_ORIGINAL:
                raise RuntimeError("UASPStor Full64 hook has foreign bytes")
            self.hv.hvcall_handlers.pop(UASP_HVCALL_ID, None)
            uasp["armed"] = False
            uasp["disabled"] = True

        storport = self.state.storport
        if storport is not None:
            address = storport["address"]
            current = self._read(address, len(STORPORT_REPLACEMENT))
            if current == STORPORT_REPLACEMENT:
                self._write_executable(
                    address, STORPORT_REPLACEMENT, STORPORT_ORIGINAL,
                    "Storport ForwardIo guard disable",
                )
                restored.append("Storport ForwardIo guard")
            elif current != STORPORT_ORIGINAL:
                raise RuntimeError("Storport ForwardIo guard has foreign bytes")
            storport["armed"] = False
            storport["disabled"] = True

        for address in self.state.hooks:
            matches = [
                index for index, entry in enumerate(self.hv.vm_hooks)
                if entry[2] == address
            ]
            if len(matches) != 1:
                raise RuntimeError(
                    f"HCCPARAMS1 hook {address:#x} match count is {len(matches)}, "
                    "expected exactly one"
                )
            index = matches[0]
            old_read, old_write, base, kwargs = self.hv.vm_hooks[index]
            if old_read is None or old_write is not None:
                raise RuntimeError(f"HCCPARAMS1 hook {address:#x} shape changed")
            physical = next(
                physical
                for _label, guest, physical in XHCI_CONTROLLERS
                if guest + HCCPARAMS1_OFFSET == address
            )

            def passthrough(
                hook_base, offset, width, *,
                _address=address, _physical=physical,
            ):
                if hook_base + offset != _address or width != 32:
                    raise RuntimeError(
                        f"unexpected pass-through HCCPARAMS1 access "
                        f"{hook_base + offset:#x}/w{width}"
                    )
                return self.p.read32(_physical + HCCPARAMS1_OFFSET)

            self.hv.vm_hooks[index] = (passthrough, None, base, kwargs)

        original_handle_msr = getattr(self, "_original_handle_msr", None)
        if original_handle_msr is not None:
            self.hv.handle_msr = original_handle_msr
            self._original_handle_msr = None

        self._disabled = True
        return {"restored": restored, **self.status()}

    def module(self, name: str) -> dict | None:
        """Return a loaded Windows kernel module's name, base, and image size."""
        if not isinstance(name, str) or not name.strip():
            raise ValueError("module name must be a non-empty string")
        found = self._find_module(name.strip())
        return dict(found) if found is not None else None

    def uasp_module(self) -> dict | None:
        """Confirm the Windows USB Attached SCSI miniport is loaded."""
        return self.module("UASPStor.sys")

    def left_controller(self) -> dict:
        """Read the left boot xHCI/DWC3 controller without writes."""
        return self.controller("left")

    def controller(self, name: str = "right") -> dict:
        """Read one xHCI/DWC3 controller's postmortem state without writes."""
        wanted = name.strip().casefold()
        aliases = {
            "left": "left / boot", "boot": "left / boot", "xhc1": "left / boot",
            "right": "right", "xhc2": "right",
        }
        wanted = aliases.get(wanted, wanted)
        match = next(
            (item for item in XHCI_CONTROLLERS if item[0].casefold() == wanted),
            None,
        )
        if match is None:
            raise ValueError("controller must be left/xhc1 or right/xhc2")
        label, guest, physical = match
        errors = {}

        def read32(offset, field):
            value, error = self._guarded_phys32(physical + offset)
            if error:
                errors[field] = error
            return value

        capability = read32(0x00, "capability")
        caplength = capability & 0xFF if capability is not None else None
        hcsparams1 = read32(0x04, "hcsparams1")
        rtsoff = read32(0x18, "rtsoff")
        operational = physical + caplength if caplength is not None else None
        report = {
            "name": "XHC1" if label == "left / boot" else "XHC2",
            "role": label,
            "guest_base": guest,
            "physical_base": physical,
            "caplength": caplength,
            "hciversion": capability >> 16 if capability is not None else None,
            "hcsparams1": hcsparams1,
            "hccparams1": read32(HCCPARAMS1_OFFSET, "hccparams1"),
            "max_slots": hcsparams1 & 0xFF if hcsparams1 is not None else None,
            "max_interrupters": (
                (hcsparams1 >> 8) & 0x7FF if hcsparams1 is not None else None
            ),
            "max_ports": (hcsparams1 >> 24) & 0xFF if hcsparams1 is not None else None,
            "rtsoff": rtsoff,
            "ports": [],
        }
        if operational is not None:
            for field, offset in (
                ("usbcmd", 0x00), ("usbsts", 0x04), ("pagesize", 0x08),
                ("config", 0x38),
            ):
                report[field] = read32(operational - physical + offset, field)
            lo = read32(operational - physical + 0x30, "dcbaap_lo")
            hi = read32(operational - physical + 0x34, "dcbaap_hi")
            report["dcbaap"] = None if lo is None or hi is None else (hi << 32) | lo
            max_ports = min(report["max_ports"] or 0, 8)
            for index in range(max_ports):
                value = read32(
                    operational - physical + 0x400 + index * 0x10,
                    f"portsc{index + 1}",
                )
                speed = None if value is None else (value >> 10) & 0xF
                connected = None if value is None else bool(value & 1)
                report["ports"].append({
                    "port": index + 1,
                    "portsc": value,
                    "connected": connected,
                    "enabled": None if value is None else bool(value & 2),
                    "speed": speed,
                    "speed_name": None if speed is None else XHCI_SPEED_NAMES.get(
                        speed, f"protocol-speed-id-{speed}"
                    ),
                    "transport": (
                        None if not connected or speed is None else
                        "usb3" if speed >= 4 else "usb2"
                    ),
                    "link_state": None if value is None else (value >> 5) & 0xF,
                })
        report["negotiated_links"] = [
            {
                "port": port["port"],
                "speed": port["speed_name"],
                "transport": port["transport"],
            }
            for port in report["ports"] if port["connected"]
        ]
        for field, offset in (
            ("gctl", 0xC110), ("gsts", 0xC118), ("gsnpsid", 0xC120),
            ("gbuserraddr_lo", 0xC130), ("gbuserraddr_hi", 0xC134),
            ("gusb2phycfg0", 0xC200), ("gusb3pipectl0", 0xC2C0),
        ):
            report[field] = read32(offset, field)
        report["usb2_phy_suspended"] = (
            None if report["gusb2phycfg0"] is None else
            bool(report["gusb2phycfg0"] & (1 << 6))
        )
        report["usb3_phy_suspended"] = (
            None if report["gusb3pipectl0"] is None else
            bool(report["gusb3pipectl0"] & (1 << 17))
        )
        report["usb2_phy_soft_reset"] = (
            None if report["gusb2phycfg0"] is None else
            bool(report["gusb2phycfg0"] & (1 << 31))
        )
        report["usb3_phy_soft_reset"] = (
            None if report["gusb3pipectl0"] is None else
            bool(report["gusb3pipectl0"] & (1 << 31))
        )
        try:
            pipehandler = int(self.hv.adt[XHCI_DRD_PATHS[label]].get_reg(3)[0])
            mux_ctrl, pipe_error = self._guarded_phys32(pipehandler + 0x0C)
            if pipe_error:
                errors["pipe_mux_ctrl"] = pipe_error
        except Exception as error:
            pipehandler = None
            mux_ctrl = None
            errors["pipehandler"] = f"{type(error).__name__}: {error}"
        report["pipehandler"] = pipehandler
        report["pipe_mux_ctrl"] = mux_ctrl
        report["pipe_backend"] = {
            0x08: "usb3",
            0x11: "usb4-tunnel",
            0x22: "dummy",
        }.get(mux_ctrl, None if mux_ctrl is None else "unknown")
        snpsid = report["gsnpsid"]
        report["dwc3_identity_ok"] = (
            snpsid is not None and (snpsid >> 16) in (0x5533, 0x3331)
        )
        report["dwc3_mode"] = (
            None if report["gsts"] is None else report["gsts"] & 0x3
        )
        report["dwc3_bus_error_address_valid"] = (
            None if report["gsts"] is None else bool(report["gsts"] & (1 << 4))
        )
        # Compatibility spelling retained for callers of the first snapshot
        # API; bit 4 means BUSERRADDRVLD, not a generic error summary.
        report["dwc3_bus_error"] = report["dwc3_bus_error_address_valid"]
        report["xhci_host_system_error"] = (
            None if report.get("usbsts") is None else bool(report["usbsts"] & 0x4)
        )
        report["classification"] = (
            "boot-controller-dma-fabric-error"
            if label == "left / boot"
            and report["xhci_host_system_error"]
            and report["dwc3_bus_error_address_valid"]
            else None
        )
        lo, hi = report["gbuserraddr_lo"], report["gbuserraddr_hi"]
        report["gbuserraddr"] = None if lo is None or hi is None else (hi << 32) | lo
        report["interrupt"] = self._interrupt_state(label)
        report["errors"] = errors
        return report

    def controllers(self) -> list[dict]:
        """Read both xHCI controllers, with XHC1 retained as the control."""
        return [self.controller("left"), self.controller("right")]

    def _guarded_phys32(self, address: int) -> tuple[int | None, str | None]:
        """Read MMIO under m1n1's exception guard when the API supports it."""
        guard_enabled = False
        guard = None
        try:
            try:
                from m1n1.proxy import GUARD as guard
            except ImportError:
                # Unit tests and API consumers may provide a minimal proxy
                # without importing the m1n1 Python package. The direct read
                # remains useful there; live targets use the guard below.
                pass

            if guard is not None and hasattr(self.p, "set_exc_guard") and hasattr(self.p, "get_exc_count"):
                self.p.set_exc_guard(guard.SKIP | guard.SILENT)
                guard_enabled = True
            value = int(self.p.read32(address)) & 0xFFFFFFFF
            if guard_enabled and int(self.p.get_exc_count()):
                return None, f"MMIO fault at {address:#x}"
            return value, None
        except Exception as error:
            return None, f"{type(error).__name__}: {error}"
        finally:
            if guard_enabled:
                try:
                    self.p.set_exc_guard(guard.OFF)
                except Exception:
                    pass

    def _interrupt_state(self, label: str) -> dict:
        gsiv, line = XHCI_INTERRUPT_LINES[label]
        try:
            aic = int(self.hv.adt["/arm-io/aic"].get_reg(0)[0])
        except Exception:
            try:
                aic = int(self.hv.adt["/arm-io/aic2"].get_reg(0)[0])
            except Exception as error:
                return {"gsiv": gsiv, "line": line, "error": str(error)}
        word = (line >> 5) * 4
        bit = 1 << (line & 31)
        mask, mask_error = self._guarded_phys32(aic + 0x6400 + word)
        hardware, hardware_error = self._guarded_phys32(aic + 0x6800 + word)
        return {
            "gsiv": gsiv,
            "line": line,
            "aic_base": aic,
            "masked": None if mask is None else bool(mask & bit),
            "asserted": None if hardware is None else bool(hardware & bit),
            "mask_word": mask,
            "hardware_word": hardware,
            "errors": [error for error in (mask_error, hardware_error) if error],
        }

    def _read_hccparams1(self, base, offset, width, *, label, physical):
        expected = next(
            guest + HCCPARAMS1_OFFSET
            for item_label, guest, _ in XHCI_CONTROLLERS
            if item_label == label
        )
        if base + offset != expected or width != 32:
            raise RuntimeError(
                f"unexpected {label} HCCPARAMS1 access "
                f"{base + offset:#x}/w{width}"
            )
        if self.state.storport is None:
            if self._loaded_module_list_head() == 0:
                self.prepare_prelinked_boot_guards()
            else:
                self._early_windows_checkpoint()
        if self.state.storport is None:
            raise RuntimeError(
                "Storport Forwarded-I/O guard missed the pre-adapter checkpoint"
            )
        self._ensure_uasp_full64()
        raw = self.p.read32(physical + HCCPARAMS1_OFFSET)
        masked = raw & ~HCCPARAMS1_MAX_PSA_MASK
        if label not in self.state.reported:
            print(
                f"Windows xHCI HCCPARAMS1 ({label}): "
                f"{raw:#010x}->{masked:#010x} (MaxPSASize disabled)"
            )
            self.state.reported.add(label)
        return masked

    def _read(self, address: int, size: int) -> bytes | None:
        try:
            return bytes(self.hv.readmem(address, size))
        except Exception:
            return None

    def _u64(self, address):
        data = self._read(address, 8)
        return struct.unpack("<Q", data)[0] if data and len(data) == 8 else None

    def _u32(self, address):
        data = self._read(address, 4)
        return struct.unpack("<I", data)[0] if data and len(data) == 4 else None

    def _u8(self, address):
        data = self._read(address, 1)
        return data[0] if data else None

    def _write_u8(self, address, value):
        self.hv.writemem(address, bytes((value & 0xFF,)))

    @staticmethod
    def _is_kernel_pointer(value):
        return value is not None and value & CANONICAL_MASK == CANONICAL_MASK

    def _kernel_base(self):
        from m1n1.sysreg import VBAR_EL12

        vbar = int(self.hv.u.mrs(VBAR_EL12))
        candidate = vbar - NT_VECTORS_RVA
        if self._read(candidate, 2) == b"MZ":
            return candidate
        for address in range(
            vbar & ~0xFFFF, max(0, vbar - NT_KERNEL_WINDOW), -0x10000
        ):
            if self._read(address, 2) == b"MZ":
                return address
        raise RuntimeError(f"cannot derive ntoskrnl base from VBAR_EL1={vbar:#x}")

    def _loaded_module_list_head(self, kernel_base=None):
        """Return PsLoadedModuleList.Flink, including its zero boot sentinel."""
        if kernel_base is None:
            kernel_base = self._kernel_base()
        head = kernel_base + NT_PS_LOADED_MODULE_LIST_RVA
        current = self._u64(head)
        if current is None:
            raise RuntimeError("cannot read PsLoadedModuleList head")
        if current != 0 and current != head and not self._is_kernel_pointer(current):
            raise RuntimeError(
                f"invalid PsLoadedModuleList head pointer: {current:#x}"
            )
        return current

    def _pe_identity(self, base):
        """Parse the bounded identity fields of one mapped ARM64 PE image."""
        dos = self._read(base, 64)
        if not dos or len(dos) != 64 or dos[:2] != b"MZ":
            return None
        pe_offset = struct.unpack_from("<I", dos, 60)[0]
        if pe_offset < 64 or pe_offset > 4096:
            return None
        coff = self._read(base + pe_offset, 24)
        if not coff or len(coff) != 24 or coff[:4] != b"PE\0\0":
            return None
        machine = struct.unpack_from("<H", coff, 4)[0]
        timestamp = struct.unpack_from("<I", coff, 8)[0]
        optional_size = struct.unpack_from("<H", coff, 20)[0]
        if machine != PE_MACHINE_ARM64 or optional_size < 68 or optional_size > 1024:
            return None
        optional = self._read(base + pe_offset + 24, optional_size)
        if not optional or len(optional) != optional_size:
            return None
        if struct.unpack_from("<H", optional, 0)[0] != PE32_PLUS_MAGIC:
            return None
        size = struct.unpack_from("<I", optional, 56)[0]
        checksum = struct.unpack_from("<I", optional, 64)[0]
        if size == 0 or size > PRELINKED_SCAN_WINDOW:
            return None
        return {
            "base": base,
            "size": size,
            "timestamp": timestamp,
            "checksum": checksum,
        }

    def _variant_pe_matches(self, module, variant):
        if module["size"] != variant["size"]:
            return False
        if any(field not in module for field in ("timestamp", "checksum")):
            identity = self._pe_identity(module["base"])
            if identity is None or identity["size"] != module["size"]:
                return False
            module.update(identity)
        return (
            (
                "timestamp" not in variant
                or module.get("timestamp") == variant["timestamp"]
            )
            and (
                "checksum" not in variant
                or module.get("checksum") == variant["checksum"]
            )
        )

    def _storport_variant(self, module):
        for variant in STORPORT_VARIANTS:
            if not self._variant_pe_matches(module, variant):
                continue
            if all(
                self._u32(module["base"] + rva) == expected
                for rva, expected in variant["signatures"].items()
            ):
                return variant
        return None

    def _uasp_variant(self, module):
        for variant in UASP_VARIANTS:
            if not self._variant_pe_matches(module, variant):
                continue
            if not all(
                self._u32(module["base"] + rva) == expected
                for rva, expected in UASP_SIGNATURES.items()
            ):
                continue
            function = self._read(
                module["base"] + UASP_FIND_ADAPTER_RVA,
                UASP_FIND_ADAPTER_SIZE,
            )
            try:
                digest = _canonical_uasp_hash(function or b"")
            except RuntimeError:
                continue
            if digest == variant["function_sha256"]:
                return variant
        return None

    def _scan_prelinked_modules(self):
        # getattr keeps this compatible with a paused run_guest whose existing
        # handoff instance is upgraded to this class in place before retrying
        # the faulting MMIO instruction.
        cache = getattr(self, "_prelinked_modules_cache", None)
        if cache is not None:
            return cache
        kernel_base = self._kernel_base()
        start = max(0, kernel_base - PRELINKED_SCAN_WINDOW)
        start = (start + PE_IMAGE_ALIGNMENT - 1) & ~(PE_IMAGE_ALIGNMENT - 1)
        matches = {"storport.sys": [], "UASPStor.sys": []}
        target_sizes = {
            variant["size"]
            for variant in (*STORPORT_VARIANTS, *UASP_VARIANTS)
        }
        for base in range(start, kernel_base, PE_IMAGE_ALIGNMENT):
            module = self._pe_identity(base)
            if module is None or module["size"] not in target_sizes:
                continue
            if self._storport_variant(module) is not None:
                matches["storport.sys"].append(dict(module, name="storport.sys"))
            if self._uasp_variant(module) is not None:
                matches["UASPStor.sys"].append(dict(module, name="UASPStor.sys"))
        resolved = {}
        for name, candidates in matches.items():
            if len(candidates) != 1:
                raise RuntimeError(
                    f"prelinked {name} identity match count is {len(candidates)}, "
                    "expected exactly one"
                )
            resolved[name.casefold()] = candidates[0]
        self._prelinked_modules_cache = resolved
        return resolved

    def prepare_prelinked_boot_guards(self):
        """Resolve prelinked boot drivers and install both exact guards.

        This is also the safe recovery operation for a guest paused on its
        first trapped HCCPARAMS1 load: the caller can invoke it while paused,
        inspect the returned identities, and continue only after both guarded
        executable writes have passed readback.
        """
        if self._loaded_module_list_head() != 0:
            raise RuntimeError("PsLoadedModuleList is already initialized")
        modules = self._scan_prelinked_modules()
        if self.state.storport is None:
            self._install_storport_guard(modules["storport.sys"])
        if self.state.uasp is None:
            self._ensure_uasp_full64()
        return {
            "modules": {name: dict(module) for name, module in modules.items()},
            "storport": self.state.storport,
            "uasp": self.state.uasp,
        }

    def _find_prelinked_module(self, wanted_name):
        module = self._scan_prelinked_modules().get(wanted_name.casefold())
        if module is None:
            raise RuntimeError(f"prelinked {wanted_name} identity is unavailable")
        return dict(module)

    def _unicode_string(self, address):
        data = self._read(address, 16)
        if not data or len(data) != 16:
            return None
        length, maximum, _padding, buffer = struct.unpack("<HHIQ", data)
        if not buffer or length == 0 or length > maximum or length > 1024:
            return None
        raw = self._read(buffer, length)
        return raw.decode("utf-16-le", errors="replace") if raw else None

    def _find_module(self, wanted_name):
        kernel_base = self._kernel_base()
        head = kernel_base + NT_PS_LOADED_MODULE_LIST_RVA
        current = self._loaded_module_list_head(kernel_base)
        seen = set()
        while (
            self._is_kernel_pointer(current)
            and current != head
            and current not in seen
            and len(seen) < 256
        ):
            seen.add(current)
            dll_base = self._u64(current + 0x30)
            image_size = self._u32(current + 0x40)
            name = self._unicode_string(current + 0x58)
            if (
                name
                and name.casefold() == wanted_name.casefold()
                and self._is_kernel_pointer(dll_base)
                and image_size
            ):
                return {"name": name, "base": dll_base, "size": image_size}
            current = self._u64(current)
        return None

    def _early_windows_checkpoint(self):
        if self.state.storport is not None:
            return
        from m1n1.sysreg import VBAR_EL12

        vbar = int(self.hv.u.mrs(VBAR_EL12))
        if not self._is_kernel_pointer(vbar):
            return
        module = self._find_module("storport.sys")
        if module is None:
            return
        self._install_storport_guard(module)

    def _install_storport_guard(self, module):
        variant = self._storport_variant(module)
        if variant is None:
            raise RuntimeError("Storport RaidUnitAllocateResources identity mismatch")
        address = module["base"] + variant["patch_rva"]
        physical = self._write_executable(
            address,
            STORPORT_ORIGINAL,
            STORPORT_REPLACEMENT,
            "Storport unit ForwardIo NULL fallback",
        )
        self.state.storport = {
            "module": dict(module),
            "address": address,
            "physical": physical,
            "original": STORPORT_ORIGINAL.hex(),
            "replacement": STORPORT_REPLACEMENT.hex(),
        }
        print(
            f"WIN STORPORT UNIT FORWARDED IO NULL {address:#x} "
            f"(pa={physical:#x})"
        )

    def _write_executable(self, address, expected, replacement, label):
        if self._read(address, len(expected)) != expected:
            raise RuntimeError(f"{label} identity changed before patch")
        if (address & 0xFFF) + len(expected) > 0x1000:
            raise RuntimeError(f"{label} crosses a guest page")
        physical = self.p.hv_translate(address, False, False)
        if physical == 0:
            raise RuntimeError(f"cannot translate {label} at {address:#x}")
        self.hv.iface.writemem(physical, replacement)
        self.p.dc_cvau(physical, len(replacement))
        self.hv.u.exec("dsb ish")
        self.p.ic_ialluis()
        self.hv.u.exec("dsb ish")
        self.hv.u.exec("isb")
        if self._read(address, len(replacement)) != replacement:
            raise RuntimeError(f"{label} failed readback")
        return physical

    def _ensure_uasp_full64(self):
        if self.state.uasp is not None:
            return
        module_list = self._loaded_module_list_head()
        module = (
            self._find_prelinked_module("UASPStor.sys")
            if module_list == 0
            else self._find_module("UASPStor.sys")
        )
        if module is None:
            raise RuntimeError(
                "UASPStor full64 guard missed the pre-enumeration checkpoint"
            )
        variant = self._uasp_variant(module)
        if variant is None:
            raise RuntimeError("UASPStor UaspFindAdapter identity mismatch")
        function = self._read(
            module["base"] + UASP_FIND_ADAPTER_RVA, UASP_FIND_ADAPTER_SIZE
        )
        digest = _canonical_uasp_hash(function or b"")
        if digest != variant["function_sha256"]:
            raise RuntimeError(
                "UASPStor UaspFindAdapter canonical identity mismatch: "
                f"expected {variant['function_sha256']}, got {digest}"
            )
        hccparams1 = self.p.read32(
            XHCI_CONTROLLERS[0][2] + HCCPARAMS1_OFFSET
        )
        if not (hccparams1 & HCCPARAMS1_AC64):
            raise RuntimeError(
                f"refusing UASP Full64 correction: xHCI AC64 is clear in "
                f"HCCPARAMS1={hccparams1:#010x}"
            )
        handlers = self.hv.hvcall_handlers
        if handlers.get(UASP_HVCALL_ID) is not None:
            raise RuntimeError(f"m1n1 hvcall {UASP_HVCALL_ID:#x} is occupied")

        address = module["base"] + UASP_PATCH_RVA
        state = {
            "module": dict(module),
            "address": address,
            "hccparams1": hccparams1,
            "function_sha256": digest,
            "hits": [],
            "armed": False,
            "failure": None,
        }

        def restore_site():
            if state["armed"]:
                self._write_executable(
                    address, UASP_REPLACEMENT, UASP_ORIGINAL,
                    "UASPStor Full64 hook restore",
                )
                state["armed"] = False
            handlers.pop(UASP_HVCALL_ID, None)

        def hook(ctx):
            expected_elr = address + 4
            if int(ctx.elr) != expected_elr:
                state["failure"] = "foreign_hvcall"
                raise RuntimeError(
                    f"UASP Full64 hvcall from {int(ctx.elr):#x}, "
                    f"expected {expected_elr:#x}"
                )
            config, again = int(ctx.regs[19]), int(ctx.regs[24])

            def replay(message):
                state["failure"] = message
                ctx.elr = address
                restore_site()
                raise RuntimeError(message)

            if not self._is_kernel_pointer(config) or not self._is_kernel_pointer(again):
                replay("UaspFindAdapter callback pointers are invalid")
            dma_before = self._u8(config + 0x90)
            wmi_before = self._u8(config + 0x93)
            again_before = self._u8(again)
            if dma_before not in (0x80, 0x03):
                replay(f"UaspFindAdapter DMA64 input changed: {dma_before!r}")
            if not state["hits"] and dma_before != 0x80:
                replay(f"first UaspFindAdapter DMA64 input is {dma_before!r}")
            if wmi_before is None or again_before is None:
                replay("UaspFindAdapter displaced-store inputs are unreadable")
            try:
                self._write_u8(config + 0x90, 0x03)
                self._write_u8(config + 0x93, 0)
                self._write_u8(again, 0)
                if (
                    self._u8(config + 0x90) != 0x03
                    or self._u8(config + 0x93) != 0
                    or self._u8(again) != 0
                ):
                    raise RuntimeError("UASPStor Full64 data write failed readback")
            except Exception as error:
                rollback_ok = False
                try:
                    self._write_u8(config + 0x90, dma_before)
                    self._write_u8(config + 0x93, wmi_before)
                    self._write_u8(again, again_before)
                    rollback_ok = (
                        self._u8(config + 0x90) == dma_before
                        and self._u8(config + 0x93) == wmi_before
                        and self._u8(again) == again_before
                    )
                except Exception:
                    rollback_ok = False
                state["failure"] = {
                    "kind": "data_write", "rollback_ok": rollback_ok,
                    "message": str(error),
                }
                if rollback_ok:
                    ctx.elr = address
                    restore_site()
                raise RuntimeError(
                    "UASPStor Full64 write failed"
                    + ("; original stores will replay" if rollback_ok else "; DO NOT CONTINUE")
                ) from error
            event = {
                "cpu": int(ctx.cpu_id), "config": config, "again": again,
                "dma64_before": dma_before, "dma64_after": 0x03,
            }
            state["hits"].append(event)
            print("WIN UASP FULL64 DMA " + json.dumps(event, sort_keys=True))
            return True

        self.hv.add_hvcall(UASP_HVCALL_ID, hook)
        try:
            physical = self._write_executable(
                address, UASP_ORIGINAL, UASP_REPLACEMENT,
                "UASPStor Full64 guarded hook",
            )
            state["physical"] = physical
            state["armed"] = True
        except Exception:
            handlers.pop(UASP_HVCALL_ID, None)
            raise
        self.state.uasp = state
        print(
            f"WIN UASP FULL64 DMA armed at {address:#x} "
            f"HCCPARAMS1={hccparams1:#010x}"
        )


def install(hv) -> WindowsStorageState:
    handoff = WindowsStorageHandoff(hv)
    state = handoff.install()
    hv.shell_locals["auroradbg_storage"] = handoff
    return state
