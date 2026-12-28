#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source-bound primary reopen/import/map/destroy lifecycle; OS and backend effects are modeled."""
from pathlib import Path
import argparse,hashlib,importlib.util,json,os,re,shutil,subprocess,sys
sys.dont_write_bytecode=True
H=Path(__file__).resolve().parent;R=H.parents[1]
spec=importlib.util.spec_from_file_location('query_source_extract',R/'integration/agx-wddm-query-allocation/run.py');extract=importlib.util.module_from_spec(spec);spec.loader.exec_module(extract)
def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def function(s,name):
 pattern=r'(?m)^(?:static )?(?:void(?: APIENTRY)?|BOOL|HRESULT|DXGI_FORMAT|struct agx_bo \*)[ \t\n]+'+re.escape(name)+r'\([^;{]*\)\n\{'
 matches=list(re.finditer(pattern,s));assert len(matches)==1,(name,len(matches))
 start=matches[0].start();brace=s.index('{',start);depth=1;end=brace+1
 while depth:depth+=(s[end]=='{')-(s[end]=='}');end+=1
 return s[start:end]+'\n'
def main():
 ap=argparse.ArgumentParser();ap.add_argument('--mesa',type=Path,required=True);ap.add_argument('--out',type=Path,required=True);a=ap.parse_args();M=a.mesa.resolve();L=M/'src/aurora/lib';out=a.out.resolve();out.mkdir(parents=True,exist_ok=False)
 U=R/'umd/compat/tritonResource.c';K=R/'drivers/AppleAgxWddm/core';s=U.read_text();ms=(L/'agx_device_d3dkmt.c').read_text();bo=(L/'agx_bo.h').read_text();f=function
 files=[U,L/'agx_device_d3dkmt.c',L/'agx_d3dkmt_core.c',L/'agx_d3dkmt_core.h',L/'agx_d3dkmt.h',L/'agx_bo.h',K/'agxw_contract.c',K/'agxw_contract.h',R/'integration/agx-wddm-query-allocation/run.py',R/'gpu/dxvk-port/patches/0005-umd-linear-scanout-import.patch',H/'FAILURE-MODEL.md',H/'STANDARD-FAILURE-MODEL.md',H/'shim.h',H/'model.h',H/'e2e.c',H/'run.py'];pins={str(p):sha(p)for p in files}
 prelude=re.search(r'(?m)^#define TRITON_STD_DESC_DXGI_TAG .*$',s)[0]+'\n'+s[s.index('typedef uint64_t TRITON_VK_IMAGE;'):s.index('SIZE_T APIENTRY')];enum=bo[bo.index('enum agx_bo_flags {'):bo.index('\n};',bo.index('enum agx_bo_flags {'))+3]
 names=['tritonD3dToDxgiFormat','tritonBuildSharedMetadata','tritonLinearPrimaryOpenShape','tritonAllocateDirectScanout','tritonOpenLocalAllocationTexture','tritonResourceHoldDevice','tritonResourceReleaseDevice','tritonDeallocateRuntimeResource','tritonDestroyResource','tritonOpenResourceNow'];mesa_names=['d3dkmt_destroy_record_ex','d3dkmt_destroy_record','agx_d3dkmt_bo_import_local','d3dkmt_bo_free','d3dkmt_bo_mmap']
 body='#include "shim.h"\n'+prelude+enum+'\n#include "model.h"\n'+''.join(f(ms,n)for n in mesa_names)+''.join(f(s,n)for n in names)+'\n#include "e2e.c"\n'
 baseline=subprocess.check_output(['git','show','f5624eca48981f96dc070a53fdc354d472d1bc85:umd/compat/tritonResource.c'],cwd=R,text=True);red=body.replace(f(s,'tritonOpenResourceNow'),f(baseline,'tritonOpenResource').replace('tritonOpenResource(', 'tritonOpenResourceNow('))
 previous_standard=subprocess.check_output(['git','show','ce611b1a330d516dd0b8ac8f4809dfdca1f7ee40:umd/compat/tritonResource.c'],cwd=R,text=True)
 old_shape=f(previous_standard,'tritonDirectScanoutOpenShape').replace('tritonDirectScanoutOpenShape','tritonLinearPrimaryOpenShape')
 standard_red=body.replace(f(s,'tritonLinearPrimaryOpenShape'),old_shape)
 variants=[('predecessor',red,False,'linear role'),('pre-standard',standard_red,False,'actual OpenResource'),('fixed',body,True,'RESULT PASS')]
 changes=[('omit-open-close','r->OwnsKmResource || r->DeallocateByRuntimeResource','r->OwnsKmResource','open reference released'),('omit-linear','desc.MiscFlags |= TRITON_D3D11_MISC_LINEAR_EXPORT;','(void)0;','linear role'),('omit-pitch','layout.rowPitch != primary_row ||','/* mutated */','actual OpenResource'),('omit-map-refusal','record.cpu_mapping_forbidden) {','false) {','validated NO_CPU_MAP'),('omit-failed-import-release','else if (texture != NULL)\n        ID3D11Texture2D_Release(texture);','/* mutated */','refusal retains')]
 for name,old,new,why in changes:
  assert body.count(old)==1,(name,body.count(old));variants.append((name,body.replace(old,new),False,why))
 cc=Path(shutil.which(os.environ.get('CC','clang'))).resolve();result={'scope':'actual Triton DDI/AllocateCb/import/lifetime bodies and actual Mesa borrowed-import/pool/mmap/free; runtime/COM/backend layout/OS effects modeled; no Windows/GPU/scanout execution','hardware_accessed':False,'source_pins':pins,'compiler':{'path':str(cc),'sha256':sha(cc)},'cases':[]}
 for name,text,success,why in variants:
  p=out/name;p.mkdir();src=p/'workflow.c';src.write_text(text);exe=p/'workflow'
  cmd=[str(cc),'-std=c11','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-const-variable','-g','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(H),'-I',str(K),'-I',str(L),str(src),str(K/'agxw_contract.c'),str(L/'agx_d3dkmt_core.c'),'-o',str(exe)]
  b=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True);(p/'build.log').write_text(b.stdout)
  if b.returncode:raise RuntimeError('compile failed '+str(p/'build.log'))
  rr=subprocess.run([str(exe)],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True);(p/'run.log').write_text(rr.stdout);passed=(rr.returncode==0)if success else(rr.returncode!=0 and why in rr.stdout)
  result['cases'].append({'case':name,'passed':passed,'returncode':rr.returncode,'checks':sum(x.startswith('PASS ')for x in rr.stdout.splitlines()),'expectation':'success'if success else'targeted lifecycle refusal','argv':cmd})
 assert pins=={str(p):sha(p)for p in files},'source changed'
 result['result']='PASS'if all(x['passed']for x in result['cases'])else'FAIL';result['artifacts']={str(p.relative_to(out)):sha(p)for p in out.rglob('*')if p.is_file()};(out/'result.json').write_text(json.dumps(result,indent=2)+'\n');print(result['result'],[(x['case'],x['passed'],x['checks'])for x in result['cases']]);return result['result']!='PASS'
if __name__=='__main__':raise SystemExit(main())
