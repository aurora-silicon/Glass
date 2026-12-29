#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Actual producer/contract/lease/miniport bodies; modeled OS and firmware I/O."""
import argparse, hashlib, json, os, re, subprocess, sys
from pathlib import Path
H=Path(__file__).resolve().parent; S=H.parents[1]; D=S/'drivers/AppleAgxWddm'
def sha(p): return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def function(text,name):
    hit=list(re.finditer(r'(?m)^(?![ \t])(?:static\s+)?(?:inline\s+)?[^\n;{}]+\b'+name+r'\s*\(',text))
    # Also include split return type / function-name style in Mesa; call-site
    # matches above must not hide the actual definition.
    hit+=list(re.finditer(r'(?m)^'+name+r'\s*\(',text))
    starts=[]
    for m in hit:
        brace=text.find('{',m.end()); semi=text.find(';',m.end())
        if semi>=0 and semi<brace:continue
        start=m.start()
        if text[start:start+len(name)]==name:
            start=text.rfind('\n',0,start-1)+1
            if text[start:m.start()].strip() in ['void','bool']:
                prior=text.rfind('\n',0,start-1)+1
                if text[prior:start].strip() in ['static inline','static']:start=prior
        depth=0
        for tok in re.finditer(r'/\*[\s\S]*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\x27(?:\\.|[^\x27\\])*\x27|[{}]',text[brace:]):
            t=tok.group()
            if t=='{':depth+=1
            elif t=='}':
                depth-=1
                if depth==0:starts.append(text[start:brace+tok.end()]);break
    assert len(starts)==1,(name,len(starts));return starts[0]
def main():
    p=argparse.ArgumentParser();p.add_argument('--mesa',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args()
    out=a.out.resolve();out.mkdir(parents=True,exist_ok=False);M=a.mesa.resolve()
    memory=(D/'km/AppleAgxWddmMemory.c').read_text();render=(D/'km/AppleAgxWddmUnifiedRender.c').read_text()
    cb=(M/'src/asahi/vulkan/hk_cmd_buffer.c').read_text();ch=(M/'src/asahi/vulkan/hk_cmd_buffer.h').read_text()
    source_files=[D/'km/AppleAgxWddmMemory.c',D/'km/AppleAgxWddmUnifiedRender.c',D/'km/AppleAgxWddmSubmit.c',D/'km/AppleAgxWddm.h',D/'core/agxw_contract.c',D/'core/agxw_contract.h',D/'core/agxw_profile.c',D/'core/agxw_profile.h',D/'core/agxw_agx3_job.c',D/'core/agxw_agx3_job.h']+[M/'src/asahi/vulkan'/n for n in ['hk_cmd_buffer.c','hk_cmd_buffer.h','hk_cmd_draw.c','hk_cmd_dispatch.c','hk_cmd_meta.c','hk_cmd_clear.c','hk_queue.c','hk_image.h']]+[M/'src/asahi/lib/agx_primary_write.h',M/'src/asahi/lib/agx_device_d3dkmt.c',H/'run.py',H/'shim.h',H/'e2e.c',S/'integration/j813-unified-display/PRIMARY-OWNERSHIP-FAILURES.md']
    source_files += [H/'README.md',M/'include/vulkan/vulkan_core.h',M/'include/vulkan/vk_platform.h',S/'drivers/AppleAgxWddm/core/agx_uat.c',S/'drivers/AppleAgxWddm/core/agx_uat.h']
    sources={str(x):sha(x) for x in source_files}
    # Placement is part of this actual-body workflow, not merely a helper test.
    dispatch=(M/'src/asahi/vulkan/hk_cmd_dispatch.c').read_text()
    for n in ['hk_dispatch_precomp_m5','hk_dispatch_m5_native']:
        f=function(dispatch,n);assert f.count('hk_primary_note_compute(cmd, cs);')==1 and f.index('cs = hk_m5_dispatch_stream')<f.index('hk_primary_note_compute')
    draw=function((M/'src/asahi/vulkan/hk_cmd_draw.c').read_text(),'hk_m5_note_render_resources');assert 'hk_primary_note_render(cmd, cs);'in draw
    queue=(M/'src/asahi/vulkan/hk_queue.c').read_text();assert 'if (dev->dev.primary_write_contract) return 1;'in queue and 'writes ? &writes[chunk_index] : NULL'in queue
    acquire=memory[memory.index('struct _AGXW_PRIMARY_WRITE_SET {'):memory.index('static BOOLEAN AgxwMemoryPagingVirtualRangeIsUser(')]
    low=['AgxwValidateSubmissionShadowReferenceLocked','AgxwReferenceAllocationShadowPhysicalForSubmissionCachedLocked','AgxwReferenceAllocationShadowPhysicalForSubmissionLocked','AgxwDereferenceAllocationShadowForSubmissionLocked','AgxwValidateAllocationShadowReferenceForSubmissionLocked']
    pieces=['#include "shim.h"']+[function(memory,n) for n in low]+[acquire,function(memory,'AgxwPrimaryDisplayReadyLocked')]
    pieces += [function((M/'src/asahi/vulkan/hk_image.h').read_text(),'hk_primary_image_ambiguous'),function(ch,'hk_sync_xfer_begin_dst'),function(ch,'hk_sync_xfer_end'),function(ch,'hk_primary_note_compute'),function(cb,'hk_cs_capture_fragment_attachments'),function(cb,'hk_primary_note_render')]
    pieces += [function(render,n) for n in ['AgxwG17rDropOutstanding','AgxwG17rLose','AgxwG17rPublish','AgxwG17rServiceSlotLocked']]
    winsys=(M/'src/asahi/lib/agx_device_d3dkmt.c').read_text();start=winsys.index('   if (dev->primary_write_contract) {',winsys.index('priv_size = (uint32_t)sizeof(*priv)'))
    block=winsys[start:winsys.index('\n   if (agxw_submit_private_validate_layout(',start)]
    pieces.append('static uint32_t serialize(struct agx_primary_write_set *primary, void *buffer) { struct agxw_submit_private_v3 *priv=buffer; struct agxw_submit_read_range *read_ranges=(void *)(priv+1); uint32_t priv_size=sizeof(*priv)+priv->read_range_count*sizeof(*read_ranges); struct {bool primary_write_contract;} obj={true}, *dev=&obj;\n'+block+'\nreturn priv_size; }')
    generated=out/'actual.h';generated.write_text('\n\n'.join(pieces)+'\n')
    cc='/usr/bin/clang';core=[D/'core/agxw_contract.c',D/'core/agxw_profile.c',S/'drivers/AppleAgxWddm/core/agx_uat.c']
    cmd=[cc,'-std=c11','-g','-O1','-Wall','-Wextra','-Wno-unused-parameter','-Wno-unused-function','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=undefined','-I'+str(H),'-I'+str(out),'-I'+str(D/'core'),'-I'+str(M/'src/asahi/lib'),'-I'+str(M/'include'),'-I'+str(S/'drivers/AppleAgxWddm/core'),str(H/'e2e.c'),*[str(x)for x in core],'-o',str(out/'e2e')]
    result=dict(schema=1,result='INCOMPLETE',sources=sources,generated_sha256=sha(generated),argv=cmd,hardware_qualified=False,model=['OS pool/interlocked/physical ledger and mapped VA effects','firmware submit/retirement inputs; real miniport publication/service bodies','DCP reference acquisition/retirement effect after real display admission predicate'],limits=['Primary provisioning and FULL start remain closed','actual NIR/firmware execution, Windows paging/DDI and physical scanout pending'])
    real_cc=Path(subprocess.check_output(['xcrun','--find','clang'],text=True).strip())
    result['tools']={str(Path(cc)):sha(cc),str(real_cc):sha(real_cc)}
    (out/'compiler.txt').write_bytes(subprocess.check_output([cc,'--version']))
    result['tool_scope']='Invoked compiler and selected implementation; host macOS SDK/runtime nonhermetic'
    try:
        r=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(out/'build.log').write_bytes(r.stdout);assert r.returncode==0,'build'
        r=subprocess.run([str(out/'e2e')],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'));(out/'trace.log').write_bytes(r.stdout);assert r.returncode==0,'workflow'
        result['checks']=len([x for x in r.stdout.splitlines()if x.startswith(b'PASS ')]);result['result']='PASS'
        original=generated.read_text()
        mutations=[
          ('ignore_dcp_lease','InterlockedCompareExchange(&allocation->DisplayReferenceCount, 0, 0) != 0 ||\n                  InterlockedCompareExchange(&record->DisplayReferenceCount, 0, 0) != 0','FALSE','DCP lease refuses new writer'),
          ('accept_idle_retirement','result != AGXW_G17_JOB_SERVICE_RETIRED || tag != vm->InflightFence ||','FALSE ||','IDLE is not successful primary retirement'),
          ('ignore_backing_generation','record->Lookup.Generation != Reference->Generation','FALSE','stale backing completion'),
          ('unknown_dispatch_complete','cs->primary_writes.incomplete = true;\n      return;','return;','unknown dispatch stays incomplete'),
        ]
        result['mutations']=[]
        for name,needle,replacement,witness in mutations:
            assert original.count(needle)==1,(name,'exact mutation')
            md=out/name;md.mkdir();(md/'actual.h').write_text(original.replace(needle,replacement))
            mc=[('-I'+str(md)) if x=='-I'+str(out) else str(md/'e2e') if x==str(out/'e2e') else x for x in cmd]
            r=subprocess.run(mc,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(md/'build.log').write_bytes(r.stdout);assert r.returncode==0,name+' mutation build'
            r=subprocess.run([str(md/'e2e')],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'));(md/'trace.log').write_bytes(r.stdout)
            rejected=r.returncode!=0 and ('FAIL '+witness).encode()in r.stdout
            result['mutations'].append(dict(name=name,rejected=rejected,exit_code=r.returncode,witness=witness));assert rejected,name+' survived'
        assert all(sha(p)==h for p,h in sources.items()),'source drift'
    except Exception as e:result['result']='FAIL';result['error']=str(e)
    result['artifacts']={str(p.relative_to(out)):sha(p)for p in out.rglob('*')if p.is_file()};(out/'result.json').write_text(json.dumps(result,indent=2)+'\n');print(result['result'],result.get('error'),result.get('checks'));return result['result']!='PASS'
if __name__=='__main__':sys.exit(main())
