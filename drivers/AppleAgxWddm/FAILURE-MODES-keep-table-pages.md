# Keep the table page of a VA range: failure modes

Written before the code.

Problem: VidMm gives a VA range a new page table when it needs one again after
freeing the old one, so the level 1 entry of the range then names another
hardware twin. On the M1 Max with 27.2 firmware every wrong picture that was
traced lay in a range whose table page had changed, and compression jobs faulted
on mapped pages. Flushing more did not help. Why the GPU still uses the old upper
entry is not known.

Change: per process, the hardware page of a table stays the same for a range:
32 MiB for a leaf table, 64 GiB for a level 1 table. When a level 1 or 2 entry
is written, the table it names is moved into the page kept for the range, and
the entry names that page. Linux keeps the tables of a range until the address
space goes (`pgtable.rs`), so there the entry does not change either.

| # | Failure | Answer |
|---|---|---|
| K1 | A page is exchanged while the GPU can reach it. | Only when no valid entry of any live twin names either page (including the entry being written, if currently valid, so live GPU walks are never modified in place and TLB invalidation is never bypassed). Otherwise nothing moves, the entry is written as before, and it is counted (`AgxwKeptTableSkips`). |
| K2 | The table being written is itself the one that is moved: the update goes on writing through its old address. The page kept for a range can hold it, because a twin keeps its page when it is reused at another level. | The table being written is never moved. Counted as a skip. |
| K3 | A root is moved and the context still names its old page. | A twin that is a root, by its own record or a live process's, is never moved. |
| K4 | Twin, record and page disagree afterwards. | Contents, both addresses, the record's owner and its state change together, under DeviceLock and after the transaction's commit, when no prepared twin is left. |
| K5 | VidMm's copy, the written entry, or a later entry of the same update keeps the old page. | The staged entries are corrected before the first of them is written anywhere. |
| K6 | The GPU reads the moved table before it is in memory. | Both pages are cleaned where table writes are cleaned, with a barrier, before the entry is written. The flush that ends the update is unchanged. |
| K7 | A leaf table's page is taken for the level 1 table of a range with the same start. | The level is part of the key, and a table is moved only if its recorded level is the one below the entry. |
| K8 | Kept pages use up the reserve and an update fails that used to pass. | A new table takes a page kept for nobody first, then one that is kept. So the reserve runs out exactly when it did before. |
| K9 | A long session gives kept pages away and the fault returns unnoticed. | Not prevented. Counted (`AgxwKeptTableLosses`), written to the driver key and logged at 1, 2, 4, ... |
| K10 | Pages stay kept for an ended process, or a new process with the same handle inherits them. | They are released with the process's twins. |
| K11 | The searches hold DeviceLock too long. | They run only when a valid level 1 or 2 entry is written. Leaf tables are read only when their frame summary may contain the page. |
| K12 | A table VidMm saved earlier names the old page when it is restored. | Such a page is accepted only as this process's own table of the right level, as before. The case needs one table under two parents, one of them saved and its twin reused, before the move. Not seen, not excluded. |
| K13 | The change itself causes a fault. | `AgxwKeepTablePages` = 0 in the driver key, read at device start, turns it off. No value means on. |
