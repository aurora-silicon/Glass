#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Existing unified integration: actual startup -> queue/POST ownership -> retained stop.
OS, GPU/DCP startup/retirement effects modeled; production sequencing/lifecycle/ASC
stop code compiled. No firmware or Windows claim. Create-only artifact directory.
"""
import argparse,hashlib,json,pathlib,re,subprocess,sys
R=pathlib.Path(__file__).resolve().parents[2];H=pathlib.Path(__file__).resolve().parent

sys.path.insert(0, str(H.parent))
import j813_boot_replay

def pin(p):
 b=p.read_bytes();return {'sha256':hashlib.sha256(b).hexdigest(),'bytes':len(b)}
def fn(t,n):
 for m in re.finditer(r'(?m)^(?![ \t])(?:static )?[A-Za-z_][^\n;#(]*\b'+n+r'\(',t):
  brace,semi=t.find('{',m.end()),t.find(';',m.end())
  if brace!=-1 and (semi==-1 or brace<semi):return t[m.start():t.index('\n}\n',m.start())+3]
 raise AssertionError(n)
def mac(t,n):
 m=re.search(r'(?m)^#define '+n+r'\b.*$',t);assert m,n
 return m.group(0)
def boot_stop_retained_inc(bt):
 return '\n'.join(j813_boot_replay.stop_retained(bt, fn, mac, cpu_constants=False)) + '\n'

def main():
 a=argparse.ArgumentParser();a.add_argument('--out',type=pathlib.Path,required=True);x=a.parse_args();o=x.out.resolve();o.mkdir(parents=True,exist_ok=False);(o/'cases').mkdir()
 c=R/'drivers/AppleAgxWddm/core';k=R/'drivers/AppleAgxWddm/km';inputs=[j813_boot_replay.SOURCE,k/'AppleAgxWddmUnifiedRender.c',k/'AppleAgxWddm.h',c/'agxw_kmd_wait.h',H/'transaction-e2e.c',H/'transaction-run.py',H/'START-STOP-FAILURES.md',k/'AppleAgxWddm.c',k/'AppleAgxWddmUnifiedGpu.c',c/'agxw_agx3_boot.c',c/'agxw_boot_common.h',c/'agxw_lifecycle.c',c/'agxw_lifecycle.h',c/'agxw_agx3_boot.h']
 before={str(p):pin(p) for p in inputs}
 # Source fact: in AgxwStartDevice the unified preflight runs, and returns on
 # refusal, before any once-per-boot marker claim. (Boot 157's same-boot
 # sequence itself is the power workflow's evidence, not this workflow's.)
 sd=fn((k/'AppleAgxWddm.c').read_text(),'AgxwStartDevice');pi=sd.index('AgxwUnifiedPreflight(');ri=sd.index('if (!NT_SUCCESS(unifiedStatus)) return unifiedStatus;')
 assert pi<ri<sd.index('AgxwClaimStartDeviceMarker('),'preflight refusal must precede the marker claim'
 ht=(k/'AppleAgxWddm.h').read_text();(o/'transaction-kmd.inc').write_text('\n'.join([fn(ht,n) for n in ['AgxwKmdWaitBegin','AgxwKmdWaitExpired','AgxwKmdWaitStep','AgxwKmdWaitDone']]+[fn((k/'AppleAgxWddm.c').read_text(),n) for n in ['AgxwUnifiedStartFailedAfterArm','AgxwG17BackendStart','AgxwStopUnified']]))
 (o/'transaction-platform.inc').write_text(fn((k/'AppleAgxWddmUnifiedGpu.c').read_text(),'AgxwG17SessionStopRetained'))
 # M4: the actual TDR handler choice and both TDR DDIs, each cut right after its
 # handler guard; the G14 remainder (AgxwTryFullGpuRestart, AgxwRestartAscCpuRetained,
 # the second firmware handoff) is replaced by a sentinel that records it was reached.
 mt=(k/'AppleAgxWddm.c').read_text();tdr=[fn(mt,'AgxwTdrUsesG17Handler')]
 dre=r'(?:const\s+)?(?:enum\s+)?\w+\s+\*?\s*(\w+)(?:\s*=\s*[^;]+)?'
 for ddi,flag in [('AgxwResetFromTimeout','FALSE'),('AgxwRestartFromTimeout','TRUE')]:
  body=fn(mt,ddi);guard='if (AgxwTdrUsesG17Handler(adapter))\n        return AgxwG17RenderTimeout(adapter, '+flag+');'
  at=body.index(guard);head=re.sub(r'/\*.*?\*/','',body[body.index('{')+1:at],flags=re.S)
  decls=[s.strip() for s in head.split(';') if s.strip()]
  assert all(re.fullmatch(dre,s,re.S) for s in decls),(ddi,'the guard must be the first statement')
  names=[re.fullmatch(dre,s,re.S).group(1) for s in decls]
  rest=body[at+len(guard):]
  if ddi=='AgxwRestartFromTimeout':assert 'AgxwTryFullGpuRestart(' in rest,'the G14 remainder is the ASC restart'
  tdr.append(body[:at+len(guard)]+'\n    '+' '.join('(void)%s;'%n for n in names if n!='adapter')+'\n    return AgxwG14RecoveryReached(adapter, "%s");\n}\n'%ddi)
 (o/'transaction-tdr.inc').write_text('\n'.join(tdr)+'\n')
 kc='\n'.join(q.read_text() for q in sorted(k.glob('*.c')))
 assert len(re.findall(r'\bAgxwTryFullGpuRestart\(',mt))==2 and len(re.findall(r'\bAgxwRestartAscCpuRetained\(',kc))==2,'ASC restart reachable only through AgxwRestartFromTimeout'
 rt=fn((k/'AppleAgxWddmUnifiedRender.c').read_text(),'AgxwG17RenderTimeout');assert not re.search(r'\bAgxw\w*(?:Asc|Firmware|Restart)\w*\(',rt),'the G17 timeout handler touches no ASC or firmware'
 bt=(c/'agxw_agx3_boot.c').read_text();(o/'transaction-boot.inc').write_text(boot_stop_retained_inc(bt))
 cc=pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').resolve();before[str(cc)]=pin(cc)
 cmd=[str(cc),'-std=c17','-Wall','-Wextra','-Werror','-Wno-unused-function','-fsanitize=address,undefined','-g','-I'+str(c),'-I'+str(o),'-I'+str(R/'drivers/AppleAgxWddm/core'),'-MMD','-MF',str(o/'dependencies.d'),'-o',str(o/'workflow'),str(H/'transaction-e2e.c'),str(c/'agxw_lifecycle.c')]
 for name,argv in [('build',cmd),('workflow',[str(o/'workflow'),str(o/'cases')])]:
  p=subprocess.run(argv,capture_output=True,text=True);(o/(name+'.log')).write_text(p.stdout+p.stderr);assert p.returncode==0,(name,p.stderr[-2000:])
 result=json.loads((o/'workflow.log').read_text());assert result['result']=='PASS'
 # COUNTER-RATE-FAILURES.md: the default run models the J813's 1 GHz counter; this one 24 MHz.
 import os;(o/'cases-24mhz').mkdir();env=dict(os.environ,J813_MODEL_TICKS_PER_US='24')
 p=subprocess.run([str(o/'workflow'),str(o/'cases-24mhz')],capture_output=True,text=True,env=env);(o/'workflow-24mhz.log').write_text(p.stdout+p.stderr)
 assert p.returncode==0 and json.loads(p.stdout)['result']=='PASS',('24 MHz run',p.stderr[-1500:])
 result['counter_rates_ticks_per_us']=[1000,24]
 # Three concrete omission regressions; each compiles the same actual bodies
 # and must fail the full startup/POST/retained-stop workflow above.
 mutants=[]
 for name,file,old,new,witness in [
  ('skip-caps','transaction-kmd.inc','status = AgxwStartDisplayFlip(adapter);','status = STATUS_SUCCESS;','partial startup never publishes'),
  ('skip-queue-proof','transaction-kmd.inc','ready = AgxwG17RenderCpuAccessReadyLocked(Adapter);','ready = TRUE;','pending queue keeps service alive'),
  ('tdr-guard-removed','transaction-tdr.inc','(AgxwIsUnifiedOwner(Adapter) || Adapter->J813UnifiedArmConsumed ||\n            Adapter->J813UnifiedResourcesReady)','FALSE','M4 TDR'),
  ('skip-asc-readback','transaction-boot.inc','if ((control & 0x30u) == 0u && (status & 0x23u) == 0x22u)','if ((control & 0x30u) == 0u && (status & 0u) == 0u)','bad ASC readback retains')]:
  d=o/name;d.mkdir();(d/'cases').mkdir()
  for inc in o.glob('transaction-*.inc'):(d/inc.name).write_bytes(inc.read_bytes())
  text=(d/file).read_text();assert text.count(old)==1; (d/file).write_text(text.replace(old,new,1))
  argv=[v.replace(str(o/'workflow'),str(d/'workflow')).replace('-I'+str(o),'-I'+str(d)).replace(str(o/'dependencies.d'),str(d/'dependencies.d')) for v in cmd]
  p=subprocess.run(argv,capture_output=True,text=True);(d/'build.log').write_text(p.stdout+p.stderr);assert p.returncode==0,(name,p.stderr)
  p=subprocess.run([str(d/'workflow'),str(d/'cases')],capture_output=True,text=True);(d/'workflow.log').write_text(p.stdout+p.stderr);assert p.returncode!=0 and witness in p.stderr,name
  mutants.append({'name':name,'exit':p.returncode,'witness':witness})
 for dep in (o/'dependencies.d').read_text().replace(chr(92)+chr(10),' ').split()[1:]:
  p=pathlib.Path(dep)
  if p.is_file() and not p.is_relative_to(o):before[str(p.resolve())]=pin(p)
 result['mutants']=mutants
 assert all(pin(pathlib.Path(p))==v for p,v in before.items())
 result.update(command=cmd,inputs=before,cases=len(list((o/'cases').glob('*.json'))),hardware_qualified=False,full_enabled=False,limits=['Windows and firmware startup/queue/DCP effects modeled; actual KMD transaction, lifecycle and ASC stop/readback compiled.','Lower actual queue retirement and DCP/DART workflows are separate existing artifacts; this integration does not replace them.'],artifacts={str(p.relative_to(o)):pin(p) for p in o.rglob('*') if p.is_file()})
 (o/'result.json').write_text(json.dumps(result,indent=2)+'\n');print(json.dumps({k:result[k] for k in ['result','checks','cases','hardware_qualified','full_enabled']}))
if __name__=='__main__':main()
