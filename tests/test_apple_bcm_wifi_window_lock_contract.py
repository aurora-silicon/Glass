# SPDX-License-Identifier: MIT
"""AppleBcmWifi: the BAR0 window move and the access through it are one locked step, and
a mailbox word with unknown bits is not acted on.

Failure modes: drivers/AppleBcmWifi/FAILURE-MODES-WINDOW-LOCK.md (W1-W10).
"""

import re
import unittest
from pathlib import Path

DRV = Path(__file__).resolve().parent.parent / "drivers" / "AppleBcmWifi"
RELEASE = "AppleBcmWifiWindowRelease(Context);"


def strip_c(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def functions(code):
    """name -> body, for every function whose braces start and end in column 0."""
    out = {}
    for m in re.finditer(r"^(\w+)\([^;{}]*\)\n\{\n(.*?)^\}\n", code, flags=re.S | re.M):
        out[m.group(1)] = m.group(2)
    return out


class WindowLock(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.code = strip_c((DRV / "AppleBcmWifiHardware.c").read_text())
        cls.fn = functions(cls.code)
        cls.main = strip_c((DRV / "AppleBcmWifi.c").read_text())

    ACQUIRERS = ("AppleBcmWifiWindowedPrepare(", "TcmBackplaneChunk(",
                 "AppleBcmWifiSelectBackplaneWindow(")
    # These return with the window still held, for their caller to release.
    PASS_THROUGH = {"TcmBackplaneChunk", "AppleBcmWifiSelectBackplaneWindow"}

    def users(self):
        return {n: b for n, b in self.fn.items() if any(a in b for a in self.ACQUIRERS)}

    def test_w1_every_user_is_known_and_releases(self):
        users = self.users()
        self.assertEqual(set(users), {
            "TcmBackplaneChunk", "AppleBcmWifiSelectBackplaneWindow", "TcmBackplaneCopyIn",
            "TcmBackplaneCopyOut", "TcmBackplaneProbeOneEnd", "AppleBcmWifiBackplaneRead32",
            "AppleBcmWifiBackplaneWrite32", "AppleBcmWifiReadBackplaneWords",
            "AppleBcmWifiReadBackplaneOtpWords16", "AppleBcmWifiHwSizeNativeTcmAperture",
            "Pcie2WindowedConfigWrite32"})
        for name, body in users.items():
            if name in self.PASS_THROUGH:
                self.assertNotIn(RELEASE, body, name)
            else:
                self.assertIn(RELEASE, body, name)

    def test_w1_the_window_register_is_written_in_one_place(self):
        writers = [n for n, b in self.fn.items()
                   if re.search(r"ConfigWrite32\(\s*Context,\s*APPLE_BCM_WIFI_PHYS_BAR0_BACKPLANE_WINDOW", b)
                   or re.search(r"ConfigWrite32\(\s*Context,\s*APPLE_BCM_WIFI_PCI_CFG_BAR0_WINDOW1", b)]
        self.assertEqual(writers, ["AppleBcmWifiWindowedPrepare"])

    def test_w2_prepare_releases_on_its_own_failures(self):
        body = self.fn["AppleBcmWifiWindowedPrepare"]
        take = body.index("AppleBcmWifiWindowAcquire(Context)")
        self.assertLess(take, body.index("AppleBcmWifiConfigWrite32("))
        after = body[body.index("for (attempt", take):]
        for m in re.finditer(r"return ([^;]+);", after):
            before = after[:m.start()]
            if m.group(1) == "STATUS_SUCCESS":
                tail = before[before.rindex("if (readback == pageBase)"):]
                self.assertNotIn(RELEASE, tail)
            else:
                stmt = before[max(before.rfind("{"), before.rfind("}")) + 1:]
                self.assertIn(RELEASE, stmt, "return " + m.group(1))

    def test_w2_every_return_after_the_take_is_released(self):
        for name, body in self.users().items():
            if name in self.PASS_THROUGH:
                continue
            rest = body[min(body.index(a) for a in self.ACQUIRERS if a in body):]
            # the first exit is the failure of the take itself: nothing is held there
            rest = rest[re.search(r"\b(?:return\b[^;]*|break);", rest).end():]
            held, branch = True, False
            for m in re.finditer(re.escape(RELEASE) + r"|\breturn\b|Context->Bar0\b", rest):
                word = m.group(0)
                if word == RELEASE:
                    self.assertTrue(held, name + ": released twice")
                    branch = re.match(r"\s*return\b", rest[m.end():]) is not None
                    held = branch
                elif word == "return":
                    self.assertTrue(branch or not held, name + ": return while held")
                    branch = False
                else:
                    self.assertTrue(held, name + ": access after the release")

    def test_w3_mutex_not_spinlock_and_refused_when_a_wait_is_illegal(self):
        take = self.fn["AppleBcmWifiWindowAcquire"]
        self.assertIn("KeWaitForSingleObject(&Context->WindowMutex", take)
        self.assertLess(take.index("KeGetCurrentIrql() > APC_LEVEL"),
                        take.index("KeWaitForSingleObject"))
        self.assertNotIn("SpinLock", take)
        self.assertIn("KeReleaseMutex(&Context->WindowMutex, FALSE)",
                      self.fn["AppleBcmWifiWindowRelease"])

    def test_w4_no_submit_while_the_window_is_held(self):
        for name, body in self.users().items():
            self.assertNotIn("RingSubmit", body, name)

    def test_w6_mutex_is_in_the_context_and_initialised_once_before_interrupts(self):
        self.assertRegex(strip_c((DRV / "AppleBcmWifi.h").read_text()), r"KMUTEX WindowMutex;")
        inits = [t.count("KeInitializeMutex(&") for t in (self.main,)]
        self.assertEqual(self.main.count("KeInitializeMutex(&context->WindowMutex, 0)"), 1, inits)
        self.assertNotIn("KeInitializeMutex(&Context->WindowMutex", self.code)
        self.assertLess(self.main.index("KeInitializeMutex(&context->WindowMutex, 0)"),
                        self.main.index("WdfInterruptCreate("))

    def test_w8_unknown_words_are_cleared_counted_and_ignored(self):
        body = self.fn["AppleBcmWifiHandleMailboxData"]
        clear = body.index("TcmWrite32(Context, hw->Shared.DeviceToHostMailboxAddress, 0)")
        check = body.index("!AppleBcmWifiMailboxWordIsValid(")
        act = body.index("AppleBcmWifiProcessMailboxData(Context, data)")
        self.assertTrue(clear < check < act)
        self.assertIn("MailboxWordsRejected", body[check:act])
        self.assertIn("return;", body[check:act])

    def test_w9_an_overlap_and_a_rejected_word_are_logged(self):
        self.assertRegex(self.fn["AppleBcmWifiWindowAcquire"], r"WindowLockWaits\) == 1\)\s*HW_LOG")
        body = self.fn["AppleBcmWifiHandleMailboxData"]
        self.assertIn("HW_LOG", body[body.index("!AppleBcmWifiMailboxWordIsValid("):])


if __name__ == "__main__":
    unittest.main()
