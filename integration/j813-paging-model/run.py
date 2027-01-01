#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The kernel memory model's tests (design decision 5): the REAL paging code of km/AppleAgxWddmPaging.c, copied
unchanged from a tree, driven through sequences Windows' video memory manager can legally issue, against a
stand-in for VidMm and for the rest of the kernel (shim.h, model.c); SetRootPageTable and the process mark come
from km/AppleAgxWddmProcess.c the same way. Rules and failure modes:
FAILURE-MODES.md; the model itself: drivers/AppleAgxWddm/MEMORY-MODEL.md.

  python3 -I integration/j813-paging-model/run.py --out NEW_FOLDER [--tree TREE]

Writes into NEW_FOLDER: gen-types.h and gen-paging.c (what was compiled), build.log, run.log (one line per check,
"PASS|FAIL <rule> <case>: <what>"), and result.json (the tree's commit, the sha256 of every input, per-case
verdicts, per-rule verdicts). Exit 0 when the program ran to its end, whatever the verdicts: a FAIL is a finding.
Nothing is fetched; nothing outside NEW_FOLDER is written.
"""
import argparse
import hashlib
import importlib.util
import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

# The real code this harness takes, in file order (each copied whole by name).
FUNCTIONS = [
    'AgxwPageTableShadowDiscardBacking',
    'AgxwApertureRangeValid', 'AgxwApertureRangesOverlap', 'AgxwApertureMdlValid',
    'AgxwApertureSnapshotMatchesLocked', 'AgxwApertureSnapshotMapLocked', 'AgxwApertureSnapshotUnmapLocked',
    'AgxwFindPageTableShadowByCanonicalPhysicalLocked', 'AgxwReleasePageTableShadowLocked',
    'AgxwPageTableTransactionAppendReclaimLocked', 'AgxwPageTableTransactionPreflightOwnerLocked',
    'AgxwFindPageTableApertureBackingLocked', 'AgxwBindProvisionalPageTableShadowsLocked',
    'AgxwPageTableTransactionBeginLocked', 'AgxwPageTableTransactionScrubLocked',
    'AgxwPageTableTransactionAbortLocked', 'AgxwPageTableTransactionCommitLocked',
    'AgxwPageTableShadowUnmapPreflightLocked', 'AgxwDetachPageTableShadowsForUnmapLocked',
    'AgxwResolveGpuPhysicalAddressLocked', 'AgxwPagingLock', 'AgxwPagingUnlock', 'AgxwPagingAdapterReady',
    'AgxwPagingOwnersValidLocked', 'AgxwApertureLedgerRead', 'AgxwApertureLedgerCopy', 'AgxwApertureLedgerKeep',
    'AgxwApertureLedgerRelease', 'AgxwApertureLedger', 'AgxwApertureRefuse', 'AgxwMapArgumentsValidLocked', 'AgxwMapApertureSegment',
    'AgxwUnmapApertureSegment', 'AgxwPagingFailClosed', 'AgxwBuildPagingBuffer',
    # Rule B (ruling 7): twin creation, the historical root, table entries, the FLUSH_TLB root.
    'AgxwPageTableTwinReserveLocked', 'AgxwPageTableTransactionFaultInjected',
    'AgxwPageTableTransactionFindPrepared', 'AgxwPageTableShadowLiveValid',
    'AgxwPageTableTransactionPrepareNewLocked', 'AgxwPageTableTransactionPrepareShadowLocked',
    'AgxwResolveHistoricalPageTableRootLocked', 'AgxwPagingRootAddressValid', 'AgxwDxgkPteConvert',
    'AgxwNormalizeDxgkPteLocked', 'AgxwPrepareTableEntries', 'AgxwFlushTlb',
    'AgxwReleasePageTableShadowsForProcessLocked', 'AgxwPageTableTransactionPrepareCpuShadowLocked',
    # Ruling 8: the real UPDATE_PAGE_TABLE path, the drop path and the commit.
    'AgxwAllocationlessDmaRunMappedLocked', 'AgxwCaptureEffectiveUpdateProtection', 'AgxwCaptureUpdate',
    'AgxwGetLocalLeafDisposition', 'AgxwInspectProcessUscWindowsLocked', 'AgxwNoteEncodedGroupsLocked',
    'AgxwNoteSinglePageApplyLocked', 'AgxwPageTableRootCommitLocked', 'AgxwPageTableRootPreflightLocked',
    'AgxwPagingDmaTwinUpdateValidLocked', 'AgxwPrepareLeafEntries', 'AgxwPrepareLeafEntries64K',
    'AgxwPrepareSinglePageLeafEntries', 'AgxwUpdateDroppableLocked', 'AgxwUpdateFlagsValue', 'AgxwUpdatePageTable',
    'AgxwUpdatePageTableInvalidateLocked', 'AgxwUpdatePageTableDropLocked', 'AgxwNotEstablishedClass', 'AgxwUpdatePageTableNotEstablishedLocked', 'AgxwUpdateRefuse', 'AgxwValidateAllocationRange',
]
# Copied when the tree has them (rule B's functions are absent before it): the cases that need them
# then report FAIL, so the same cases run against an older tree (--tree).
OPTIONAL_FUNCTIONS = ['AgxwShadowIsRootOfLocked', 'AgxwBindEmptyRootTwinLocked', 'AgxwPageTableTwinEmptyLocked',
                      'AgxwRecordedRootTwinLocked', 'AgxwRootWithoutTwinLocked',
                      'AgxwNoteTableEntriesInvalidatedLocked',
                      # Rule A (ruling 1): the revoke and its frame summary.
                      'AgxwUatEntryFrame', 'AgxwFrameBloomBit', 'AgxwTwinFrameBloom', 'AgxwFramesSortUnique',
                      'AgxwFramesContain', 'AgxwRevokeApertureRangeLocked',
                      # Ruling 2: the busy owner.
                      'AgxwApertureOperationLocked', 'AgxwApertureOwnerBusyLocked', 'AgxwApertureOwnerReadyLocked',
                      'AgxwApertureCpuUsersRemainLocked',
                      # Ruling 3: the display's hold; the waits of both.
                      'AgxwApertureDisplayHeldLocked', 'AgxwApertureMapUnmapDeadLocked', 'AgxwApertureRequestLocked', 'AgxwApertureRequestOneLocked',
                      # Item 4: the dense ledger.
                      'AgxwApertureLedgerCompactLocked',
                      # The reserve's diagnostics.
                      'AgxwPageTableTwinOwnerNoteLocked', 'AgxwPageTableTwinExhaustedLocked',
                      # A13: one construction path for a twin built from VidMm's page.
                      'AgxwTwinBuildFrameIndex', 'AgxwTwinEntriesResolveLocked', 'AgxwPageTableTwinBuildLocked',
                      'AgxwPageTableRebuildNoteLocked',
                      'AgxwApertureFramesMarkLocked',
                      # Boot 2, item 1: the rebuilt leaf's owner and address (a16, C2).
                      'AgxwApertureFramesMarkOwnerLocked', 'AgxwLeafUpdateBaseVa', 'AgxwLeafTwinBaseNoteLocked',
                      'AgxwLeafTwinAuthorityLocked',
                      # Boot 2, M3: the end of a change.
                      'AgxwPagingWalkedChangeLocked', 'AgxwPagingChangeEndLocked',
                      # Boot 2, M4: a reclaimed twin is unnamed before it is freed.
                      'AgxwReclaimedTwinUnnameLocked',
                      # Boot 2, C2 round 3: the one admission, rule B's routine, rule D's test.
                      'AgxwTwinLevelLocked', 'AgxwTwinIsRootLocked', 'AgxwTableChildAdmitLocked',
                      'AgxwTableRefusalNoteLocked', 'AgxwTableDoorNoteLocked', 'AgxwTwinFramesUnnameLocked',
                      'AgxwTwinUnnameLocked', 'AgxwTwinAtHardwareLocked', 'AgxwApertureTableOtherOwnerLocked',
                      'AgxwPageIsTwinCanonicalLocked',
                      # Boot 2, item 20: the latched record's process.
                      'AgxwPagingLatchProcessLocked',
                      # Boot 2, M3 case B: the walked waits.
                      'AgxwPagingWalkedBusyLocked', 'AgxwRangeWalkedInflightLocked', 'AgxwPagingWalkedWaitNoteLocked',
                      'AgxwPagingWalkedIdleWaitLocked',
                      # Part 3, step 3: the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL.
                      'AgxwTwinRead64', 'AgxwVirtualPageFrameLocked', 'AgxwVirtualApertureLeftLocked',
                      'AgxwVirtualApertureOpLocked',
                      # Part 4: the revoke primitive's frames, and the GPU off past a class A bound.
                      'AgxwRevokeFramesLocked', 'AgxwPagingGpuDeadLocked', 'AgxwPagingGpuOffLocked',
                      'AgxwUpdatePageTablePastBoundLocked',
                      # Part 4, step 2: COPY_PAGE_TABLE_ENTRIES.
                      'AgxwCopyRangeTwinLocked', 'AgxwLeafTwinBaseVaLocked', 'AgxwCopyRangeSkippedLocked',
                      'AgxwCopyPageTableEntriesLocked',
                      # Part 5: the inverse of the paging process's one-entry table mapping.
                      'AgxwEntryNamesLiveTwinLocked',
                      # Part 6: the COPY marks.
                      'AgxwCopyMarksResetLocked', 'AgxwCopyMarkSetLocked', 'AgxwCopyMarkClearLocked',
                      'AgxwCopyMarksApplyToRebuildLocked',
                      # Part 8: C1 (a twin that changes hands is zeroed; the system lookup).
                      'AgxwTwinZeroForNewUseLocked', 'AgxwFindSystemTwinByCanonicalLocked',
                      # Part 8: (a) and (b), the VIRTUAL ops' one exit.
                      'AgxwMappingIsAllocationLocked', 'AgxwMappingLiveOwnerLocked', 'AgxwApertureFramesMarkOwnedLocked', 'AgxwApertureFramesMarkMappersLocked', 'AgxwAllocationContentOwnerLocked',
                      'AgxwVirtualOpPageLocked', 'AgxwVirtualOpPieceLocked', 'AgxwVirtualOpPagePiecesLocked', 'AgxwVirtualOpPageMappersLocked',
                      # Part 8: the SetRoot helper.
                      'AgxwRootTwinInvalidateFromLocked',
                      # Part 8, point 2(b): DestroyAllocation's purge.
                      'AgxwApertureUnmapDestroyedAllocationLocked', 'AgxwApertureNoteDestroyedAllocationLocked',
                      # Item 50 / C2 round 4 (N-1, N-3): reachability and active table twin checks.
                      'AgxwShadowReachableFromRootLocked', 'AgxwPageIsActiveTableTwinCanonicalLocked',
                      # Split-TU / direct-WB / paging helpers (present after paging split and direct-WB tracking).
                      'AgxwLeafUpdateProfileDriverSpan', 'AgxwPagingOwnerWait100nsLocked',
                      'AgxwDirectWbMarksResetLocked', 'AgxwDirectWbMarkSetLocked', 'AgxwDirectWbMarkClearLocked',
                      'AgxwApertureRecordOwnerLocked', 'AgxwMapReplayDiffersLocked',
                      'AgxwRevokeFramesDeferredLocked', 'AgxwCopyPageTableSingleOwnerLocked',
                      'AgxwFlushPublishedUserUatProcessLocked', 'AgxwUpdatePageTableCanSkipWalkedWaitLocked',
                      # Keep-table-page per VA range (FAILURE-MODES-keep-table-pages.md).
                      'AgxwKeepTablePagesOn', 'AgxwKeptTableLossNoteLocked',
                      'AgxwTableFramesNamedLocked', 'AgxwTableMayMoveLocked',
                      'AgxwTablePagesSwapLocked', 'AgxwKeepTablePageLocked',
                      'AgxwTableEntryKeepsLocked', 'AgxwUpdatePageTableTakesNothingLocked']
# The real code taken from km/AppleAgxWddmProcess.c: SetRootPageTable and the process mark.
PROCESS_FUNCTIONS = [
    'AgxwProcessLock', 'AgxwProcessUnlock', 'AgxwProcessFindLocked', 'AgxwProcessAdapterReady',
    'AgxwProcessHandleValid', 'AgxwProcessNoteDroppedUpdateLocked', 'AgxwProcessDroppedUpdatesLocked',
    'AgxwRootAddressValid', 'AgxwPoisonPaging', 'AgxwSetRootTrace64', 'AgxwSetRootTraceEntry',
    'AgxwSetRootTraceTerminal', 'AgxwSetRootFail', 'AgxwSetRootPageTable',
    'AgxwG17RenderGuardedProcessLocked', 'AgxwProcessPagingRootLocked',
]
# Part 3, step 4: the kernel CPU users of an allocation's pages, from km/AppleAgxWddmMemory.c (the second
# program, cpu-users).
MEMORY_FUNCTIONS = [
    'AgxwAllocationValid', 'AgxwG17StandardPrimaryPlanValid', 'AgxwStandardPrimary', 'AgxwStandardShadow',
    'AgxwCddRectInside', 'AgxwCddFormatsByteCompatible', 'AgxwStandardCpuReadyLocked', 'AgxwStandardCddLocked',
    'AgxwPrimaryWriteAllocationValid', 'AgxwPrimaryCpuBeginLocked', 'AgxwPrimaryCpuRowLocked',
    'AgxwPrimaryCpuEndLocked', 'AgxwStandardBackingCpuUserLocked', 'AgxwStandardBackingRevokeCpuUsersLocked',
    'AgxwStandardBackingClearRevokedLocked', 'AgxwLeafTransactionValidateOldBindingLocked',
    'AgxwMemoryFallbackAtLocked', 'AgxwValidateSubmissionShadowReferenceLocked',
    'AgxwFinalizeAllocationShadowReferenceLocked', 'AgxwMemoryFallbackReleaseCommittedLocked',
]
# Absent from older trees: (name, the stub used then).
MEMORY_OPTIONAL_FUNCTIONS = [
    ('AgxwAllocationBackingRevokedLocked',
     'static BOOLEAN AgxwAllocationBackingRevokedLocked(PAGXW_ADAPTER A, HANDLE H) { (void)A; (void)H; return FALSE; }'),
]
# Part 3, step 5: the display's removal pass, from km/AppleAgxWddmDisplay.c (the third program,
# display-removal). Before ruling 3's fix the optional ones are absent; they then do nothing.
DISPLAY_FUNCTIONS = ['AgxwDisplaySnapshotSlot', 'AgxwDisplaySurfaceSetActive', 'AgxwDisplayReleaseSurfacePages',
                     'AgxwDisplayMpoStateForSlot', 'AgxwDisplayReleaseFlipSlot']
DISPLAY_OPTIONAL_FUNCTIONS = [
    ('AgxwDisplayRevokeApertureRangeLocked', 'VOID AgxwDisplayRevokeApertureRangeLocked(PAGXW_ADAPTER A, SIZE_T F, SIZE_T P)'),
    ('AgxwDisplayEndApertureRevokeLocked', 'VOID AgxwDisplayEndApertureRevokeLocked(PAGXW_ADAPTER A)'),
    ('AgxwDisplayRequestApertureRemoval', 'VOID AgxwDisplayRequestApertureRemoval(PAGXW_ADAPTER A)'),
    ('AgxwDisplayApertureRemovalState', 'LONG AgxwDisplayApertureRemovalState(PAGXW_ADAPTER A)'),
    ('AgxwDisplayServiceApertureRemoval', 'static VOID AgxwDisplayServiceApertureRemoval(PAGXW_ADAPTER A)'),
]
# Constants and the two ledger types copied from km/AppleAgxWddm.h.
HEADER_DEFINES = ['AGXW_RULE_C_DETAIL_COPY_INVALIDATED', 'AGXW_RULE_C_DETAIL_COPY_SKIPPED',
                  'AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED', 'AGXW_RULE_C_DETAIL_COPY_REBUILD', 'AGXW_RULE_C_DETAIL_NOT_ESTABLISHED', 'AGXW_RULE_C_DETAIL_UPDATE_NOT_ESTABLISHED', 'AGXW_RULE_C_DETAIL_DESTROYED_MAPPED', 'AGXW_RULE_C_DETAIL_UNMAP_HANDLE_MISMATCH', 'AGXW_RULE_C_DETAIL_MAP_DEAD_ENTRY_UNMAPPED', 'AGXW_PAGING_EVIDENCE_PART8', 'AGXW_PAGING_EVIDENCE_CENSUS', 'AGXW_APERTURE_INVALID_PFN', 'AGXW_APERTURE_MAPPING_CAPACITY', 'AGXW_DEVICE_MAGIC', 'AGXW_PROCESS_MAGIC',
                  'AGXW_PAGE_TABLE_SHADOW_CAPACITY', 'AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY',
                  'AGXW_PAGING_DMA_TOKEN_MAGIC', 'AGXW_PAGING_DMA_TOKEN_VERSION', 'AGXW_PAGING_DMA_TOKEN_SIZE',
                  'AGXW_PAGING_EVIDENCE_DROP_COUNTER', 'AGXW_DIAG_NO_POINTER', 'AGXW_UNUSED', 'AGXW_RESOLVE_LEAF',
                  'AGXW_RESOLVE_TABLE', 'AGXW_RESOLVE_ROOT', 'AGXW_RULE_B_DETAIL_TABLE_ENTRY', 'AGXW_RULE_B_DETAIL_ROOT_NO_TWIN',
                  'AGXW_RULE_B_OPERATION_SET_ROOT', 'AGXW_RULE_B_DETAIL_RECLAIM_NAMED', 'AGXW_RULE_D_DETAIL_TABLE_AS_DATA', 'AGXW_RULE_A_DETAIL_REVOKED', 'AGXW_RULE_A_DETAIL_REBUILD', 'AGXW_RULE_A_DETAIL_WALKED_CHANGE', 'AGXW_RULE_C_DETAIL_VIRTUAL_LEFT', 'AGXW_PAGING_EVIDENCE_SINGLE_PAGE',
                  'AGXW_PAGING_EVIDENCE_SHADOW', 'AGXW_PAGING_EVIDENCE_GROUPS', 'AGXW_PAGING_EVIDENCE_TWINS',
                  # REFUSALS-FATAL bug 4 (absent before its fix): SetRoot's per-process outcomes.
                  'AGXW_SET_ROOT_MARK_ENTRY_COUNT', 'AGXW_SET_ROOT_MARK_NOT_READY',
                  'AGXW_SET_ROOT_MARK_PUBLISH_FAILED', 'AGXW_SET_ROOT_DESIRED_EMPTY_BOUND',
                  'AGXW_SET_ROOT_ENTRY_COUNT_HONOURED',
                  'AGXW_G17_SET_ROOT_NOT_READY', 'AGXW_G17_SET_ROOT_SLOT_TAKEN',
                  # The start's refusal of AgxwReserveVa=0 on the unified adapter (rule V).
                  'AGXW_G17_RESERVE_VA_OFF_REFUSED']
HEADER_TYPES = ['AGXW_APERTURE_MAPPING', 'AGXW_PAGE_TABLE_SHADOW']
# The fifth program, fence (FAILURE-MODES-178-fence.md): a refused submit's fence. The real code of
# km/AppleAgxWddmCompletion.c, km/AppleAgxWddmSubmit.c and km/AppleAgxWddmUnified.c against fence-model.c's dxgkrnl.
FENCE_FUNCTIONS = [('c', n) for n in [
    'AgxwFenceIdIsNewer', 'AgxwCompletionBuildPageFault', 'AgxwCompletionNoteTerminalLatency',
    'AgxwCompletionSynchronizedNotify', 'AgxwCompletionSynchronize', 'AgxwSynchronizeDxgkInterrupt',
    'AgxwCompletionNotifySchedulerEx', 'AgxwCompletionArmDeferredInternal', 'AgxwCompletionArmDeferred',
    'AgxwLegacyNotificationTry', 'AgxwCompletionPollWorkOutstanding', 'AgxwSubmitCommand',
    'AgxwQueryCurrentFence']] + [('s', n) for n in [
    'AgxwSubmitDmaStatus', 'AgxwSubmitG17Locked', 'AgxwSubmitArgumentsValidate',
    'AgxwSubmitCommandVirtualAdmitted', 'AgxwSubmitCommandVirtual']] + [('j', 'AgxwUnifiedNoProducerRefuse')]
# Absent before the rule (its cases then FAIL): (file, name, the stub used then, or None). The adapter
# gate's stub is Inner's inline gate as it stood at a254ea6f, so the same exits refuse there.
FENCE_OPTIONAL_FUNCTIONS = [
    ('c', 'AgxwRefusedFenceSlotDecode', None), ('c', 'AgxwCompletionRefusedFenceReach', None),
    ('c', 'AgxwCompletionApplyRefusedFencesSynchronized', None), ('c', 'AgxwCompletionRefusedFencesDue', None),
    ('c', 'AgxwRefusedFenceJournalDue', None), ('c', 'AgxwCompletionJournalRefusedCompleted', None),
    ('c', 'AgxwCompletionRefusedFencePending', None), ('c', 'AgxwCompletionJournalRefusedSilenced', None),
    ('c', 'AgxwCompletionNoteSubmitFence', None), ('c', 'AgxwCompletionRefuseFence', None),
    ('c', 'AgxwCompletionSynchronizedRefused', None),
    ('c', 'AgxwCompletionDrainRefusedFences',
     'BOOLEAN AgxwCompletionDrainRefusedFences(PAGXW_ADAPTER A) { (void)A; return FALSE; }'),
    ('c', 'AgxwCompletionArmDeferredWithDelay', None),
    ('s', 'AgxwSubmitVirtualAnswer', None), ('c', 'AgxwCompletionSubmitOutOfOrder', None),
    ('s', 'AgxwSubmitAdapterAdmitsLocked',
     'static NTSTATUS AgxwSubmitAdapterAdmitsLocked(PAGXW_ADAPTER adapter) {'
     ' if (InterlockedCompareExchange(&adapter->PagingPoisoned, 0, 0) != 0) return STATUS_DEVICE_HARDWARE_ERROR;'
     ' if (InterlockedCompareExchange(&adapter->CompletionPoisoned, 0, 0) != 0 ||'
     ' InterlockedCompareExchange(&adapter->MailboxPoisoned, 0, 0) != 0) return STATUS_DEVICE_HARDWARE_ERROR;'
     ' if (adapter->Stopping || !adapter->Started || !adapter->HardwarePrepared || !adapter->FirmwareBooted ||'
     ' (!adapter->ResourceContractValid && !AgxwUsesAgx3Backend(adapter)) || !adapter->ContextBackendInstalled)'
     ' return STATUS_DEVICE_NOT_READY; return STATUS_SUCCESS; }')]
# The files' own types and constants.
FENCE_TYPES = [('c', 'AGXW_SCHEDULER_NOTIFY_CONTEXT'), ('c', 'AGXW_REFUSED_FENCE_DRAIN_CONTEXT'),
               ('s', 'AGXW_SUBMIT_READ_CONTEXT')]
FENCE_COMPLETION_DEFINES = ['AGXW_100NS_PER_MS', 'AGXW_SCHEDULER_COMPLETION_DELAY_100NS']
FENCE_HEADER_DEFINES = ['AGXW_SUBMIT_LATENCY_SLOTS', 'AGXW_REFUSED_FENCE_SLOTS', 'AGXW_SUBMIT_FENCE_VALID',
                        'AGXW_REFUSED_FENCE_JOURNAL_QUEUED', 'AGXW_REFUSED_FENCE_JOURNAL_COMPLETED',
                        'AGXW_REFUSED_FENCE_JOURNAL_REPEATED', 'AGXW_REFUSED_FENCE_JOURNAL_OVERFLOW',
                        'AGXW_REFUSED_FENCE_JOURNAL_FIRST', 'AGXW_REFUSED_FENCE_JOURNAL_SILENCED',
                        'AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER',
                        'AGXW_UNIFIED_FD_SITE_VALIDATE', 'AGXW_UNIFIED_FD_SITE_DISPATCH',
                        'AGXW_G17_SET_ROOT_NOT_READY', 'AGXW_G17_SET_ROOT_SLOT_TAKEN']
# The seventh program (setroot, REFUSALS-FATAL bug 4): the paging program's code with the real G17 backend of
# km/AppleAgxWddmUnifiedRender.c, these functions copied by name when the tree has them (the last is bug 4's fix);
# model.c's stand-ins of them are renamed away for this program only.
G17RENDER_FUNCTIONS = ['AgxwG17rState', 'AgxwG17RenderSetRootLocked', 'AgxwG17RenderBindsDroppedLocked',
                       'AgxwG17RenderNoteSetRootLocked', 'AgxwG17rStartReserveVa']


def sha(b):
    return hashlib.sha256(b).hexdigest()


def function(text, name):
    """The whole definition of `name` at file scope (its comment block not included); the return type may
    stand on a line of its own."""
    m = None
    for m2 in re.finditer(r'(?m)^(?:_Use_decl_annotations_\n)?(?:static\s+)?[A-Za-z_][\w \t\*]*\n?\b' + name +
                          r'\s*\(', text):
        brace, semi = text.find('{', m2.end()), text.find(';', m2.end())
        if brace >= 0 and (semi < 0 or brace < semi):
            m = m2
            break
    if m is None:
        raise SystemExit(f'no definition of {name}')
    i, depth = text.find('{', m.end()), 0
    for j in range(i, len(text)):
        if text[j] == '{':
            depth += 1
        elif text[j] == '}':
            depth -= 1
            if depth == 0:
                return text[m.start():j + 1] + '\n'
    raise SystemExit(f'unbalanced {name}')


def prototype(fn):
    head = fn[:fn.index('{')].replace('_Use_decl_annotations_\n', '').strip()
    return head + ';\n'


def defines(text, names=None):
    out = []
    for m in re.finditer(r'(?m)^#define[ \t]+(\w+)(?:.*\\\n)*.*$', text):
        if names is None or m.group(1) in names:
            block = m.group(0)
            if block.count('/*') > block.count('*/'):    # a comment that runs on past the line
                block = text[m.start():text.index('*/', m.end()) + 2]
            out.append(block)
    return out


def typedef(text, name):
    m = re.search(r'(?ms)^typedef struct _' + name + r' \{.*?^\} ' + name + r', \*P' + name + r';$', text)
    if not m:
        raise SystemExit(f'no typedef {name}')
    return m.group(0)


def read_split(d, *relpaths):
    """Read one or more existing sibling km files in order, returning (joined_text, paths)."""
    paths = [d / rel for rel in relpaths if (d / rel).exists()]
    if not paths:
        raise SystemExit(f'none of {relpaths} exist under {d}')
    return '\n'.join(p.read_text() for p in paths), paths


def boot_core_sources(core):
    """Return existing common/sibling boot core .c files needed to link agxw_agx3_boot.c."""
    names = ('agxw_boot_common.c', 'agxw_rtkit_common.c',
             'agxw_g14_v27_2_boot.c', 'agxw_g15_boot.c',
             'agxw_g16x_boot.c', 'agxw_g18_boot.c')
    return [core / n for n in names if (core / n).exists()]


def fence(tree, d, out, header):
    """The fifth program (FAILURE-MODES-178-fence.md): builds out/gen-fence.c and runs it."""
    comp_text, comp_paths = read_split(d, 'km/AppleAgxWddmCompletion.c')
    sub_text, sub_paths = read_split(d, 'km/AppleAgxWddmSubmitInternal.h', 'km/AppleAgxWddmSubmitSync.c',
                                     'km/AppleAgxWddmSubmit.c')
    uni_text, uni_paths = read_split(d, 'km/AppleAgxWddmUnified.c', 'km/AppleAgxWddmJ813.c')
    texts = {'c': comp_text, 's': sub_text, 'j': uni_text}
    fns = [function(texts[f], n) for f, n in FENCE_FUNCTIONS]
    absent, stubs = [], []
    for f, n, stub in FENCE_OPTIONAL_FUNCTIONS:
        try:
            fns.append(function(texts[f], n))
        except SystemExit:
            absent.append(n)
            stubs += [stub + ' /* absent from this tree */'] if stub else []
    types = ['/* GENERATED by run.py from km/AppleAgxWddm.h; do not edit. */'] + defines(header, set(FENCE_HEADER_DEFINES))
    (out / 'gen-fence-types.h').write_text('\n'.join(types) + '\n')
    sub_g17 = function(texts['s'], 'AgxwSubmitG17Locked')
    sub_adm = function(texts['s'], 'AgxwSubmitCommandVirtualAdmitted')
    gen = ['/* GENERATED by run.py: the real code of km/AppleAgxWddmCompletion.c, km/AppleAgxWddmSubmit.c and '
           'km/AppleAgxWddmUnified.c, copied unchanged. */', '#include "gen-fence-types.h"',
           '#define HARNESS_SUBMIT_WAKE_TA %d' % (1 if 'WakeTaWatch' in sub_g17[:sub_g17.index('{')] else 0),
           '#define HARNESS_NONBLOCKING_SHADOW_GATE %d' % (1 if 'NonBlockingShadowGate' in sub_adm else 0),
           '#include "fence-shim.h"']
    gen += defines(texts['c'], set(FENCE_COMPLETION_DEFINES))
    if 'AgxwSubmitRun(' in sub_adm:
        fns.append(function(sub_text, 'AgxwSubmitRun'))
        gen += defines(sub_text, {'AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS'})
        start = header.index('typedef enum _AGXW_VM_HEAP_RELIEF {')
        gen.append(header[start:header.index(';', start) + 1])
    if 'AgxwSubmitHeldWriteInsert(' in sub_text:    # flips held for queued writes
        fns += [function(sub_text, n) for n in ('AgxwSubmitHeldWriteInsert', 'AgxwSubmitHeldWriteUnlink',
                                                'AgxwSubmitHeldWritePrecedesFlip')]
        gen += defines(sub_text, {'AGXW_HELD_WRITE_TARGETS'}) + [typedef(sub_text, 'AGXW_HELD_WRITE'),
                                                                '#define HARNESS_HELD_WRITE 1']
    gen += [typedef(texts[f], n) for f, n in FENCE_TYPES if 'typedef struct _' + n + ' {' in texts[f]]
    gen += [prototype(f) for f in fns] + stubs + ['#include "fence-model.c"'] + fns + ['#include "fence-cases.c"']
    (out / 'gen-fence.c').write_text('\n'.join(gen) + '\n')
    cores = tree / 'drivers/AppleAgxWddm/legacy-cores'
    if not cores.exists():
        cores = tree / 'drivers/AppleAgxGpu/cores'
    cmd = ['/usr/bin/cc', '-std=c11', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
           '-Wno-unused-parameter', '-Wno-missing-braces', '-fsanitize=address,undefined',
           '-fno-sanitize-recover=undefined', '-I', str(HERE), '-I', str(out), '-I', str(d / 'core'),
           '-I', str(cores / 'agx-cmdstream-core'),
           str(out / 'gen-fence.c'), str(d / 'core/agxw_unified_noprod.c'), '-o', str(out / 'fence')]
    b = subprocess.run(cmd, capture_output=True, text=True)
    (out / 'build-fence.log').write_text(' '.join(cmd) + '\n' + b.stdout + b.stderr)
    if b.returncode != 0:
        print((b.stdout + b.stderr)[-4000:])
        raise SystemExit('fence build failed; see build-fence.log')
    r = subprocess.run([str(out / 'fence')], capture_output=True, text=True, timeout=600)
    (out / 'run-fence.log').write_text(r.stdout + r.stderr)
    return r, absent, [*comp_paths, *sub_paths, *uni_paths]


# The eighth program, lost (FAILURE-MODES-boot2-fence.md item 4): the lost-session exits. The real code of
# km/AppleAgxWddmUnifiedRender.c (every loss site, the loss helpers, the service, NotifyHeads, the reset) and of
# AgxwG17SessionGpuOffLocked (km/AppleAgxWddmUnifiedGpu.c), copied unchanged, over the real core/agxw_agx3_boot.c and
# core/agxw_vm.c; fence-cases-boot2.c is the model (register file, job core, dxgkrnl) and the cases.
LOST_FUNCTIONS = ['AgxwG17rState', 'AgxwG17rSyncOutstanding', 'AgxwG17rDropOutstanding', 'AgxwG17rLose',
                  'AgxwG17rWaitIdleLocked', 'AgxwG17rVmDestroy', 'AgxwG17rOpenJob', 'AgxwG17rPublish',
                  'AgxwG17RenderSubmitLocked', 'AgxwG17RenderPageTableChangedLocked',
                  'AgxwG17RenderNoteDroppedLocked', 'AgxwG17rServiceSlotLocked', 'AgxwG17rStallLocked',
                  'AgxwG17rTakeTimeoutLocked', 'AgxwG17rServiceLocked', 'AgxwG17rNotifyHeads', 'AgxwG17rNotify',
                  'AgxwG17RenderService', 'AgxwG17RenderTimeout',
                  # M3's call (c): the VM slot allocator, the flush writer (the counts).
                  'AgxwG17rVmCreate', 'AgxwG17rWriteSetRootCounts',
                  'AgxwG17RenderFlushJournal',
                  # Item 17: the binds-dropped refusal, whose count the flush writes; items 17 and 18: the
                  # journal's writer itself.
                  'AgxwG17RenderBindsDroppedLocked', 'AgxwG17rRequestFlush', 'AgxwG17rRecord',
                  'AgxwG17RenderJournal',
                  # L8: the job-trace persist a refused open must not take over.
                  'AgxwG17rSchedulePersist']
# Each rule's own (absent before it: the cases FAIL, against fence-cases-boot2.c's stand-in when it needs one).
LOST_OPTIONAL_FUNCTIONS = ['AgxwG17rHaltLocked', 'AgxwG17rNoteWalkedLocked', 'AgxwG17RenderProcessWalkedLocked',
                           'AgxwG17RenderProcessInflightLocked', 'AgxwG17rWriteBoot2Counts', 'AgxwG17rChurnCount',
                           'AgxwG17rFindHandOffLocked',
                           'AgxwG17rRetractActiveLocked', 'AgxwG17rPublishActiveLocked',
                           'AgxwG17rParkSharedJobLocked', 'AgxwG17rHandOffToVmLocked',
                           'AgxwG17rDrainPendingLocked', 'AgxwG17rServiceActiveLocked',
                           'AgxwG17RenderSetRootLocked', 'AgxwG17RenderProcessPublishedLocked',
                           'AgxwG17RenderFlushAsidLocked', 'AgxwG17rSyncFastPollLocked',
                           'AgxwG17rWriteIrqCounts', 'AgxwG17RenderNeedsFastPoll',
                           'AgxwG17rVmSyncHead', 'AgxwG17rVmPushInflight', 'AgxwG17rVmPopInflight',
                           'AgxwG17rClearDriverPdeSnapLocked', 'AgxwG17rClassifyComputePayload',
                           'AgxwG17rIsLongComputePayload', 'AgxwG17rNoteWindowBaseLocked',
                           'AgxwG17rPowerLostLocked', 'AgxwG17rIsV27Recoverable',
                           'AgxwG17rContainableLocked', 'AgxwG17rColdNote',
                           'AgxwG17rMarkIdleBrokenLocked',
                           'AgxwG17RenderFencesOutstanding', 'AgxwG17RenderHasTaWatch',
                           'AgxwG17RenderIsDisplayOff', 'AgxwG17RenderIsPowerSuspended',
                           'AgxwG17RenderNeedsTimerFastPoll',
                           'AgxwG17rAbandonFenceLocked', 'AgxwG17rCanRecover',
                           'AgxwG17rCancelDepartingLocked', 'AgxwG17rComputeTouchesQueries',
                           'AgxwG17rContainLocked', 'AgxwG17rContainWritesLocked',
                           'AgxwG17rFenceRanLocked', 'AgxwG17rFreeVmMapperLocked',
                           'AgxwG17rLastInflightOfFence', 'AgxwG17rNextReportableLocked',
                           'AgxwG17rNoteRanLocked', 'AgxwG17rProfileVaLimit',
                           'AgxwG17rSameRootPipelineAllowedLocked', 'AgxwG17rSocHeld',
                           'AgxwG17rSyncHeadNotifyLocked', 'AgxwG17rV27RecoverDiag',
                           'AgxwG17rVmHasStandardPrimaryInflight', 'AgxwG17rVmHasTimestampInflight',
                           'AgxwG17rDropAfterRecoveryLocked', 'AgxwG17rWritesOfFenceLocked',
                           'AgxwG17rIdlePollLocked',
                           # The draw that waits for the shader helper page.
                           'AgxwG17rHelperPageReadyLocked', 'AgxwG17rHelperHoldEndLocked',
                           'AgxwG17rHelperHoldLocked', 'AgxwG17RenderProcessHeldLocked',
                           'AgxwG17rFirstRenderRefusedLocked',
                           # The memory speed floor's report after the last work.
                           'AgxwG17rReportWorkEndLocked']
LOST_TYPES = ['AGXW_G17R_PENDING_SUBMIT', 'AGXW_G17R_PARSED_CMD', 'AGXW_G17R_INFLIGHT_SLOT',
              'AGXW_G17R_VM', 'AGXW_G17R_TABLE', 'AGXW_LEAF_EDIT', 'AGXW_G17R_STATE',
              'AGXW_G17R_RECOVERY_RECORD', 'AGXW_G17R_HALT_CH1', 'AGXW_G17R_HALT_SNAPSHOT']
LOST_OPTIONAL_TYPES = {'AGXW_G17R_PARSED_CMD', 'AGXW_G17R_INFLIGHT_SLOT',
                       'AGXW_G17R_RECOVERY_RECORD', 'AGXW_G17R_HALT_CH1', 'AGXW_G17R_HALT_SNAPSHOT'}


def lost(tree, d, out):
    """The eighth program (FAILURE-MODES-boot2-fence.md item 4): builds out/gen-lost.c and runs it."""
    g17r, g17 = (d / 'km/AppleAgxWddmUnifiedRender.c').read_text(), (d / 'km/AppleAgxWddmUnifiedGpu.c').read_text()
    fns = [function(g17r, n) for n in LOST_FUNCTIONS]
    absent = []
    for n in LOST_OPTIONAL_FUNCTIONS:
        try:
            fns.append(function(g17r, n))
        except SystemExit:
            absent.append(n)
    fns.append(function(g17, 'AgxwG17SessionGpuOffLocked'))
    types = []
    for n in LOST_TYPES:
        m = re.search(r'(?ms)^typedef struct _' + n + r' \{.*?^\} ' + n + r';$', g17r)
        if not m:
            if n in LOST_OPTIONAL_TYPES:
                continue
            raise SystemExit(f'no typedef {n}')
        types.append(m.group(0))
    m_contain = re.search(r'(?ms)^enum agxw_g17r_contain_site \{.*?^\};$', g17r)
    if m_contain:
        types.append(m_contain.group(0))
    m_hold = re.search(r'(?ms)^typedef enum _AGXW_G17R_HELPER_HOLD \{.*?^\} AGXW_G17R_HELPER_HOLD;$', g17r)
    if m_hold:
        types.append(m_hold.group(0))
    if 'static volatile const AGXW_G17R_HALT_SNAPSHOT *g_AgxwLastHaltSnapPtr;' in g17r:
        types.append('static volatile const AGXW_G17R_HALT_SNAPSHOT *g_AgxwLastHaltSnapPtr;')
    sub_fn = function(g17r, 'AgxwG17RenderSubmitLocked')
    gen = ['/* GENERATED by run.py: the real code of km/AppleAgxWddmUnifiedRender.c and km/AppleAgxWddmUnifiedGpu.c, '
           'copied unchanged. */', '#include "gen-fence-types.h"',
           '#define HARNESS_SUBMIT_WAKE_TA %d' % (1 if 'WakeTaWatch' in sub_fn[:sub_fn.index('{')] else 0),
           '#include "fence-shim.h"',
           '#define BOOT2_LOST_MODEL', '#include "fence-cases-boot2.c"', '#undef BOOT2_LOST_MODEL']
    gen += [f'#define HARNESS_LACKS_{n} 1' for n in absent]
    gen += [b for b in defines(g17r) if re.match(r'#define[ \t]+AGXW_G17R_', b)] + types
    gen += [prototype(f) for f in fns] + ['#define BOOT2_LOST_STUBS', '#include "fence-cases-boot2.c"',
                                          '#undef BOOT2_LOST_STUBS'] + fns
    gen += ['#define BOOT2_LOST_CASES', '#include "fence-cases-boot2.c"']
    (out / 'gen-lost.c').write_text('\n'.join(gen) + '\n')
    core, cores = d / 'core', tree / 'drivers/AppleAgxWddm/legacy-cores'
    if not cores.exists():
        cores = tree / 'drivers/AppleAgxGpu/cores'
    srcs = [out / 'gen-lost.c', *boot_core_sources(core),
            core / 'agxw_agx3_boot.c', core / 'agxw_agx3_graph.c', core / 'agxw_kernel_uat.c',
            core / 'agxw_vm.c', core / 'agxw_context.c', core / 'agxw_profile.c', core / 'agxw_contract.c',
            core / 'agxw_clock.c', core / 'agx_uat.c']
    if (core / 'agxw_agx3_pmc.c').exists():
        srcs.append(core / 'agxw_agx3_pmc.c')
    if (core / 'agx_time.c').exists():
        srcs.append(core / 'agx_time.c')
    cmd = ['/usr/bin/cc', '-std=c11', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
           '-Wno-unused-parameter', '-Wno-missing-braces', '-fsanitize=address,undefined',
           '-fno-sanitize-recover=undefined', '-I', str(HERE), '-I', str(out), '-I', str(core),
           '-I', str(cores / 'agx-cmdstream-core'),
           *[str(p) for p in srcs], '-o', str(out / 'lost')]
    b = subprocess.run(cmd, capture_output=True, text=True)
    (out / 'build-lost.log').write_text(' '.join(cmd) + '\n' + b.stdout + b.stderr)
    if b.returncode != 0:
        print((b.stdout + b.stderr)[-4000:])
        raise SystemExit('lost build failed; see build-lost.log')
    r = subprocess.run([str(out / 'lost')], capture_output=True, text=True, timeout=600)
    (out / 'run-lost.log').write_text(r.stdout + r.stderr)
    return r, absent, [d / 'km/AppleAgxWddmUnifiedGpu.c', HERE / 'fence-cases-boot2.c', *srcs[1:]]


OPTION_A_CAPS_FUNCTIONS = ['AgxwQuerySegment4']
OPTION_A_MEMORY_FUNCTIONS = [
    'AgxwCddUnmapSpan', 'AgxwMapLocalPhysicalSpanLocked', 'AgxwMapLocalSpanLocked',
    'AgxwPagingTransferSideBegin', 'AgxwMemoryPagingTransferLocked',
    'AgxwMemoryPagingVirtualRangeIsUser', 'AgxwMapPagingDirectPhysicalSpanLocked',
    'AgxwPagingSideRefuse', 'AgxwMemoryPagingVirtualResolveSideLocked',
    'AgxwMemoryPagingFrameWindow', 'AgxwMemoryPagingVirtualMapSideLocked',
    'AgxwMemoryPagingVirtualUnmapSideLocked',
    'AgxwMemoryPagingTransferVirtualLocked', 'AgxwMemoryPagingFillVirtualLocked',
]
OPTION_A_OPTIONAL_FUNCTIONS = [
    ('AgxwAllocationOwnsCanonicalBacking', None),
    ('AgxwAllocationShadowNeedsSourceCoherency', None),
    ('AgxwAllocationShadowGpuAuthoritative', None),
    ('AgxwAllocationShadowCanPublishLocked', None),
    ('AgxwMapLocalWindowLocked', None),
    ('AgxwMapFillWindowLocked', None),
    ('AgxwFillPatternBytes', None),
    ('AgxwPagingTransferGpuAuthPagesLocked', None),
    ('AgxwMemoryPagingFillLocked',
     'NTSTATUS AgxwMemoryPagingFillLocked(PAGXW_ADAPTER A, const DXGKARG_BUILDPAGINGBUFFER *Args) '
     '{ (void)A; (void)Args; return STATUS_NOT_SUPPORTED; }'),
    ('AgxwMemoryPagingDiscardContentLocked',
     'NTSTATUS AgxwMemoryPagingDiscardContentLocked(PAGXW_ADAPTER A, const DXGKARG_BUILDPAGINGBUFFER *Args) '
     '{ (void)A; (void)Args; return STATUS_NOT_SUPPORTED; }'),
]


def option_a(tree, d, out):
    """The ninth program (Option A): real AgxwQuerySegment4 + local TRANSFER/FILL/DISCARD/VIRTUAL ops."""
    caps = (d / 'km/AppleAgxWddmCaps.c').read_text()
    memory, mem_paths = read_split(d, 'km/AppleAgxWddmMemoryInternal.h', 'km/AppleAgxWddmMemoryPool.c',
                                   'km/AppleAgxWddmMemoryCdd.c', 'km/AppleAgxWddmMemory.c')
    fns = [function(caps, n) for n in OPTION_A_CAPS_FUNCTIONS]
    fns += [function(memory, n) for n in OPTION_A_MEMORY_FUNCTIONS]
    absent, stubs = [], []
    for n, stub in OPTION_A_OPTIONAL_FUNCTIONS:
        try:
            fns.append(function(memory, n))
        except SystemExit:
            if stub is not None:
                absent.append(n)
                stubs.append(stub + ' /* absent from this tree */')
    extra_types = []
    m_fill = re.search(r'(?ms)^typedef struct _AGXW_FILL_MDL \{.*?^\} AGXW_FILL_MDL;$', memory)
    if m_fill:
        extra_types.append(m_fill.group(0))
    gen = ['/* GENERATED by run.py: the real Option A code of km/AppleAgxWddmCaps.c and km/AppleAgxWddmMemory.c. */',
           '#include "option-a-shim.h"', *extra_types, '#include "option-a-model.c"']
    gen += [prototype(f) for f in fns] + stubs + fns + ['#include "option-a-cases.c"']
    (out / 'gen-option-a.c').write_text('\n'.join(gen) + '\n')
    uat = tree / 'drivers/AppleAgxWddm/core'
    bo = tree / 'drivers/AppleAgxWddm/core'
    disp = tree / 'common/display'
    srcs = [out / 'gen-option-a.c', d / 'core/agxw_backing_pool.c', d / 'core/agxw_profile.c',
            d / 'core/agxw_contract.c', d / 'core/agxw_vm.c', bo / 'agx_bo_backing.c', uat / 'agx_uat.c']
    cmd = ['/usr/bin/cc', '-std=c11', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
           '-Wno-unused-parameter', '-Wno-missing-braces', '-fsanitize=address,undefined',
           '-fno-sanitize-recover=undefined', '-I', str(HERE), '-I', str(out), '-I', str(d / 'core'),
           '-I', str(uat), '-I', str(bo), '-I', str(disp), *[str(p) for p in srcs], '-o', str(out / 'option-a')]
    b = subprocess.run(cmd, capture_output=True, text=True)
    (out / 'build-option-a.log').write_text(' '.join(cmd) + '\n' + b.stdout + b.stderr)
    if b.returncode != 0:
        print((b.stdout + b.stderr)[-4000:])
        raise SystemExit('option-a build failed; see build-option-a.log')
    r = subprocess.run([str(out / 'option-a')], capture_output=True, text=True, timeout=600)
    (out / 'run-option-a.log').write_text(r.stdout + r.stderr)
    return r, absent, [d / 'km/AppleAgxWddmCaps.c', *mem_paths, HERE / 'option-a-shim.h', HERE / 'option-a-model.c',
                       HERE / 'option-a-cases.c']


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--tree', type=Path, default=HERE.parents[1])
    a = ap.parse_args()
    out, tree = a.out.resolve(), a.tree.resolve()
    out.mkdir(parents=True, exist_ok=False)
    d = tree / 'drivers/AppleAgxWddm'
    paging, paging_paths = read_split(d, 'km/AppleAgxWddmPagingInternal.h', 'km/AppleAgxWddmPagingTwins.c',
                                      'km/AppleAgxWddmPaging.c')
    process = (d / 'km/AppleAgxWddmProcess.c').read_text()
    header = (d / 'km/AppleAgxWddm.h').read_text()

    types = ['/* GENERATED by run.py from km/AppleAgxWddm.h; do not edit. */']
    types += defines(header, set(HEADER_DEFINES))
    types += [typedef(header, n) for n in HEADER_TYPES]
    (out / 'gen-types.h').write_text('\n'.join(types) + '\n')

    # Paging.c's own constants, then its private types (the token, twin and transaction records).
    start = paging.index('struct agxw_paging_dma_token {')
    end = paging.index('} AGXW_PAGE_TABLE_TRANSACTION, *PAGXW_PAGE_TABLE_TRANSACTION;')
    end = paging.index('\n', end) + 1
    private = re.sub(r'(?m)^#define[ \t]+\w+(?:.*\\\n)*.*$', '', paging[start:end])
    # The UPDATE path's own types (ruling 8): its detail codes and the single-page record.
    for open_, close in (('enum agxw_paging_update_detail {', '\n};'),
                         ('typedef struct _AGXW_SINGLE_PAGE_APPLY {', '} AGXW_SINGLE_PAGE_APPLY;'),
                         ('typedef struct _AGXW_TWIN_READER {', '} AGXW_TWIN_READER, *PAGXW_TWIN_READER;'),
                         # Part 8 (b): the two-phase VIRTUAL op's plan.
                         ('typedef enum _AGXW_VIRTUAL_PAGE {', '} AGXW_VIRTUAL_PAGE;'),
                         ('typedef struct _AGXW_VIRTUAL_OP {', '} AGXW_VIRTUAL_OP, *PAGXW_VIRTUAL_OP;')):
        if open_ in paging:
            i = paging.index(open_)
            private += '\n' + paging[i:paging.index(close, i) + len(close)] + '\n'
    fns = [function(paging, n) for n in FUNCTIONS]
    absent = []
    for n in OPTIONAL_FUNCTIONS:
        try:
            fns.append(function(paging, n))
        except SystemExit:
            absent.append(n)
    fns += [function(process, n) for n in PROCESS_FUNCTIONS]
    gen = ['/* GENERATED by run.py: the real code of km/AppleAgxWddmPaging.c and km/AppleAgxWddmProcess.c, '
           'copied unchanged. */',
           '#include "shim.h"']
    gen += [b for b in defines(paging) if not b.startswith('#define APPLE_AGX_WDDM_PAGING_INTERNAL_H')] + defines(process)
    gen += [private, '#include "model.c"']
    gen += [prototype(f) for f in fns]
    gen += fns
    # Which form of the CPU-shadow preparation the tree has (B-3 added InitialUpdate).
    cpu_shadow = function(paging, 'AgxwPageTableTransactionPrepareCpuShadowLocked')
    gen += ['#define HARNESS_CPU_SHADOW_INITIAL %d' % (1 if 'InitialUpdate' in cpu_shadow[:cpu_shadow.index('{')] else 0)]
    # A13 added the table's level.
    gen += ['#define HARNESS_CPU_SHADOW_LEVEL %d' % (1 if 'Level' in cpu_shadow[:cpu_shadow.index('{')] else 0)]
    # Boot 2 (item 1): a leaf table's base VA on its twin and in the transaction.
    gen += ['#define HARNESS_LEAF_BASE %d' % (1 if 'LeafBaseKnown' in paging else 0)]
    gen += ['#define HARNESS_PAGING_OWNER_WAIT_FN %d' % (0 if 'AgxwPagingOwnerWait100nsLocked' in absent else 1)]
    gen += ['#define HARNESS_AGX3_REVOKE_PTE_NOTE %d' % (
        1 if 'AgxwG17RenderNotePteChangeLocked' in paging else 0)]
    gen += ['#define HARNESS_AGX3_SKIP_DIRECT_BINDING %d' % (
        1 if '!AgxwUsesAgx3Backend(Adapter) && Update->PageTableLevel == 0u' in paging else 0)]
    gen += ['#define HARNESS_AGX3_NEW_VALID_ASID_FLUSH %d' % (
        1 if 'else if (new_valid != 0u && AgxwUsesAgx3Backend(Adapter))' in paging else 0)]
    # Part 8: further case files, cases-178-*.c, each with an entry cases_178_<name>(), run after cases.c's
    # own cases in the same program (cases.c's main is renamed, and a generated main calls both).
    gen_base = list(gen)   # the paging code before its case files (the setroot program's base)
    extra = sorted(HERE.glob('cases-178-*.c'))
    extra += sorted(HERE.glob('cases-boot2-*.c'))   # boot 2's case files, after boot 178's (their helpers in scope)
    extra += sorted(HERE.glob('cases-option-a*.c')) # Option A's case files (G17 local segment 2)
    if extra:
        gen += ['#define main paging_cases_main', '#include "cases.c"', '#undef main']
        gen += ['#include "%s"' % p.name for p in extra]
        gen += ['int main(void)', '{', '    int r = paging_cases_main();']
        gen += ['    %s();' % p.stem.replace('-', '_') for p in extra]
        gen += ['    printf("PAGING-178 END failures=%u\\n", fails);', '    return r;', '}']
    else:
        gen += ['#include "cases.c"']
    (out / 'gen-paging.c').write_text('\n'.join(gen) + '\n')

    uat = tree / 'drivers/AppleAgxWddm/core'
    bo = tree / 'drivers/AppleAgxWddm/core'
    srcs = [out / 'gen-paging.c', d / 'core/agxw_paging.c', d / 'core/agxw_contract.c', d / 'core/agxw_backing_pool.c',
            d / 'core/agxw_vm.c', d / 'core/agxw_profile.c', d / 'core/agxw_uat_backend.c', uat / 'agx_uat.c']
    cmd = ['/usr/bin/cc', '-std=c11', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
           '-Wno-missing-braces', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
           '-I', str(HERE), '-I', str(out), '-I', str(d / 'core'), '-I', str(uat), '-I', str(bo),
           *map(str, srcs), '-o', str(out / 'paging-model')]
    b = subprocess.run(cmd, capture_output=True, text=True)
    (out / 'build.log').write_text(' '.join(cmd) + '\n' + b.stdout + b.stderr)
    if b.returncode != 0:
        print((b.stdout + b.stderr)[-4000:])
        raise SystemExit('build failed; see build.log')
    r = subprocess.run([str(out / 'paging-model')], capture_output=True, text=True, timeout=600)
    (out / 'run.log').write_text(r.stdout + r.stderr)

    # The second program: the kernel CPU users (km/AppleAgxWddmMemory.c).
    memory, mem_paths = read_split(d, 'km/AppleAgxWddmMemoryInternal.h', 'km/AppleAgxWddmMemoryPool.c',
                                   'km/AppleAgxWddmMemoryCdd.c', 'km/AppleAgxWddmMemory.c')
    mfns = [function(memory, n) for n in MEMORY_FUNCTIONS]
    mabsent = []
    for n, _ in MEMORY_OPTIONAL_FUNCTIONS:
        try:
            mfns.append(function(memory, n))
        except SystemExit:
            mabsent.append(n)
    ugen = ['/* GENERATED by run.py: the real code of km/AppleAgxWddmMemory.c, copied unchanged. */',
            '#include "cpu-users-shim.h"', '#include "cpu-users-model.c"']
    ugen += [prototype(f) for f in mfns]
    ugen += [stub + ' /* absent from this tree */' for n, stub in MEMORY_OPTIONAL_FUNCTIONS if n in mabsent]
    ugen += mfns + ['#include "cpu-users-cases.c"']
    (out / 'gen-cpu-users.c').write_text('\n'.join(ugen) + '\n')
    ucmd = ['/usr/bin/cc', '-std=c11', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
            '-Wno-missing-braces', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
            '-I', str(HERE), '-I', str(out), '-I', str(d / 'core'), '-I', str(uat), '-I', str(bo),
            str(out / 'gen-cpu-users.c'), str(d / 'core/agxw_profile.c'), str(d / 'core/agxw_memory.c'),
            str(d / 'core/agxw_contract.c'), str(bo / 'agx_bo_backing.c'),
            str(d / 'core/agxw_cdd_copy.c'), str(d / 'core/agxw_dma_copy.c'), str(uat / 'agx_uat.c'),
            '-o', str(out / 'cpu-users')]
    ub = subprocess.run(ucmd, capture_output=True, text=True)
    (out / 'build-cpu-users.log').write_text(' '.join(ucmd) + '\n' + ub.stdout + ub.stderr)
    if ub.returncode != 0:
        print((ub.stdout + ub.stderr)[-4000:])
        raise SystemExit('cpu-users build failed; see build-cpu-users.log')
    ur = subprocess.run([str(out / 'cpu-users')], capture_output=True, text=True, timeout=600)
    (out / 'run-cpu-users.log').write_text(ur.stdout + ur.stderr)
    # The third program: the display's removal pass (km/AppleAgxWddmDisplay.c).
    display = (d / 'km/AppleAgxWddmDisplay.c').read_text()
    dgen = ['/* GENERATED by run.py: the real code of km/AppleAgxWddmDisplay.c, copied unchanged. */',
            '#include "shim.h"', '#include "display-model.c"']
    dfns = [function(display, n) for n in DISPLAY_FUNCTIONS]
    dabsent = []
    for n, stub in DISPLAY_OPTIONAL_FUNCTIONS:
        if re.search(r'(?m)^[A-Za-z_][\w \t\*]*\b' + n + r'\s*\(', display):
            dfns.append(function(display, n))
        else:
            dabsent.append(n)
            dgen.append(stub + ' { (void)A; ' + ('return 0; ' if stub.startswith('LONG') else '') + '} /* absent */')
    dgen += [prototype(f) for f in dfns] + dfns + ['#include "display-cases.c"']
    (out / 'gen-display-removal.c').write_text('\n'.join(dgen) + '\n')
    dcmd = ['/usr/bin/cc', '-std=c11', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
            '-Wno-unused-parameter', '-Wno-missing-braces', '-fsanitize=address,undefined',
            '-fno-sanitize-recover=undefined', '-I', str(HERE), '-I', str(out), '-I', str(d / 'core'),
            '-I', str(uat), '-I', str(bo), str(out / 'gen-display-removal.c'),
            str(d / 'core/agxw_video_plane.c'), '-o', str(out / 'display-removal')]
    db = subprocess.run(dcmd, capture_output=True, text=True)
    (out / 'build-display-removal.log').write_text(' '.join(dcmd) + '\n' + db.stdout + db.stderr)
    if db.returncode != 0:
        print((db.stdout + db.stderr)[-4000:])
        raise SystemExit('display-removal build failed; see build-display-removal.log')
    dr = subprocess.run([str(out / 'display-removal')], capture_output=True, text=True, timeout=600)
    (out / 'run-display-removal.log').write_text(dr.stdout + dr.stderr)
    # The fourth program: the GPU off (core/agxw_agx3_boot.c, compiled unchanged with its real dependencies)
    # against a stand-in register file that traps every access once the off is confirmed.
    gsrcs = [HERE / 'gpu-off-cases.c', *boot_core_sources(d / 'core'),
             d / 'core/agxw_agx3_boot.c', d / 'core/agxw_agx3_graph.c',
             d / 'core/agxw_kernel_uat.c', uat / 'agx_uat.c']
    gcmd = ['/usr/bin/cc', '-std=c11', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
            '-Wno-unused-parameter', '-Wno-missing-braces', '-fsanitize=address,undefined',
            '-fno-sanitize-recover=undefined', '-I', str(d / 'core'), '-I', str(uat),
            *[str(p) for p in gsrcs], '-o', str(out / 'gpu-off')]
    gb = subprocess.run(gcmd, capture_output=True, text=True)
    (out / 'build-gpu-off.log').write_text(' '.join(gcmd) + '\n' + gb.stdout + gb.stderr)
    if gb.returncode != 0:
        print((gb.stdout + gb.stderr)[-4000:])
        raise SystemExit('gpu-off build failed; see build-gpu-off.log')
    gr = subprocess.run([str(out / 'gpu-off')], capture_output=True, text=True, timeout=600)
    (out / 'run-gpu-off.log').write_text(gr.stdout + gr.stderr)
    fr, fabsent, fence_paths = fence(tree, d, out, header)   # the fifth program (FAILURE-MODES-178-fence.md)
    # The sixth program: the flip DDIs of km/AppleAgxWddmDisplay.c (item 178-flips; flips.py).
    fspec = importlib.util.spec_from_file_location('flips', HERE / 'flips.py')
    flips = importlib.util.module_from_spec(fspec)
    fspec.loader.exec_module(flips)
    flr, _, flabsent, finputs = flips.build_and_run(tree, out)
    # The seventh program: SetRootPageTable down to the real G17 backend (setroot-cases.c).
    g17r = (d / 'km/AppleAgxWddmUnifiedRender.c').read_text()
    rnames = [n for n in G17RENDER_FUNCTIONS if re.search(r'(?m)^[A-Za-z_][\w \t\*]*\b' + n + r'\s*\(', g17r)]
    rfns = [function(g17r, n) for n in rnames]
    (out / 'gen-g17render.c').write_text('\n'.join(
        ['/* GENERATED by run.py: the real code of km/AppleAgxWddmUnifiedRender.c, copied unchanged. */'] +
        [f'#define HARNESS_HAS_{n} 1' for n in rnames] +
        defines(g17r, {'AGXW_G17R_MAGIC', 'AGXW_G17R_PAGE', 'AGXW_G17R_WHERE'}) + [prototype(f) for f in rfns] +
        rfns) + '\n')
    stubs = G17RENDER_FUNCTIONS[1:]
    sgen = '\n'.join(gen_base).replace('#include "model.c"', ''.join(f'#define {n} model_{n}\n' for n in stubs) +
                                  '#include "model.c"\n' + ''.join(f'#undef {n}\n' for n in stubs))
    (out / 'gen-setroot.c').write_text(sgen + '\n#include "setroot-cases.c"\n')
    scmd = [str(out / 'gen-setroot.c') if c == str(out / 'gen-paging.c') else c for c in cmd[:-1]]
    scmd.append(str(out / 'setroot'))
    sb = subprocess.run(scmd, capture_output=True, text=True)
    (out / 'build-setroot.log').write_text(' '.join(scmd) + '\n' + sb.stdout + sb.stderr)
    if sb.returncode != 0:
        print((sb.stdout + sb.stderr)[-4000:])
        raise SystemExit('setroot build failed; see build-setroot.log')
    sr = subprocess.run([str(out / 'setroot')], capture_output=True, text=True, timeout=600)
    (out / 'run-setroot.log').write_text(sr.stdout + sr.stderr)
    lr, labsent, linputs = lost(tree, d, out)   # the eighth program (FAILURE-MODES-boot2-fence.md)
    oar, oaabsent, oainputs = option_a(tree, d, out)   # the ninth program (Option A)
    r = subprocess.CompletedProcess(r.args, r.returncode | ur.returncode | dr.returncode | gr.returncode | fr.returncode |
                                    flr.returncode | sr.returncode | lr.returncode | oar.returncode,
                                    r.stdout + ur.stdout + dr.stdout + gr.stdout + fr.stdout + flr.stdout + sr.stdout +
                                    lr.stdout + oar.stdout,
                                    r.stderr + ur.stderr + dr.stderr + gr.stderr + fr.stderr + flr.stderr + sr.stderr +
                                    lr.stderr + oar.stderr)
    cases, rules = {}, {}
    for line in r.stdout.splitlines():
        m = re.match(r'^(PASS|FAIL) (\S+) (\S+): ', line)
        if m:
            v, rule, case = m.groups()
            cases.setdefault(case, {'rule': rule, 'verdict': 'PASS'})
            if v == 'FAIL':
                cases[case]['verdict'] = 'FAIL'
    for c in cases.values():
        rules.setdefault(c['rule'], {'cases': 0, 'fail': 0})
        rules[c['rule']]['cases'] += 1
        rules[c['rule']]['fail'] += c['verdict'] == 'FAIL'
    try:
        commit = subprocess.check_output(['/usr/bin/git', '-C', str(tree), 'rev-parse', 'HEAD'], text=True,
                                         env={'GIT_NO_LAZY_FETCH': '1', 'PATH': '/usr/bin:/bin'}).strip()
        dirty = subprocess.check_output(['/usr/bin/git', '-C', str(tree), 'status', '--porcelain',
                                         '--untracked-files=no'], text=True,
                                        env={'GIT_NO_LAZY_FETCH': '1', 'PATH': '/usr/bin:/bin'}).strip() != ''
    except (OSError, subprocess.CalledProcessError):
        commit, dirty = None, None
    inputs = {str(p.relative_to(tree)) if p.is_relative_to(tree) else str(p): sha(p.read_bytes())
              for p in [*paging_paths, d / 'km/AppleAgxWddmProcess.c', d / 'km/AppleAgxWddm.h', *srcs[1:],
                        *mem_paths, HERE / 'shim.h', HERE / 'model.c', HERE / 'cases.c',
                        HERE / 'cpu-users-shim.h', HERE / 'cpu-users-model.c', HERE / 'cpu-users-cases.c',
                        d / 'km/AppleAgxWddmDisplay.c', HERE / 'display-model.c', HERE / 'display-cases.c',
                        *gsrcs, *fence_paths, d / 'core/agxw_unified_noprod.c',
                        HERE / 'fence-shim.h', HERE / 'fence-model.c', HERE / 'fence-cases.c', *finputs, *extra,
                        d / 'km/AppleAgxWddmUnifiedRender.c', HERE / 'setroot-cases.c', *linputs, *oainputs,
                        Path(__file__).resolve()]}
    result = {'schema': 'j813-paging-model-v1', 'tree': str(tree), 'commit': commit, 'tree_dirty': dirty,
              'inputs': inputs, 'generated_sha256': sha((out / 'gen-paging.c').read_bytes()),
              'absent_functions': absent,
              'exit_code': r.returncode,
              'ran_to_end': 'PAGING-MODEL END' in r.stdout and 'CPU-USERS END' in r.stdout and
                            (not extra or 'PAGING-178 END' in r.stdout) and
                            'DISPLAY-REMOVAL END' in r.stdout and 'GPU-OFF END' in r.stdout and 'FENCE END' in r.stdout and
                            'FLIPS END' in r.stdout and 'SETROOT END' in r.stdout and 'LOST END' in r.stdout and
                            'OPTION-A END' in r.stdout,
              'absent_display_functions': dabsent, 'absent_memory_functions': mabsent,
              'absent_fence_functions': fabsent, 'absent_flip_functions': flabsent, 'absent_lost_functions': labsent,
              'absent_option_a_functions': oaabsent,
              'rules': rules, 'cases': cases}
    (out / 'result.json').write_text(json.dumps(result, indent=1, sort_keys=True) + '\n')
    print(r.stdout[-6000:])
    print(json.dumps({'rules': rules, 'ran_to_end': result['ran_to_end'], 'exit_code': r.returncode}))
    return 0 if result['ran_to_end'] else 1


if __name__ == '__main__':
    sys.exit(main())
