#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Discovery shim so the kernel-safety guard's selftest runs with the suite.

The guard itself lives in `tests/check-kernel-safety.py` -- a hyphenated name,
because it is primarily a command you run, and that name cannot be imported as
a module. This file loads it by path and re-exports its TestCase so `unittest`
discovery picks it up.

The point of the shim is not tidiness. A guard nobody has seen fail is not a
guard, so its selftest -- which asserts it rejects every banned pattern AND
stays silent on compliant source -- has to be part of the suite rather than
something a person remembers to run.
"""

from __future__ import annotations

import importlib.util
import tempfile
import unittest
from pathlib import Path

_GUARD = Path(__file__).resolve().parent / "check-kernel-safety.py"
_spec = importlib.util.spec_from_file_location("aurora_kernel_safety", _GUARD)
assert _spec is not None and _spec.loader is not None
_module = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_module)

# Re-exported for unittest discovery.
KernelSafety = _module.KernelSafety


class FullTreeMmMapIoSpaceTests(unittest.TestCase):
    def test_strip_preserves_line_numbers_across_multiline_comments(self) -> None:
        src = (
            "int a;\n"
            "/* comment line 1\n"
            " * MmMapIoSpace(ignored)\n"
            " * comment line 3 */\n"
            "void *p = MmMapIoSpace(pa, sz, MmNonCached);\n"
        )
        stripped = _module.strip_comments_and_strings(src)
        matches = list(_module.MM_MAP_IO_SPACE_CALL.finditer(stripped))
        self.assertEqual(len(matches), 1)
        lineno = stripped.count("\n", 0, matches[0].start()) + 1
        self.assertEqual(lineno, 5)

    def test_full_tree_scan_covers_c_and_cpp_under_drivers_and_common_only(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Clean driver using MmMapIoSpaceEx + prose mention of MmMapIoSpace
            clean_c = root / "drivers" / "GoodDrv" / "Good.c"
            clean_c.parent.mkdir(parents=True)
            clean_c.write_text(
                '/* MmMapIoSpace(pa, len, MmNonCached) in comment */\n'
                'const char *msg = "MmMapIoSpace(in string)";\n'
                'void *ok(void) { return MmMapIoSpaceEx(pa, len, PAGE_READWRITE | PAGE_NOCACHE); }\n',
                encoding="utf-8",
            )
            # Bad C driver with 2 call sites
            bad_c = root / "drivers" / "BadDrv" / "Bad.c"
            bad_c.parent.mkdir(parents=True)
            bad_c.write_text(
                "void f(void) {\n"
                "    PVOID a = MmMapIoSpace(p1, 0x1000, MmCached);\n"
                "    /* multi\n"
                "       line */\n"
                "    PVOID b = MmMapIoSpace(p2, 0x1000, MmNonCached);\n"
                "}\n",
                encoding="utf-8",
            )
            # Bad C++ driver source
            bad_cpp = root / "drivers" / "BadCpp" / "Bad.cpp"
            bad_cpp.parent.mkdir(parents=True)
            bad_cpp.write_text(
                "void *g() { return MmMapIoSpace(p, sz, MmNonCached); }\n",
                encoding="utf-8",
            )
            # Bad common header
            bad_h = root / "common" / "sub" / "BadCommon.h"
            bad_h.parent.mkdir(parents=True)
            bad_h.write_text(
                "static inline void *h(void) {\n"
                "    return MmMapIoSpace(p, sz, MmNonCached);\n"
                "}\n",
                encoding="utf-8",
            )
            # Host test under tests/ MUST be excluded
            test_c = root / "drivers" / "BadDrv" / "tests" / "FakeTest.c"
            test_c.parent.mkdir(parents=True)
            test_c.write_text(
                "void *MmMapIoSpace(int a, int b, int c) { return 0; }\n",
                encoding="utf-8",
            )

            findings = _module.scan_full_tree_mmmapiospace(root)
            self.assertEqual(len(findings), 4, "\n".join(findings))
            self.assertTrue(any(f.startswith("common/sub/BadCommon.h:2:") for f in findings), findings)
            self.assertTrue(any(f.startswith("drivers/BadCpp/Bad.cpp:1:") for f in findings), findings)
            self.assertTrue(any(f.startswith("drivers/BadDrv/Bad.c:2:") for f in findings), findings)
            self.assertTrue(any(f.startswith("drivers/BadDrv/Bad.c:5:") for f in findings), findings)

            # Exclusion of GUARDED_DRIVERS prevents duplicate reports in scan_all()
            filtered = _module.scan_full_tree_mmmapiospace(
                root, exclude_dirs=("drivers/BadDrv",)
            )
            self.assertEqual(len(filtered), 2, "\n".join(filtered))
            self.assertFalse(any("drivers/BadDrv/" in f for f in filtered))


if __name__ == "__main__":
    unittest.main()
