#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Actual Mu admission/compiled AML -> KMD admission -> embedded owner routing.
No firmware-model GPU/DCP startup and no hardware. Outputs are create-only.
"""
import argparse, hashlib, json, pathlib, re, shutil, subprocess
R = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent

def digest(p):
    b=p.read_bytes();return {'bytes':len(b),'sha256':hashlib.sha256(b).hexdigest()}
def function(text,name):
    m=re.search(r'(?m)^(?:static )?[^\n]*\b'+re.escape(name)+r'\(',text)
    assert m,name
    end=text.index('\n}\n',m.start())+3
    return text[m.start():end]
def main():
    ap=argparse.ArgumentParser();ap.add_argument('--mu',type=pathlib.Path,required=True);ap.add_argument('--out',type=pathlib.Path,required=True)
    a=ap.parse_args();mu=a.mu.resolve();out=a.out.resolve();out.mkdir(parents=True,exist_ok=False)
    sources={};commands=[]
    def bind(p):sources[str(p.resolve())]=digest(p)
    def run(cmd,label):
        commands.append(cmd);r=subprocess.run(cmd,capture_output=True,text=True)
        (out/(label+'.log')).write_text(r.stdout+r.stderr)
        assert r.returncode==0,(label,r.returncode,r.stderr[-1000:]);return r.stdout
    for p in HERE.iterdir():
        if p.is_file():bind(p)
    amls=[]
    for name in ['GPU','DISP','GPUF']:
        p=mu/'Platform/MacBookAir2026Pkg/AcpiTables'/f'{name}.asl';bind(p)
        run(['/opt/homebrew/bin/iasl','-p',str(out/name),str(p)],name);amls.append(str(out/(name+'.aml')))
    compiled=[]
    # Merged Mu (codex/j813-mu-quiet-unified): selection by the /chosen marker.
    for name in ['AuraG17GpuDevice','AuraJ813DisplayDevice','AuraJ813UnifiedDisplay']:
        p=mu/'Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe'/f'{name}.c';bind(p)
        text=re.sub(r'^#include[^\n]*\n','',p.read_text(),flags=re.M)
        q=out/f'{name}.c';q.write_text('#include "shim.h"\n'+text);compiled.append(str(q))
    h=mu/'Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe/AuraJ813UnifiedDisplay.h';bind(h)
    assert '#define AURA_J813_UNIFIED_DISPLAY_MARKER  "aura,windows-unified-display-v1"' in h.read_text(),'marker name drift'
    p=R/'drivers/AppleAgxWddm/km/AppleAgxWddmUnified.c';bind(p)
    # The no-producer gate in AppleAgxWddmUnified.c uses the driver's own owner predicate.
    owner=function((R/'drivers/AppleAgxWddm/km/AppleAgxWddm.h').read_text(),'AgxwIsUnifiedOwner')
    q=out/'kmd.c';q.write_text('#include "shim.h"\n'+owner+re.sub(r'^#include[^\n]*\n','',p.read_text(),flags=re.M));compiled.append(str(q))
    p=R/'drivers/AppleAgxWddm/km/AppleAgxWddmUnifiedGpu.c';bind(p);g=p.read_text()
    p=R/'drivers/AppleAgxWddm/km/AppleAgxWddm.h';bind(p);h=p.read_text()
    def declaration(text,start):
        a=text.index(start);b=text.index('};',a)+2;return text[a:b]
    selected=['#define AGXW_G17_RESOURCES 9u',declaration(g,'struct agxw_g17_resource_record\n'),
        'struct agxw_g17_platform { struct agxw_g17_resource_record resources; struct agxw_g17_boot_config config; };',
        declaration(g,'static const uint64_t AgxwG17WindowBase'),declaration(g,'static const uint64_t AgxwG17WindowSize')]
    selected += [function(h,n) for n in ['AgxwIsUnifiedOwner','AgxwUsesAgx3Backend','AgxwIsG17Render']]
    selected += [function(g,n) for n in ['AgxwG17FinalizeResources','AgxwG17AdmitUnifiedResources','AgxwG17AdmitResources']]
    (out/'g17.inc').write_text('\n'.join(selected)+'\n')
    p=R/'common/display/AppleDisplay.c';bind(p)
    display=p.read_text();begin=display.index('enum {\n    AppleDisplayDirectClaimFree');end=display.index('};',begin)+2
    (out/'setter.inc').write_text(display[begin:end]+'\n'+function(display,'AppleDisplayLibrarySetDirectResourceInventory'))
    p=R/'common/display/AppleDisplayDirectCore.c';bind(p);text=p.read_text();start=text.index('static const struct asi_direct_range j813_windows');end=text.index('\n};',start)+3
    q=out/'display-resources.c';q.write_text('#include "shim.h"\n'+text[start:end]+'\n'+function(text,'asi_direct_resources_validate'));compiled.append(str(q))
    p=R/'drivers/AppleAgxWddm/core/agxw_unified_resources.c';bind(p);compiled.append(str(p))
    # Stage E: the preflight's per-blocker admission.
    p=R/'drivers/AppleAgxWddm/core/agxw_unified_admission.c';bind(p);compiled.append(str(p))
    p=R/'drivers/AppleAgxWddm/core/agxw_unified_noprod.c';bind(p);compiled.append(str(p))
    includes={str(HERE),str(out)}
    for p in (R/'drivers').rglob('*.h'):
        includes.add(str(p.parent))
    compiler='/opt/homebrew/opt/llvm/bin/clang';bind(pathlib.Path(compiler).resolve());bind(pathlib.Path('/opt/homebrew/bin/iasl').resolve())
    cmd=[compiler,'-std=c17','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-Wno-unused-variable','-Wno-unused-parameter','-fshort-wchar','-fsanitize=address,undefined','-g','-MMD','-o',str(out/'e2e')]
    for i in sorted(includes):cmd+=['-I',i]
    cmd+=compiled+[str(HERE/'e2e.c')];run(cmd,'build')
    # Bind exact selected non-system headers from compiler dependency output.
    for d in out.glob('*.d'):
        for name in d.read_text().replace('\\\n',' ').split()[1:]:
            p=pathlib.Path(name)
            if p.is_file():bind(p)
    cases=['legacy','marker-length','marker-value','unified','missing-dcp','wrong-chip','reserved-ram','reserved-overlap','reserved-wrap','data-size','driver-extra','driver-irq','driver-flags','driver-dcp','driver-reorder','driver-ram','driver-overlap','duplicate-owner','armed','armed-no-dcp','armed-bad-dcp','armed-unknown','armed-no-parameters',
           'real-translated','real-raw','real-bootconfig','private-first','private-pair','private-last',
           'memory-15','memory-17','non-memory','memory-large','partial-65']
    # Boot 158's real lists (RESOURCE-WALK-FAILURES.md), copied unchanged; pinned by sha256.
    fixtures=HERE/'fixtures/boot158'
    for f in ('aura8171-translated.bin','aura8171-raw.bin','aura8171-bootconfig.bin','SHA256SUMS.txt'):bind(fixtures/f)
    want={'aura8171-translated.bin':'285531f94f9cc95b1d438e15d2005b9171ac90fa2d900700733177457d32cdf7',
          'aura8171-raw.bin':'285531f94f9cc95b1d438e15d2005b9171ac90fa2d900700733177457d32cdf7',
          'aura8171-bootconfig.bin':'68a19845163184fb7ee7b9d7fca8ad982ffdd0fc6c9a5e82a116a14f35f4a777'}
    for f,h in want.items():assert hashlib.sha256((fixtures/f).read_bytes()).hexdigest()==h,f
    outputs={c:run([str(out/'e2e'),*amls,c,str(fixtures)],c) for c in cases}
    results=[json.loads(outputs[c].strip().splitlines()[-1]) for c in cases]
    # DG1: the walk record the actual preflight wrote, through its decoder.
    walks={}
    for c in ('real-translated','memory-17','partial-65'):
        hexline=json.loads(outputs[c].strip().splitlines()[0])['walk_hex'];(out/(c+'-walk.bin')).write_bytes(bytes.fromhex(hexline))
        walks[c]=json.loads(run(['python3','-I',str(HERE/'decode-resource-walk-v1.py'),str(out/(c+'-walk.bin'))],c+'-walk'))
    assert walks['real-translated']=={'version':1,'code':'ok','full_lists':1,'partials':32,'memory':16,'private_entries':16,'other':0,'first_bad_index':None,'first_bad_type':0},walks
    assert walks['memory-17']['code']=='too-many-memory' and walks['memory-17']['first_bad_index']==32,walks
    assert walks['partial-65']['code']=='partial-count-above-64' and walks['partial-65']['partials']==65,walks
    # Mutants of the core walk (RESOURCE-WALK-FAILURES.md): each must make the real list fail.
    core=R/'drivers/AppleAgxWddm/core/agxw_unified_resources.c';core_text=core.read_text();mutants=[]
    for name,old_text,new_text in [
        ('walk-count-16','    entries = rd32(list + 16);\n',
         '    entries = rd32(list + 16);\n    if (entries != AGXW_UNIFIED_RESOURCES) return -1;\n'),
        ('walk-raw-index','        memory[found].start = start;\n        memory[found].length = rd32(d + 12);\n'
                          '        memory[found].flags = (uint32_t)d[2] | (uint32_t)d[3] << 8;\n',
         '        memory[i % AGXW_UNIFIED_RESOURCES].start = start;\n'
         '        memory[i % AGXW_UNIFIED_RESOURCES].length = rd32(d + 12);\n'
         '        memory[i % AGXW_UNIFIED_RESOURCES].flags = (uint32_t)d[2] | (uint32_t)d[3] << 8;\n')]:
        assert core_text.count(old_text)==1,name
        m=out/('mutant-'+name);m.mkdir();(m/core.name).write_text(core_text.replace(old_text,new_text))
        mcmd=[x if x!=str(core) else str(m/core.name) for x in cmd];mcmd[mcmd.index('-o')+1]=str(m/'e2e')
        assert str(m/core.name) in mcmd
        r=subprocess.run(mcmd,capture_output=True,text=True);assert r.returncode==0,(name,r.stderr[-800:])
        r=subprocess.run([str(m/'e2e'),*amls,'real-translated',str(fixtures)],capture_output=True,text=True)
        (m/'run.log').write_text(r.stdout+r.stderr)
        assert r.returncode!=0,'mutant survived: '+name
        mutants.append({'name':name,'killed':True,'exit':r.returncode})
    # The shipping ABI stays closed: the actual preflight always fails Start;
    # source inspection guards accidental legacy G17R startup changes.
    current=(R/'drivers/AppleAgxWddm/km/AppleAgxWddm.c').read_text();bind(R/'drivers/AppleAgxWddm/km/AppleAgxWddm.c')
    assert 'if (!NT_SUCCESS(unifiedStatus)) return unifiedStatus;' in current
    assert 'return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;' in (R/'drivers/AppleAgxWddm/km/AppleAgxWddmUnified.c').read_text()
    manifest={'result':'PASS','hardware_qualified':False,'full_enabled':False,'cases':results,'mutants':mutants,'walk_records':walks,'commands':commands,'sources':sources,'limits':['OS ADT/RAM/registry/CM descriptors modeled; complete owning Mu/KMD/parser/setter bodies compiled.','Actual AML compiled; OS enumeration/resource translation remains hardware gate.','No GPU/DCP MMIO or primary ownership/cadence claim.'],'artifacts':{str(p.relative_to(out)):digest(p) for p in out.rglob('*') if p.is_file()}}
    (out/'result.json').write_text(json.dumps(manifest,indent=2)+'\n');print(json.dumps({'result':'PASS','cases':len(results),'sources':len(sources)}))
if __name__=='__main__':main()
