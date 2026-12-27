#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Actual standard primary ownership transaction; Windows PFN/CPU maps modeled (since 0.20.3.0 U1b an Mm-level
model: the real source mappers run on it).

Two binaries from one actual.h: e2e (the 33 standard checks, exits on the first failure) and r1fast (the U1b cases of
design r2 A5, standard-r1fast-e2e.c, one process per case, checks that do not exit). --tree runs on another source
tree (the mutants' copies). --mutants applies each of MUTANTS to a copy of the tree's drivers/ and judges it by the
design's kill rule: it BUILDS, its witness FAIL line is printed (and absent from the unmutated run), every listed case
fails, and every other case keeps its verdict and its failure lines."""
import argparse,hashlib,json,re,shutil,subprocess,sys,os
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
from run import function
H=Path(__file__).resolve().parent;R=H.parents[1]
def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
CASES=['c1b_full_frame','c1b_unaligned_offset','c1b_odd_length','c1b_bad_pfn','c1b_map_refused','c1b_one_map','c1b_mode0_mid_chunk','c1a_absent','c1a_wc','c1a_unknown','c1a_no_alias','c1a_dsb','c1a_chunk_edge','c1a_alloc_refused','c1a_capacity_short','c1a_alignment','c1p_two_pieces','c1p_unaligned_split','c1p_piece_refused','c1p_bad_pfn_late']
def own_chunk_pin(t):
 """Case 19's source pin (design r2 A6; reviewer part 35 S5): U1a's own-chunk arrays are touched only by their
 allocator and the two slot-page helpers, the helpers are called only at the copy, acquire, slot-page and validation
 sites, and no MmMap* / MmMapIoSpace* call receives an own chunk or a helper's address. Returns the failing checks."""
 own=re.compile(r'\bOwn(Cpu|Physical|Raw)\b');helper=re.compile(r'\bAgxwStandardSlot(Cpu|Physical)\(')
 s=t[t.index('typedef struct _AGXW_STANDARD_SNAPSHOT {'):t.index('} AGXW_STANDARD_SNAPSHOT;')]
 present=all(x in s for x in ('OwnCpu','OwnPhysical','OwnRaw'))
 sites=['AgxwStandardSnapshotCopyLocked','AgxwStandardSnapshotAcquireLocked','AgxwStandardSnapshotSlotPages','AgxwDereferenceDisplayPhysicalPagesLocked']
 helpers=['AgxwStandardSlotCpu','AgxwStandardSlotPhysical'];fn=lambda n:function(t,n) if present else ''
 calls=[t[m.start():t.index(';',m.start())] for m in re.finditer(r'\bMmMap\w*\(',t)]
 checks=[('the own-chunk arrays exist in AGXW_STANDARD_SNAPSHOT (OwnCpu, OwnPhysical, OwnRaw)',present),
  ('the own-chunk arrays are touched only by their allocator and the two slot-page helpers',present and len(own.findall(t))==len(own.findall(s))+sum(len(own.findall(fn(n))) for n in ['AgxwG17OwnSlotChunksAllocate']+helpers)),
  ('the slot-page helpers are called only at the copy, acquire, slot-page and validation sites',present and len(helper.findall(t))==sum(len(helper.findall(fn(n))) for n in sites+helpers) and all(helper.search(fn(n)) for n in sites)),
  ('no MmMap* or MmMapIoSpace* call receives an own chunk or a slot-page helper\'s address',present and not any(own.search(c) or helper.search(c) for c in calls))]
 return ['FAIL c1a_no_alias: source pin: %s'%x for x,ok in checks if not ok]
def record_decodes(o,out):
 """c1a_wc's reservation record, decoded by the reviewed decoder (design r2 B4). Returns the failing checks."""
 dec=R/'integration/j813-unified-display/decode-snapshot-slot-v1.py';m=re.search(r'(?m)^RECORD c1a_wc 1 ([0-9a-f]{80})$',out)
 if not dec.exists() or not m:return ['FAIL c1a_wc: the reservation record decodes with decode-snapshot-slot-v1.py']
 b=o/'slot-record-c1a_wc.bin';b.write_bytes(bytes.fromhex(m.group(1)))
 r=subprocess.run([sys.executable,'-I',str(dec),str(b)],capture_output=True,text=True)
 try:d=json.loads(r.stdout)
 except ValueError:d={}
 ok=r.returncode==0 and d.get('requested')==1 and d.get('applied')==1 and d.get('status')==0 and d.get('slot_pages')==1040 and d.get('own_capacity_pages')==1280
 return [] if ok else ['FAIL c1a_wc: the reservation record decodes with decode-snapshot-slot-v1.py']
E2E='standard_33'  # the 33 standard checks, judged as one case beside the U1b cases
M='drivers/AppleAgxWddm/km/AppleAgxWddmMemory.c'
MUTANTS=(
 # U1b (design r2 A5). Each is one exact edit of the tree's M, applied to a copy.
 # Re-aimed at the U1b pieces code (f242e48): the copy loop is one level deeper. m1b-fallback-on-bad-pfn is retired
 # as equivalent there: AgxwCddWholePagesValidLocked checks the same PFN array by the same rules under the same lock
 # before the first piece, so no invalid PFN reaches the piece's status test; m1p-no-precheck takes its place.
 {'name':'m1b-no-fallback','what':'a refused piece map fails the refill instead of falling back to the span loop','file':M,
  'old':'        if (status != STATUS_INSUFFICIENT_RESOURCES)\n            return status;\n        pool->WholeMapFallbacks++;\n',
  'new':'        if (!NT_SUCCESS(status))\n            return status;\n        pool->WholeMapFallbacks++;\n',
  'cases':['c1b_map_refused','c1p_piece_refused'],'must_fail':['FAIL c1b_map_refused: the refill succeeds through the span fallback (STATUS_SUCCESS)']},
 {'name':'m1b-piece-off-by-one','what':'each copy piece of a mapped piece one byte longer than the rest of its slot page','file':M,
  'old':'                SIZE_T piece = NTASI_AGX_BO_UAT_PAGE_SIZE - at % NTASI_AGX_BO_UAT_PAGE_SIZE;\n',
  'new':'                SIZE_T piece = NTASI_AGX_BO_UAT_PAGE_SIZE - at % NTASI_AGX_BO_UAT_PAGE_SIZE + 1u;\n',
  'cases':['c1b_full_frame','c1b_unaligned_offset','c1b_odd_length','c1b_mode0_mid_chunk',
           'c1a_absent','c1a_wc','c1a_chunk_edge','c1a_alloc_refused','c1a_capacity_short','c1a_alignment',
           'c1b_map_refused','c1p_two_pieces','c1p_unaligned_split','c1p_piece_refused'],
  'must_fail':['FAIL c1b_mode0_mid_chunk: each copy piece ends at a 16 KiB slot page (no piece crosses one)']},
 {'name':'m1b-no-unmap','what':'a mapped piece is never unmapped','file':M,
  'old':'            AgxwCddUnmapSpan(NULL, &whole);\n','new':'',
  'cases':['c1b_full_frame','c1b_unaligned_offset','c1b_odd_length','c1b_one_map','c1b_mode0_mid_chunk',
           'c1b_map_refused','c1p_two_pieces','c1p_unaligned_split','c1p_piece_refused'],
  'must_fail':['FAIL c1b_one_map: map and unmap balance: unmaps == maps, none live after the refill']},
 # Reviewer part 37, S3: the whole-frame mapper asks for a bugcheck on failure.
 {'name':'m1b-bugcheck-true','what':'the whole-frame mapper passes BugCheckOnFailure TRUE','file':M,
  'old':'\n        Mdl, KernelMode, cache_type, NULL, FALSE,\n','new':'\n        Mdl, KernelMode, cache_type, NULL, TRUE,\n',
  'cases':['c1b_one_map'],'must_fail':['FAIL c1b_one_map: every map passes BugCheckOnFailure FALSE']},
 # U1b pieces (the coordinator's order of 2026-11-19; reviewer part 38).
 {'name':'m1p-one-piece','what':'the released capacity (65535: Size read unsigned) and its asserts dropped: one 4,160-page map','file':M,
  'old':'#define AGXW_CDD_WHOLE_PAGE_CAPACITY 4088u\n_Static_assert(sizeof(MDL) + AGXW_CDD_WHOLE_PAGE_CAPACITY * sizeof(PFN_NUMBER) <= 32767u,\n    "a whole-frame piece\'s MDL Size must stay positive as a CSHORT");\n_Static_assert(AGXW_CDD_WHOLE_PAGE_CAPACITY % (NTASI_AGX_BO_UAT_PAGE_SIZE / 4096u) == 0u,\n    "a page-aligned whole-frame piece ends on a 16 KiB slot page");\n',
  'new':'#define AGXW_CDD_WHOLE_PAGE_CAPACITY \\\n    ((65535u - (ULONG)sizeof(MDL)) / (ULONG)sizeof(PFN_NUMBER))\n',
  'cases':['c1b_map_refused','c1b_one_map','c1p_two_pieces','c1p_unaligned_split','c1p_piece_refused'],
  'must_fail':['FAIL c1p_two_pieces: each mapping\'s MDL size field is positive as a signed 16-bit value (48 + 8 x pages < 32,768)']},
 {'name':'m1p-edge-off-by-one','what':'each piece ends one byte before its 4,088th source page ends','file':M,
  'old':'             (SIZE_T)((aperture + from) & (PAGE_SIZE - 1u));\n',
  'new':'             (SIZE_T)((aperture + from) & (PAGE_SIZE - 1u)) - 1u;\n',
  'cases':['c1b_map_refused','c1b_one_map','c1p_two_pieces','c1p_unaligned_split','c1p_piece_refused'],
  'must_fail':['FAIL c1p_two_pieces: the mappings cover the frame\'s 4,160 pages once, in order']},
 {'name':'m1p-piece-edge-ignored','what':'a copy piece is clamped at the frame end, not at its map-piece edge','file':M,
  'old':'                if (piece > to - at) piece = to - at;\n',
  'new':'                if (piece > Length - at) piece = Length - at;\n',
  'cases':['c1p_unaligned_split'],
  'must_fail':['FAIL c1p_unaligned_split: every copy source lies inside its piece\'s mapping (no copy runs past a mapping\'s end)']},
 {'name':'m1p-spans-from-start','what':'a refused piece is copied by spans from the frame start, not from where the copy stopped','file':M,
  'old':'        for (SIZE_T done = from; done < to; ) {\n','new':'        for (SIZE_T done = 0; done < to; ) {\n',
  'cases':['c1b_map_refused','c1p_piece_refused'],
  'must_fail':['FAIL c1p_piece_refused: second piece refused: only it is copied by 64 KiB spans (5 span maps, from where the first piece stopped)']},
 {'name':'m1p-no-precheck','what':'the frame\'s range and PFNs are not checked before the first piece','file':M,
  'old':'    status = AgxwCddWholePagesValidLocked(Adapter, aperture, Length);\n    if (!NT_SUCCESS(status))\n        return status;\n',
  'new':'',
  'cases':['c1p_bad_pfn_late'],'must_fail':['FAIL c1p_bad_pfn_late: refill: no byte of the slot written']},
 # U1a (design r2 A6), re-aimed: the pieces code has one DSB SY, after the last piece, on both paths.
 {'name':'m1a-no-dsb','what':'the copy ends with KeMemoryBarrier (DMB SY) instead of the DSB SY','file':M,
  'old':'    _DataSynchronizationBarrier(); /* U1a: DSB SY, not DMB: every slot store is complete */\n',
  'new':'    KeMemoryBarrier(); /* mutant */\n',
  'cases':['c1a_dsb'],'must_fail':['FAIL c1a_dsb: mode 0: the refill ends with one DSB SY after its last slot store, then the generation']},
 {'name':'m1a-slots-from-pool-in-mode-1','what':'mode 1 reserves the slots from the pool bitmap (the own chunks never published)','file':M,
  'old':'    } else if (pool->SlotOwnReady && Pages <= AGXW_G17_OWN_PAGES_PER_SLOT) {\n',
  'new':'    } else if (FALSE) {\n',
  'cases':['c1a_wc','c1a_no_alias','c1a_dsb','c1a_chunk_edge','c1a_alignment'],
  'must_fail':['FAIL c1a_no_alias: no leased PA lies in a chunk that holds a slot page']},
 {'name':'m1a-default-wc','what':'an absent parameter read as 1','file':M,
  'old':'    if (record->requested == AGXW_UNIFIED_SNAPSHOT_SLOT_OWN_WC) {\n',
  'new':'    if (record->requested == AGXW_UNIFIED_SNAPSHOT_SLOT_OWN_WC || record->requested == AGXW_UNIFIED_SNAPSHOT_SLOT_ABSENT) {\n',
  'cases':['standard_33','c1b_full_frame','c1b_unaligned_offset','c1b_odd_length','c1b_mode0_mid_chunk','c1a_absent',
           'c1p_two_pieces','c1p_unaligned_split','c1p_piece_refused'],
  'must_fail':['FAIL c1a_absent: no parameter: pool init takes only the pool\'s 32 MmNonCached chunks (no extra contiguous allocation)']},
 {'name':'m1a-edge-off-by-one','what':'an own-chunk slot page\'s CPU address taken from chunk (Page + 1) / 256','file':M,
  'old':'    return Slot->OwnCpu[Page / AGXW_G17_PRIMARY_CHUNK_PAGES] +\n',
  'new':'    return Slot->OwnCpu[(Page + 1u) / AGXW_G17_PRIMARY_CHUNK_PAGES] +\n',
  'cases':['c1a_wc','c1a_chunk_edge','c1a_alignment'],
  'must_fail':['FAIL c1a_chunk_edge: the bytes at every slot page\'s physical address equal the source across each own-chunk edge']},
 {'name':'m1a-refusal-fails-start','what':'a refused own chunk fails pool init','file':M,
  'old':'        if (NT_SUCCESS(own)) {\n            pool->SlotOwnReady = TRUE;\n',
  'new':'        if (!NT_SUCCESS(own)) {\n            status = own;\n            goto Fail;\n        }\n        if (NT_SUCCESS(own)) {\n            pool->SlotOwnReady = TRUE;\n',
  'cases':['c1a_alloc_refused'],'must_fail':['FAIL c1a_alloc_refused: pool init still succeeds when an own chunk is refused']},
 {'name':'m1a-no-rounding','what':'the own chunk base used unrounded (4 KiB aligned)','file':M,
  'old':'            own_aligned = (own_raw + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) &\n                          ~((uint64_t)NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);\n',
  'new':'            own_aligned = own_raw;\n',
  'cases':['c1a_alignment'],
  'must_fail':['FAIL c1a_alignment: every own-chunk slot page PA is 16 KiB aligned and below 2^42 (the model\'s bases are 4 KiB aligned)']},
)
def run_mutant(m,tree,out,base_cases,base_failures):
 """Copy tree/drivers, apply the edit once, run this workflow on the copy, judge it against the unmutated run."""
 mdir=out/('mutant-'+m['name']);rec={k:m[k] for k in ('name','what','file','old','new','cases','must_fail')}
 mtree=mdir/'tree';shutil.copytree(tree/'drivers',mtree/'drivers',symlinks=True);target=mtree/m['file'];text=target.read_text()
 rec['occurrences']=text.count(m['old'])
 if rec['occurrences']!=1:rec.update(built=False,killed=False,error='the edit does not apply exactly once');return rec
 target.write_text(text.replace(m['old'],m['new']));rec['file_sha256']={'before':hashlib.sha256(text.encode()).hexdigest(),'after':sha(target)}
 cmd=[sys.executable,str(Path(__file__).resolve()),'--out',str(mdir/'run'),'--tree',str(mtree)];rec['command']=cmd
 subprocess.run(cmd,capture_output=True,text=True,timeout=1800)
 try:r=json.loads((mdir/'run/result.json').read_text())
 except (OSError,ValueError) as e:rec.update(built=False,killed=False,error='no mutant result: %s'%e);return rec
 rec['result_sha256']=sha(mdir/'run/result.json');rec['built']=bool(r.get('built'))
 cases={c['case']:c['verdict'] for c in r.get('cases',[])};failures=r.get('failures',[])
 mine=lambda f:any(f.startswith('FAIL %s:'%c) for c in m['cases'])
 rec['cases_changed']=sorted(c for c in set(cases)|set(base_cases) if cases.get(c)!=base_cases.get(c))
 rec['failing_checks']=[f for f in failures if mine(f)]
 rec['must_fail_missing']=[f for f in m['must_fail'] if f not in failures]
 rec['must_fail_in_base']=[f for f in m['must_fail'] if f in base_failures]
 others=[c for c in set(cases)|set(base_cases) if c not in m['cases']]
 rec['other_cases_unchanged']=all(cases.get(c)==base_cases.get(c) for c in others) and sorted(f for f in failures if not mine(f))==sorted(f for f in base_failures if not mine(f))
 rec['killed']=rec['built'] and not rec['must_fail_missing'] and not rec['must_fail_in_base'] and all(cases.get(c)=='FAIL' for c in m['cases']) and rec['other_cases_unchanged']
 return rec
def main():
 p=argparse.ArgumentParser();p.add_argument('--out',type=Path,required=True);p.add_argument('--tree',type=Path,default=R);p.add_argument('--mutants',action='store_true');a=p.parse_args();o=a.out.resolve();o.mkdir(parents=True,exist_ok=False)
 tree=a.tree.resolve();D=tree/'drivers/AppleAgxWddm'
 t=(D/'km/AppleAgxWddmMemory.c').read_text();g17=(D/'km/AppleAgxWddmUnifiedRender.c').read_text()
 block=t[t.index('#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC'):t.index('typedef struct _AGXW_OPEN_ALLOCATION')]
 pool=t[t.index('/* A bounded primary-only pool'):t.index('static NTSTATUS AgxwMemoryPrimaryArenaReserve(')]
 funcs=['AgxwMemoryFallbackRecordsProvision','AgxwMemoryFallbackRecordsDestroy','AgxwMemoryCopySourceIntoShadowLocked','AgxwMemoryCopyShadowBytesToSourcePageLocked','AgxwStandardNativeReadyLocked','AgxwStandardNativeCopyLocked','AgxwPrimaryWriteAllocationValid','AgxwPrimaryWritesQuarantineLocked','AgxwPrimaryWritesCancelLocked','AgxwPrimaryWritesValidateLocked','AgxwPrimaryWritesPublishedLocked','AgxwPrimaryWritesCompleteLocked','AgxwCddRectInside','AgxwCddFormatsByteCompatible','AgxwStandardShadow','AgxwStandardCpuReadyLocked','AgxwStandardCddLocked','AgxwDisplayAllocationNeedsSnapshot','AgxwCddMapSpanLocked','AgxwCddUnmapSpan','AgxwStandardSnapshotCopyLocked','AgxwStandardSnapshotAcquireLocked','AgxwStandardSnapshotSlotPages','AgxwStandardSnapshotFillLocked','AgxwDereferenceDisplayPhysicalPagesLocked']
 # U1b's whole-frame mapper and fallback counter, read only once the driver has them (the cases are red before).
 defs=[]
 if re.search(r'(?m)^static NTSTATUS AgxwCddMapWholeLocked\(',t):funcs.insert(funcs.index('AgxwStandardSnapshotCopyLocked'),'AgxwCddMapWholeLocked')
 # U1b pieces: the refill's up-front page check, read only once the driver has it.
 if re.search(r'(?m)^static NTSTATUS AgxwCddWholePagesValidLocked\(',t):funcs.insert(funcs.index('AgxwStandardSnapshotCopyLocked'),'AgxwCddWholePagesValidLocked')
 if 'ULONG WholeMapFallbacks;' in pool:defs.append('-DAGXW_U1B_WHOLE_MAP_FALLBACKS=1')
 write=t[t.index('struct _AGXW_PRIMARY_WRITE_SET {'):t.index('/* DeviceLock held. CPU source identity',t.index('struct _AGXW_PRIMARY_WRITE_SET {'))]
 # 0.20.3.0 U1b expectation: the real span mapper and its types run on standard-shim.h's Mm-level model
 # (AGXW_SHIM_MM_MODEL); the two constants it checks PFNs against are taken from the driver's own text.
 hdr=(D/'km/AppleAgxWddm.h').read_text();cdd=t[t.index('#define AGXW_CDD_ALIAS_PAGE_CAPACITY'):t.index('static ULONG AgxwCddAllocationStateLocked(')]
 (o/'aperture-consts.h').write_text(re.search(r'(?m)^#define AGXW_APERTURE_INVALID_PFN .*$',hdr).group(0)+'\n'+re.search(r'(?m)^#define AGXW_PHYSICAL_ADDRESS_LIMIT .*$',t).group(0)+'\n')
 code='#include "standard-shim.h"\n#include "agxw_cdd_copy.h"\n'+block+pool+cdd+function(g17,'AgxwG17RenderCpuAccessReadyLocked')+'\ntypedef struct _AGXW_PRIMARY_WRITE_SET AGXW_PRIMARY_WRITE_SET;\n'+write+'\n#define AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT 3\n'+'\n'.join(function(t,n)for n in funcs)
 (o/'actual.h').write_text(code)
 # Exact real callers are bound, distinct from the modeled Windows scheduler.
 cdd=function(t,'AgxwExecuteCddPresentInternal');assert cdd.index('AgxwStandardCddLocked(')<cdd.index('AgxwAdoptNoteCddTouchLocked(')
 publish=function(g17,'AgxwG17rPublish');assert publish.index('AgxwPrimaryWritesValidateLocked(')<publish.index('AgxwPrimaryWritesPublishedLocked(')
 submit=(D/'km/AppleAgxWddmSubmit.c').read_text();assert 'NT_SUCCESS(execute_status) && (!Adapter->G17PrimaryWriteContract || referenced)'in submit
 files=[D/'km/AppleAgxWddmMemory.c',D/'km/AppleAgxWddmSubmit.c',D/'km/AppleAgxWddmPaging.c',D/'km/AppleAgxWddmUnifiedRender.c',D/'km/AppleAgxWddm.h',D/'core/agxw_memory.h',D/'core/agxw_contract.h',D/'core/agxw_contract.c',D/'core/agxw_profile.c',D/'core/agxw_cdd_copy.h',D/'core/agxw_cdd_copy.c',H/'run.py',H/'run-standard.py',H/'standard-shim.h',H/'standard-e2e.c',H/'standard-r1fast-e2e.c',R/'integration/j813-unified-display/STANDARD-PRIMARY-FAILURES.md']
 pins={str(p):sha(p)for p in files};cc=subprocess.check_output(['xcrun','--find','clang'],text=True).strip()
 base=['/usr/bin/clang','-std=c11','-g','-O1','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-parameter','-Wno-multichar','-DAGXW_SHIM_MM_MODEL']+defs+['-fsanitize=address,undefined','-I'+str(H),'-I'+str(o),'-I'+str(D/'core'),'-I'+str(tree/'drivers/AppleAgxWddm/core')]
 core=[str(D/'core/agxw_cdd_copy.c'),str(D/'core/agxw_profile.c'),str(D/'core/agxw_contract.c')]
 cmd=base+[str(H/'standard-e2e.c')]+core+['-o',str(o/'e2e')];cmd2=base+[str(H/'standard-r1fast-e2e.c')]+core+['-o',str(o/'r1fast')]
 j=dict(result='INCOMPLETE',tree=str(tree),sources=pins,argv=cmd,argv_cases=cmd2,defines=defs,compiler={cc:sha(cc)},hardware_qualified=False,built=False,model=['Windows allocations/PFNs, source mapping (Mm-level: MmMapLockedPagesSpecifyCache a copy-in of each PFN), CPU copy primitives and page-table walk/submit refs modeled','Actual pool/provision, CDD preflight/publication, v6 validate/publish/retire/copy, immutable snapshot acquire/release/refill, span and whole-frame mappers run together','G17 real retirement owner helper exercised; firmware produces modeled bytes after retirement boundary, no hardware claim'])
 cases=[];failures=[]
 try:
  r=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(o/'build.log').write_bytes(r.stdout);assert not r.returncode,'build'
  r=subprocess.run(cmd2,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(o/'build-cases.log').write_bytes(r.stdout);assert not r.returncode,'build of the U1b cases'
  j['built']=True
  r=subprocess.run([o/'e2e'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(o/'trace.log').write_bytes(r.stdout);j['checks']=sum(x.startswith(b'PASS ')for x in r.stdout.splitlines())
  ok=not r.returncode and b'WORKFLOW PASS' in r.stdout;cases.append(dict(case=E2E,verdict='PASS' if ok else 'FAIL',checks=j['checks']))
  failures+=['FAIL %s: %s'%(E2E,x[5:]) for x in r.stdout.decode('latin-1').splitlines() if x.startswith('FAIL ')]
  if not ok and not any(f.startswith('FAIL %s:'%E2E) for f in failures):failures.append('FAIL %s: the 33 checks ran to their end (rc=%d)'%(E2E,r.returncode))
  for c in CASES:
   r=subprocess.run([o/'r1fast',c],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=900);out=r.stdout.decode('latin-1');(o/('case-%s.log'%c)).write_text(out)
   m=re.search(r'(?m)^CASE (PASS|FAIL) %s \| checks=(\d+)$'%c,out);lines=[x for x in out.splitlines() if x.startswith('FAIL %s:'%c)]
   if not m:lines.append('FAIL %s: the case ran to its end (rc=%d)'%(c,r.returncode))
   if c=='c1a_no_alias':lines+=own_chunk_pin(t)
   if c=='c1a_wc':lines+=record_decodes(o,out)
   verdict='PASS' if m and m.group(1)=='PASS' and not r.returncode and not lines else 'FAIL'
   cases.append(dict(case=c,verdict=verdict,checks=int(m.group(2)) if m else 0));failures+=lines
  j['result']='PASS' if all(c['verdict']=='PASS' for c in cases) else 'FAIL'
  assert all(sha(p)==h for p,h in pins.items()),'source drift'
 except Exception as e:j['result']='FAIL';j['error']=str(e)
 j['cases']=cases;j['failures']=failures
 if a.mutants:
  base_cases={c['case']:c['verdict'] for c in cases};j['mutants']=[]
  if j['result']!='PASS':j['mutants_error']='the unmutated run is not PASS: no mutant is judged against it'
  else:
   for m in MUTANTS:j['mutants'].append(run_mutant(m,tree,o,base_cases,failures))
   if not all(x['killed'] for x in j['mutants']):j['result']='FAIL';j['error']='a mutant was not killed (or not built)'
  if 'mutants_error' in j:j['result']='FAIL'
 j['artifacts']={str(p.relative_to(o)):sha(p)for p in o.rglob('*')if p.is_file() and 'mutant-' not in str(p.relative_to(o))};(o/'result.json').write_text(json.dumps(j,indent=2)+'\n')
 print(j['result'],j.get('checks'),j.get('error'),'cases:',' '.join('%s=%s'%(c['case'],c['verdict'])for c in cases));return j['result']!='PASS'
if __name__=='__main__':sys.exit(main())
