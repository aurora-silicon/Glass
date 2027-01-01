# AppleBcmWifi: one lock for the BAR0 window, and a check on the mailbox word

On the backplane TCM backend every chip-memory access moves one 4 KiB BAR0 window (config 0x80) and
then reads or writes through it. The poll work item, the poll timer and an IOCTL can run at the same
time, and nothing held the two steps together.

| # | Failure | Guard |
|---|---|---|
| W1 | Another thread moves the window between the move and the access: a read returns other memory, a write lands in other memory | `AppleBcmWifiWindowedPrepare` takes `WindowMutex` before the move and returns success with it held; each caller releases it after its last access |
| W2 | A path returns while it holds the lock | prepare releases on its own failures; every return after a successful prepare follows a release (contract test) |
| W3 | Access above PASSIVE_LEVEL | a KMUTEX leaves the thread at PASSIVE_LEVEL; above APC_LEVEL the lock is refused, never waited for |
| W4 | Deadlock with `SubmitMutex` | the order is always SubmitMutex, then WindowMutex; no ring submit while the window is held |
| W5 | The same thread takes the lock twice | a KMUTEX is recursive |
| W6 | The hardware block is zeroed at every identify, with the lock in it | the mutex is in the device context, initialised once at device add |
| W7 | Long waits during the firmware copy | the lock covers one window, never a whole copy |
| W8 | A word that is not a mailbox word is still read | only words made of the four bits brcmfmac names (0x10000007), or all ones, are acted on; others are cleared, counted, logged and ignored |
| W9 | Nobody can tell whether it mattered | the first overlap and every rejected word are logged |
| W10 | The interrupt handler reads registers without the lock | unchanged: it uses the fixed aperture at BAR0+0x2000 |

Not covered: recovery after a real firmware halt.
