#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Extract actual claim/remove workflow; OS cleanup modeled, never hardware."""
import argparse, hashlib, json, pathlib, re, subprocess
R=pathlib.Path(__file__).resolve().parents[2]
H=pathlib.Path(__file__).resolve().parent
def digest(p):
 b=p.read_bytes();return {'bytes':len(b),'sha256':hashlib.sha256(b).hexdigest()}
def function(s,name):
 m=re.search(r'(?m)^(?:static )?(?:NTSTATUS|VOID|int) '+re.escape(name)+r'\(',s)
 assert m,name
 return s[m.start():s.index('\n}',m.start())+3]
def main():
 p=argparse.ArgumentParser();p.add_argument('--out',type=pathlib.Path,required=True);p.add_argument('--expect-baseline-failure',action='store_true');a=p.parse_args()
 out=a.out.resolve();out.mkdir(parents=True,exist_ok=False)
 source=R/'common/display/AppleDisplay.c';s=source.read_text()
 core=R/'common/display/AppleDisplayDirectCore.c';c=core.read_text()
 start=c.index('static const struct asi_direct_range j813_windows');ranges=c[start:c.index('\n};',start)+3]
 start=s.index('static PAPPLE_DISPLAY_DEVICE AppleDisplayDirectEmbeddedDevice;');end=s.index('\n#else',start)
 block=s[start:end]
 have='AppleDisplayDirectEmbeddedEnter(' in block
 text=ranges+'\n'+function(c,'asi_direct_resources_validate')+'\n'+block+'\n'
 text+=function(s,'AppleDisplayLibrarySetDirectResourceInventory')+'\n'+function(s,'AppleDisplayRemoveDeviceCommon')
 (out/'actual.inc').write_text(text)
 compiler=pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').resolve()
 cmd=[str(compiler),'-std=c17','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-variable','-fsanitize=address,undefined','-g','-DHAS_LIFECYCLE='+str(int(have)),'-I'+str(out),'-I'+str(core.parent),str(H/'e2e.c'),'-o',str(out/'e2e')]
 r=subprocess.run(cmd,capture_output=True,text=True);(out/'build.log').write_text(r.stdout+r.stderr);assert r.returncode==0,r.stderr
 r=subprocess.run([str(out/'e2e')],capture_output=True,text=True);(out/'run.log').write_text(r.stdout+r.stderr)
 if a.expect_baseline_failure:
  assert not have and r.returncode==1 and 'AppleDisplayDirectEmbeddedDevice==NULL' in r.stderr,r.stderr
 else:
  assert have and r.returncode==0,r.stderr
  startbody=function(s,'AppleDisplayStartDevice')
  assert startbody.index('AppleDisplayDirectEmbeddedEnter(Device)')<startbody.index('AppleDisplayDirectPlatformProbeInventoryStart(')
 inputs={str(x):digest(x) for x in [source,core,core.with_suffix('.h'),compiler,*sorted(H.glob('*'))] if x.is_file()}
 result={'result':'BASELINE_FAILURE_REPRODUCED' if a.expect_baseline_failure else 'PASS','hardware_qualified':False,'command':cmd,'returncode':r.returncode,'workflow':None if r.returncode else json.loads(r.stdout),'inputs':inputs,'artifacts':{str(x.relative_to(out)):digest(x) for x in out.iterdir() if x.is_file()},'limits':['Actual setter/resource validator/remove body; Windows cleanup boundaries modeled.','No firmware retirement, Windows run or post-entry cleanup completion.']}
 (out/'result.json').write_text(json.dumps(result,indent=2)+'\n');print(json.dumps({k:result[k] for k in ['result','returncode','workflow']}))
if __name__=='__main__':main()
