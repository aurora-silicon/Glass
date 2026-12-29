#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Extend primary ownership with actual pool→records→retired reuse workflow."""
import argparse,hashlib,json,os,subprocess,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
from run import function
H=Path(__file__).resolve().parent;S=H.parents[1];D=S/'drivers/AppleAgxWddm'
def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def main():
 p=argparse.ArgumentParser();p.add_argument('--out',type=Path,required=True);a=p.parse_args();o=a.out.resolve();o.mkdir(parents=True,exist_ok=False)
 src=D/'km/AppleAgxWddmMemory.c';t=src.read_text()
 block=t[t.index('#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC'):t.index('typedef struct _AGXW_OPEN_ALLOCATION')]
 pool=t[t.index('/* A bounded primary-only pool'):t.index('static NTSTATUS AgxwMemoryPrimaryArenaReserve(')]
 g=o/'provision-actual.h';g.write_text('#include "provision-shim.h"\n'+block+pool+function(t,'AgxwMemoryFallbackRecordsProvision')+'\n'+function(t,'AgxwMemoryFallbackRecordsDestroy')+'\n'+function((D/'km/AppleAgxWddmUnifiedRender.c').read_text(),'AgxwG17RenderCpuAccessReadyLocked')+'\n'+function((D/'km/AppleAgxWddmUnifiedRender.c').read_text(),'AgxwG17RenderVmWalkLocked')+'\n'+function(t,'AgxwPrimaryWriteAllocationValid')+'\n'+function(t,'AgxwLeafTransactionValidateOldBindingLocked')+'\n'+'\n'.join(function(t,n)for n in ['AgxwPrimaryCpuBeginLocked','AgxwPrimaryCpuRowLocked','AgxwPrimaryCpuEndLocked','AgxwPrimaryCpuBindSourceLocked','AgxwPrimaryCpuFinishAndReferenceLocked','AgxwPrimaryDisplayReadyLocked'])+'\n')
 # Actual CreateAllocation and teardown call placement remains a separately
 # stated source binding, not a claim to emulate the entire Windows DDI.
 create=function(t,'AgxwCreateAllocationImpl');assert create.index('AgxwG17PrimaryPlanValid(&plan)')<create.index('ExAllocatePool2(')<create.index('AgxwMemoryFallbackRecordsProvision(')<create.index('allocation->Magic =')
 cdd=function(t,'AgxwExecuteCddPresentInternal');assert cdd.index('Adapter->G17PrimaryWriteContract')<cdd.index('AgxwAdoptNoteCddTouchLocked')
 assert 'AgxwPrimaryCpuFinishAndReferenceLocked(Adapter, destination, status, ProducedView)'in cdd
 assert cdd.index('AgxwPrimaryCpuFinishAndReferenceLocked(')<cdd.index('AgxwMemoryUnlock(Adapter)')
 submit=function((D/'km/AppleAgxWddmSubmit.c').read_text(),'AgxwSubmitCddPresentPacket')
 assert 'if (!Adapter->G17PrimaryWriteContract)\n            referenced = AgxwReferenceDisplayAllocation' in submit
 assert 'cdd_copy_source, &destination_view)'in submit and 'execute_status = flip_status;'in submit
 assert 'AgxwSubmitG17Read64 : AgxwSubmitRead64' in submit
 (o/'flip-actual.h').write_text(function((D/'km/AppleAgxWddmDisplay.c').read_text(),'AgxwDisplayQueueFlipForBlt'))
 transfer=function(t,'AgxwMemoryPagingTransferLocked');assert transfer.index('Adapter->G17PrimaryWriteContract')<transfer.index('AgxwPagingTransferSideBegin(')
 transaction=function(t,'AgxwPrepareAllocationLeafTransactionLocked');assert transaction.index('if (plan->Action == AGXW_LEAF_TRANSACTION_REPLAY)')<transaction.index('AgxwLeafTransactionValidateOldBindingLocked(')
 copy=function(t,'AgxwMemoryCopyPrimaryIntoFallbackBackingLocked');assert copy.index('Adapter->G17PrimaryWriteContract')<copy.index('RtlCopyMemory')
 files=[src,D/'km/AppleAgxWddmSubmit.c',D/'km/AppleAgxWddmDisplay.c',H/'provision-flip.h',S/'integration/j813-unified-display/CDD-INTEGRATION-FAILURES.md',D/'km/AppleAgxWddmUnifiedRender.c',D/'core/agxw_dma_copy.c',D/'core/agxw_dma_copy.h',D/'core/agxw_profile.c',D/'core/agxw_profile.h',D/'core/agxw_contract.c',S/'drivers/AppleAgxWddm/core/agx_uat.c',S/'drivers/AppleAgxWddm/core/agx_uat.h',D/'km/AppleAgxWddm.h',D/'core/agxw_memory.h',D/'core/agxw_contract.h',H/'run.py',H/'run-provision.py',H/'provision-shim.h',H/'provision-e2e.c',H/'provision-copy.h',H/'PROVISIONING.md',S/'integration/j813-unified-display/PRIMARY-PROVISIONING-FAILURES.md']
 sources={str(x):sha(x)for x in files};cc='/usr/bin/clang';actual=subprocess.check_output(['xcrun','--find','clang'],text=True).strip()
 cmd=[cc,'-std=c11','-g','-O1','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-parameter','-Wno-multichar','-fsanitize=address,undefined','-I'+str(H),'-I'+str(o),'-I'+str(D/'core'),'-I'+str(S/'drivers/AppleAgxWddm/core'),str(H/'provision-e2e.c'),str(D/'core/agxw_dma_copy.c'),str(D/'core/agxw_profile.c'),str(D/'core/agxw_contract.c'),str(S/'drivers/AppleAgxWddm/core/agx_uat.c'),'-o',str(o/'e2e')]
 j=dict(schema=1,result='INCOMPLETE',sources=sources,generated_sha256=sha(g),argv=cmd,tools={cc:sha(cc),actual:sha(actual)},hardware_qualified=False,full_enabled=False,model=['Windows noncached chunk allocator and PFNs; interlocked/DeviceLock/bitmap primitives','Actual initializer, complete fallback provision/destruction, pool and CPU helpers, G17 VM source binding, atomic display handoff and strict blt flip queue; Windows reference/queue effects modeled','CreateAllocation and CDD refusal placement source-bound; whole Windows DDI and firmware not executed'])
 try:
  r=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(o/'build.log').write_bytes(r.stdout);assert not r.returncode,'build'
  r=subprocess.run([o/'e2e'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'));(o/'trace.log').write_bytes(r.stdout);assert not r.returncode,'workflow'
  j['checks']=sum(x.startswith(b'PASS ')for x in r.stdout.splitlines())
  original=g.read_text();j['mutants']=[]
  for name,needle,replacement,witness in [
   ('skip_dcp_transaction','Adapter->G17PrimaryWriteContract && allocation != NULL &&','FALSE && allocation != NULL &&','actual leaf admission refuses retained DCP allocation'),
   ('skip_cpu_retirement','!agxw_g17_job_retirement_proven(vm->Job)','FALSE','retained later owner slot also requires retirement'),
   ('skip_cpu_poison','else Allocation->PrimaryCpuWriteFailed = TRUE;','else Allocation->PrimaryCpuWriteFailed = FALSE;','partial CPU failure poisons exact allocation and releases CPU flag'),
   ('skip_lease_zero','RtlZeroMemory(Cpu[i], NTASI_AGX_BO_UAT_PAGE_SIZE);',';','reused surface bytes zero before new owner publication'),
   ('logical_vm_as_context','Bound->vm_id = context;','Bound->vm_id = Source->vm_id;','actual owner binds logicalVM2 to firmware context1 and exact retained TTBAT'),
   ('skip_atomic_display_ref','!AgxwReferenceDisplayAllocation(Adapter, Allocation, View)','FALSE','actual finish acquires temporary display lease while DeviceLock is held'),
   ('queue_accept_missing_ref','return Adapter->G17PrimaryWriteContract ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;','return STATUS_SUCCESS;','failed queue reference refuses and releases reserved slot')]:
   texts={'provision-actual.h':original,'flip-actual.h':(o/'flip-actual.h').read_text()}
   selected=[k for k,v in texts.items() if needle in v];assert len(selected)==1,name
   target=selected[0];assert texts[target].count(needle)==1,name
   texts[target]=texts[target].replace(needle,replacement)
   md=o/name;md.mkdir()
   for name_,text_ in texts.items():(md/name_).write_text(text_)
   mc=[('-I'+str(md))if x=='-I'+str(o)else str(md/'e2e')if x==str(o/'e2e')else x for x in cmd]
   r=subprocess.run(mc,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(md/'build.log').write_bytes(r.stdout);assert not r.returncode,name+' build'
   r=subprocess.run([md/'e2e'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'));(md/'trace.log').write_bytes(r.stdout)
   rejected=r.returncode!=0 and ('FAIL '+witness).encode()in r.stdout;j['mutants'].append(dict(name=name,rejected=rejected,exit=r.returncode,witness=witness));assert rejected,name+' survived'
  j['result']='PASS'
  assert all(sha(p)==h for p,h in sources.items()),'drift'
 except Exception as e:j['result']='FAIL';j['error']=str(e)
 j['artifacts']={str(p.relative_to(o)):sha(p)for p in o.rglob('*')if p.is_file()};(o/'result.json').write_text(json.dumps(j,indent=2)+'\n');print(j['result'],j.get('error'),j.get('checks'));return j['result']!='PASS'
if __name__=='__main__':sys.exit(main())
