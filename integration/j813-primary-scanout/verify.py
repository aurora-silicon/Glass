#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Actual J813 session/DCP E2E, actual platform drain, targeted mutants.
No hardware, source mutation, downloads or driver installation. Outputs are
create-only; failures preserve all generated files and child logs.
"""
import argparse, hashlib, json, os, re, shlex, shutil, subprocess, sys
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
D = ROOT / 'common/display'
HERE = Path(__file__).resolve().parent

def digest(p):
    p=Path(p); b=p.read_bytes()
    return {'bytes':len(b),'sha256':hashlib.sha256(b).hexdigest()}
def save(p,v): p.write_text(json.dumps(v,indent=2,sort_keys=True)+'\n')
def run(argv,folder,name,env=None):
    r=subprocess.run(list(map(str,argv)),cwd=ROOT,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
    (folder/(name+'.log')).write_bytes(r.stdout)
    save(folder/(name+'.command.json'),{'argv':list(map(str,argv)),'exit_code':r.returncode})
    return r

def extract(text,name):
    # Strip comments/strings without moving byte offsets; locate whole body.
    scrub=re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
                 lambda m:' '*len(m[0]),text,flags=re.S)
    m=re.search(r'(?m)^(?:static )?(?:VOID|NTSTATUS) '+name+r'\(',scrub)
    assert m,name
    start=m.start(); opening=scrub.index('{',m.end()); depth=1; end=opening+1
    while depth:
        depth += (scrub[end]=='{')-(scrub[end]=='}');end+=1
    return text[start:end]

def main():
    ap=argparse.ArgumentParser();ap.add_argument('--out',type=Path,required=True)
    ap.add_argument('--native',action='store_true');ap.add_argument('--mutations',action='store_true')
    args=ap.parse_args();out=args.out.resolve();out.mkdir(parents=True,exist_ok=False)
    compiler=Path(shutil.which('clang')).resolve(strict=True)
    src=((D/'tests/run-host-tests.sh').read_text().split('j813_session_sources="',1)[1]
         .split('"',1)[0].replace('$root',str(D)).split())
    flags=['-g','-std=c11','-Wall','-Wextra','-Wpedantic','-Wconversion','-Werror','-fsanitize=address,undefined']
    # Actual selected compile includes, not all repository files/toolchains.
    deps=run([compiler,'-MM',*src],out,'dependencies');assert deps.returncode==0
    paths=set(src+[str(HERE/'verify.py'),str(HERE/'callback-e2e.c'),str(D/'tests/run-host-tests.sh'),str(D/'AppleDisplayDirectSessionPlatform.c')])
    for line in deps.stdout.decode().replace('\\\n',' ').splitlines():
        paths.update(shlex.split(line.split(':',1)[1]))
    before={str(Path(p).resolve()):digest(p) for p in sorted(paths)}
    save(out/'source-inputs.json',before)
    save(out/'tools.json',{'compiler':{'path':str(compiler),**digest(compiler)},
        'python':{'path':sys.executable,**digest(sys.executable)},'scope':'selected executables; native dependency receipts are separate'})
    replay=out/'replay';replay.mkdir()
    assert run([compiler,*flags,*src,'-o',out/'session'],out,'compile').returncode==0
    r=run([out/'session',replay],out,'session');assert r.returncode==0,'session replay failed'
    ownership=[json.loads(p.read_text()) for p in sorted(replay.glob('*.ownership.json'))]
    assert len(ownership)==9
    assert all(x['panel_bytes']==17039360 and x['pages_per_surface']==1040 for x in ownership)
    assert ownership[5]['retained_current'] and ownership[6]['retained_current']
    assert all(x['physical_qualified'] is False for x in ownership)
    # Preserve older client protocol and ABI compatibility checks with unique coverage.
    for name,inputs in [('h17g-client',[ROOT/'common/dcp/AppleDcpIomfbV26ClientCore.c',ROOT/'common/dcp/tests/AppleDcpIomfbV26ClientCoreTests.c']),('interface-abi',[D/'tests/AppleDisplayGpuInterfaceTests.c'])]:
        before.update({str(p):digest(p) for p in inputs})
        assert run([compiler,*flags,*inputs,'-o',out/name],out,name+'-compile').returncode==0
        assert run([out/name],out,name).returncode==0
    platform=(D/'AppleDisplayDirectSessionPlatform.c').read_text()
    names=['J813sLock','J813sUnlock','J813sDeliver','AppleDisplayDirectScanoutRegister']
    (out/'platform-bodies.inc').write_text('\n\n'.join(extract(platform,n) for n in names)+'\n')
    assert run([compiler,*flags,'-pthread','-I'+str(D),'-I'+str(out),*src[:-1],HERE/'callback-e2e.c','-o',out/'callback'],out,'callback-compile').returncode==0
    r=run([out/'callback'],out,'callback');assert r.returncode==0
    callback=json.loads(r.stdout)
    mutations=[]
    if args.mutations:
        original=(D/'AppleDisplayDirectScanoutCore.c').read_text()
        cases=[('unknown-completion-retires', 'id != b->pending_id ||','0 ||'),
               ('swap-id-published-too-late','    *b->published_id = id;','    /* publication omitted */'),
               ('failed-map-loses-ownership','    *token = f->token;','    *token = status == 0 ? f->token : 0;'),
               ('reused-firmware-id-accepted','id <= b->last_id ||','id == b->last_id ||')]
        for name,old,new in cases:
            assert original.count(old)==1,name
            folder=out/('mutation-'+name);folder.mkdir();(folder/'replay').mkdir()
            path=folder/'AppleDisplayDirectScanoutCore.c';path.write_text(original.replace(old,new))
            ms=[str(path) if p==str(D/'AppleDisplayDirectScanoutCore.c') else p for p in src]
            assert run([compiler,*flags,'-I'+str(D),*ms,'-o',folder/'session'],folder,'compile').returncode==0
            r=run([folder/'session',folder/'replay'],folder,'session')
            assert r.returncode!=0,'mutant survived: '+name
            mutations.append({'name':name,'exit_code':r.returncode,'caught':True})
    native=None
    if args.native:
        native=native_build(out)
    assert all(digest(p)==h for p,h in before.items()),'source changed during verification'
    save(out/'source-inputs.json',before)
    result={'result':'PASS','source_commit':subprocess.check_output(['git','rev-parse','HEAD'],cwd=ROOT,text=True).strip(),
       'source_dirty':bool(subprocess.check_output(['git','status','--porcelain'],cwd=ROOT)),
       'primary_cases':ownership,'callback':callback,'mutations':mutations,'native':native,
       'hardware_qualified':False,'gpu_lease':'caller contract modeled, not authenticated by v3',
       'source_inputs':digest(out/'source-inputs.json'),'tools':digest(out/'tools.json')}
    save(out/'summary.json',result)
    save(out/'manifest.json',{'files':{str(p.relative_to(out)):digest(p) for p in sorted(out.rglob('*')) if p.is_file() and p.name!='manifest.json'}})
    print(json.dumps({'result':'PASS','primary_cases':len(ownership),'callback':callback,'mutants':len(mutations),'native':native,'out':str(out)}))

def native_build(out):
    folder=out/'native';folder.mkdir()
    real=Path('/opt/homebrew/opt/llvm/bin/clang-cl')
    linker=Path('/opt/homebrew/bin/lld-link')
    readobj=Path('/opt/homebrew/opt/llvm/bin/llvm-readobj')
    script=ROOT/'drivers/AppleAgxWddm/build-macos.sh'
    w=folder/'clang-recorder.py'
    w.write_text('''#!/usr/bin/env python3
import os,subprocess,sys,json,hashlib,re
from pathlib import Path
def pin(p):
 b=Path(p).read_bytes();return {'bytes':len(b),'sha256':hashlib.sha256(b).hexdigest()}
real=os.environ['J813_REAL_CLANG'];args=sys.argv[1:];source=args[-1]
before=pin(source)
r=subprocess.run([real,'/showIncludes',*args],stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
text=r.stdout.decode(errors='replace');deps=[]
for line in text.splitlines():
 if 'Note: including file:' in line:deps.append(line.split('Note: including file:',1)[1].strip())
record={'argv':[real,*args],'exit_code':r.returncode,'source':{'path':source,'before':before,'after':pin(source)},'includes':{p:pin(p) for p in deps}}
Path(os.environ['J813_RECORD_DIR'],Path(source).name+'.json').write_text(json.dumps(record,indent=2,sort_keys=True)+'\\n')
print('\\n'.join(line for line in text.splitlines() if 'Note: including file:' not in line))
sys.exit(r.returncode)
''');w.chmod(0o755)
    records=folder/'compile-records';records.mkdir()
    tool_paths=set([real,real.resolve(),linker,linker.resolve(),readobj,readobj.resolve(),script])
    # Bind the implementation libraries, not only small Homebrew launchers.
    pending=[real.resolve(),linker.resolve(),readobj.resolve()]
    visited=set()
    while pending:
        tool=pending.pop()
        if tool in visited: continue
        visited.add(tool)
        for line in subprocess.check_output(['otool','-L',str(tool)],text=True).splitlines()[1:]:
            name=line.strip().split(' (',1)[0]
            if name.startswith('/usr/lib/') or name.startswith('/System/'): continue
            if name.startswith('@rpath/'):
                matches=[tool.parent.parent/'lib'/name.removeprefix('@rpath/'),
                         Path('/opt/homebrew/opt/llvm/lib')/name.removeprefix('@rpath/')]
                dep=next((p.resolve() for p in matches if p.is_file()),None)
                assert dep is not None,name
            elif name.startswith('/'):
                dep=Path(name).resolve(strict=True)
            else: raise AssertionError('unresolved compiler dependency: '+name)
            tool_paths.add(dep);pending.append(dep)
    tools={str(p):digest(p) for p in sorted(tool_paths)}
    env=os.environ.copy();env.update(ASI_ASAHI_WORKSPACE='/path/to/aurora-silicon/asahi-workspace',
        OUT_DIR=str(folder/'package'),CLANG_CL=str(w),J813_REAL_CLANG=str(real),J813_RECORD_DIR=str(records))
    r=run(['zsh',script],folder,'build',env);assert r.returncode==0,'native build failed'
    inputs=dict(tools)
    for p in records.glob('*.json'):
        j=json.loads(p.read_text());assert j['exit_code']==0 and j['source']['before']==j['source']['after']
        inputs[j['source']['path']]=j['source']['before'];inputs.update(j['includes'])
    wdk=Path(env['ASI_ASAHI_WORKSPACE'])/'build/deps/wdk-arm64-26100.6584/package/c/Lib/10.0.26100.0/km/ARM64'
    for n in ['displib.lib','ntoskrnl.lib','hal.lib','libcntpr.lib','bufferoverflowfastfailk.lib']:
        inputs[str(wdk/n)]=digest(wdk/n)
    assert all(digest(p)==h for p,h in inputs.items()),'native input drift'
    save(folder/'inputs.json',inputs)
    binaries={p.name:digest(p) for p in (folder/'package').iterdir() if p.suffix in ['.sys','.inf','.pdb']}
    assert (folder/'package/AppleAgxWddm.inf').is_file()
    r=run([readobj,'--file-headers','--coff-imports',folder/'package/AppleAgxWddm.sys'],folder,'pe')
    assert r.returncode==0 and 'IMAGE_FILE_MACHINE_ARM64' in r.stdout.decode()
    return {'result':'PASS','inputs':digest(folder/'inputs.json'),'input_count':len(inputs),'binaries':binaries}
if __name__=='__main__':main()
