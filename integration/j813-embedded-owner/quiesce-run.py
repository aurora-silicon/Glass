#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import hashlib,json,pathlib,re,subprocess,sys,importlib.util
R=pathlib.Path(__file__).resolve().parents[2];H=pathlib.Path(__file__).resolve().parent;D=R/'common/display'
def pin(p):
 b=p.read_bytes();return {'bytes':len(b),'sha256':hashlib.sha256(b).hexdigest()}
def main():
 out=pathlib.Path(sys.argv[1]).resolve();out.mkdir(parents=True,exist_ok=False);(out/'replay').mkdir()
 src=(D/'tests/run-host-tests.sh').read_text().split('j813_session_sources="',1)[1].split('"',1)[0].replace('$root',str(D)).split()[:-1]
 spec=importlib.util.spec_from_file_location('owning_extract',R/'integration/j813-primary-scanout/verify.py');v=importlib.util.module_from_spec(spec);spec.loader.exec_module(v)
 platform=D/'AppleDisplayDirectSessionPlatform.c';names=['J813sLock','J813sUnlock','J813sDeliver','AppleDisplayDirectOwnerQuiesce','AppleDisplayDirectOwnerTryStop','AppleDisplayDirectScanoutCaps']
 display=R/'drivers/AppleAgxWddm/km/AppleAgxWddmDisplay.c';dt=display.read_text()
 start=dt.index('static BOOLEAN AgxwDisplayCapsMatchBackend(');end=dt.index('\n}\n',start)+3
 (out/'scanout-consumer.inc').write_text(dt[start:end])
 # Owning startup must use the admitted backend instead of the unrelated G14
 # takeover flag, and keep nominal timing separate from exact retirement.
 assert 'if (!j813 && !Adapter->Display.DcpTakeoverActive)' in dt
 assert 'AgxwDisplayCapsMatchBackend(&Adapter->DisplayScanoutCaps, j813,' in dt
 assert 'if (AgxwIsUnifiedOwner(adapter))\n        return STATUS_NOT_SUPPORTED;' in dt
 limits='\n'.join(re.findall(r'(?m)^#define J813S_QUIESCE_\w+ .*$',platform.read_text()))+'\n'
 (out/'quiesce-platform.inc').write_text(limits+'\n\n'.join(v.extract(platform.read_text(),n) for n in names)+'\n')
 cc=pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').resolve()
 cmd=[str(cc),'-std=c11','-Wall','-Wextra','-Werror','-Wconversion','-fsanitize=address,undefined','-g','-I'+str(D/'tests'),'-I'+str(out),*src,str(H/'quiesce-e2e.c'),'-o',str(out/'e2e')]
 inputs={str(p):pin(p) for p in [cc,*map(pathlib.Path,src),D/'tests/AppleDisplayDirectSessionCoreTests.c',D/'tests/run-host-tests.sh',*D.glob('*.h'),*H.glob('quiesce-*'),H/'QUIESCE-FAILURE-MODEL.md'] if p.is_file()}
 inputs.update({str(p):pin(p) for p in [platform,display,R/'integration/j813-primary-scanout/verify.py',R/'integration/j813-unified-display/PRIMARY-ADMISSION-FAILURES.md']})
 a=subprocess.run(cmd,capture_output=True,text=True);(out/'build.log').write_text(a.stdout+a.stderr);assert a.returncode==0,a.stderr
 b=subprocess.run([str(out/'e2e'),str(out/'replay')],capture_output=True,text=True);(out/'run.log').write_text(b.stdout+b.stderr);assert b.returncode==0,b.stderr
 cases=[json.loads(p.read_text()) for p in sorted((out/'replay').glob('j813-quiesce-*.result.json'))];assert len(cases)==11
 assert all(pin(pathlib.Path(p))==v for p,v in inputs.items())
 result={'result':'PASS','cases':cases,'command':cmd,'inputs':inputs,'artifacts':{str(p.relative_to(out)):pin(p) for p in out.rglob('*') if p.is_file()},'limits':['Actual DCP/DART workflow; firmware/GPU lease/OS effects modeled, not hardware.']}
 (out/'result.json').write_text(json.dumps(result,indent=2)+'\n');print(json.dumps({'result':'PASS','cases':len(cases)}))
if __name__=='__main__':main()
