"""Requested Menu regression checks against actual before/after IO code.

Run with --build-dir on a disposable non-system drive. The baseline comes
from git, not a reimplementation. Both tests use real atomic-file writes and
the pinned shared mod core. No ROM, BIOS or firmware input is required.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[1]

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--build-dir',type=Path,required=True)
    p.add_argument('--toolchain-bin',type=Path,required=True)
    p.add_argument('--before',default='e45404d184ef85e07038a42dfc98c65ff8db055e')
    args=p.parse_args();out=args.build_dir.resolve();out.mkdir(parents=True,exist_ok=True)
    if out.drive.upper()=='C:':p.error('Choose a non-system test output directory')
    for name in ('TEMP','TMP'):os.environ[name]=str(out)
    os.environ['PATH']=str(args.toolchain_bin)+os.pathsep+os.environ['PATH']
    result={'baseline':args.before,'cases':{},'commands':[]}
    def run(argv,name,expect=None):
        argv=list(map(str,argv));log=out/(name+'.log')
        with log.open('wb') as f:code=subprocess.run(argv,cwd=ROOT,stdout=f,stderr=subprocess.STDOUT).returncode
        result['commands'].append(dict(argv=argv,exit_code=code,log=str(log)))
        if expect is not None and code!=expect:raise RuntimeError(f'{name} exited {code}; see {log}')
        return code,log.read_text(encoding='utf-8',errors='replace')
    before=out/'io-before.cpp'
    before.write_bytes(subprocess.check_output(['git','-C',str(ROOT),'show',args.before+':runner/src/io.cpp']))
    compiler=args.toolchain_bin/'g++.exe';cc=args.toolchain_bin/'gcc.exe'
    cache=args.toolchain_bin/'ccache.exe'
    compiler_prefix=[cache] if cache.is_file() else []
    os.environ.setdefault('CCACHE_DIR',str(out/'ccache'))
    includes=[ROOT/'runner/src',ROOT/'runner/vendor/melonds',ROOT/'recompiler/armv4t',
        ROOT/'recompiler/support',ROOT/'recompiler/third_party',
        ROOT/'external/arm-recomp-core/common',ROOT/'runner/vendor',
        ROOT/'external/recomp-mod-core/include',ROOT/'external/recomp-persistence-core/include']
    # PE section GC alone retains .refptr references from unused runner code.
    # Whole-program LTO discards those unrelated devices before the PE link.
    flags=['-std=c++20','-O1','-flto','-fwhole-program','-g0','-DNDEBUG','-DNDS_DIAGNOSTIC_RINGS=0','-ffunction-sections','-fdata-sections']
    inc=[f'-I{x.as_posix()}' for x in includes]
    sources={
        'mod':ROOT/'external/recomp-mod-core/src/runtime.cpp',
        'battery':ROOT/'runner/src/battery_save.cpp',
        'firmware_state':ROOT/'runner/src/firmware_state.cpp',
        'frontend':ROOT/'runner/src/frontend_config.cpp',
        'runtime':ROOT/'runner/src/runtime_arm.cpp',
        'boot':ROOT/'tests/menu_boot_contract.cpp',
        'before':ROOT/'tests/firmware_mod_persistence.cpp',
        'after':ROOT/'tests/firmware_mod_persistence.cpp',
    }
    def compile_unit(item):
        name,source=item;extra=[f'-DNDS_TEST_IO_SOURCE="{before.as_posix()}"'] if name=='before' else []
        return run([*compiler_prefix,compiler,*flags,*inc,*extra,'-c',source,'-o',out/(name+'.o')],'compile-'+name,0)
    try:
        with ThreadPoolExecutor(max_workers=4) as workers:list(workers.map(compile_unit,sources.items()))
        for name,source in [('hash',ROOT/'external/recomp-mod-core/src/rmod_sha256.c'),
                            ('crc',ROOT/'external/recomp-mod-core/src/rmod_crc32.c'),
                            ('atomic',ROOT/'external/recomp-persistence-core/src/atomic_file.c')]:
            # C dependencies must not see runner/src: its io.h would shadow
            # the Windows CRT's <io.h>. Match their own CMake include scope.
            c_inc=[f'-I{ROOT/"external/recomp-mod-core/include"}',f'-I{ROOT/"external/recomp-persistence-core/include"}']
            run([*compiler_prefix,cc,'-std=c11','-O0','-g0',*c_inc,'-ffunction-sections','-fdata-sections','-c',source,'-o',out/(name+'.o')],'compile-'+name,0)
        common=[out/(x+'.o') for x in ('mod','hash','crc','battery','firmware_state','atomic')]
        for revision in ('before','after'):
            exe=out/(revision+'.exe')
            run([compiler,'-O1','-flto','-fwhole-program','-Wl,--gc-sections',out/(revision+'.o'),*common,'-o',exe],'link-'+revision,0)
            code,text=run([exe,out/revision],revision)
            result['cases'][revision]={'exit_code':code,'output':text}
        boot=out/'boot.exe'
        run([compiler,'-O1','-flto','-fwhole-program','-Wl,--gc-sections',*[out/(x+'.o') for x in ('boot','runtime','frontend')],'-o',boot],'link-boot',0)
        code,text=run([boot],'boot',0);result['boot']={'exit_code':code,'output':text}
        env=os.environ.copy();env['PYTHONPATH']=str(ROOT/'tools');env['PYTHONDONTWRITEBYTECODE']='1'
        log=out/'source-text.log'
        with log.open('wb') as f:
            code=subprocess.run([sys.executable,'-B','-m','unittest','test_release_notices.PackagingEngineTests.test_firmware_source_text'],
                cwd=ROOT/'tools',env=env,stdout=f,stderr=subprocess.STDOUT).returncode
        result['source_text']={'exit_code':code,'output':log.read_text(encoding='utf-8',errors='replace')}
        hashes={name:hashlib.sha256((out/name/'no_mod_compatibility/firmware-state.bin').read_bytes()).hexdigest()
            for name in ('before','after')}
        result['no_mod_spi_sha256']=hashes
        result['no_mod_spi_equal']=(out/'before/no_mod_compatibility/firmware-state.bin').read_bytes()==(out/'after/no_mod_compatibility/firmware-state.bin').read_bytes()
        result['passed']=result['cases']['before']['exit_code']==1 and result['cases']['after']['exit_code']==0 and code==0 and result['no_mod_spi_equal'] and hashes['before']==hashes['after']
        if not result['passed']:raise RuntimeError('Before/after or unmodded compatibility proof failed')
    finally:
        (out/'results.json').write_bytes((json.dumps(result,indent=2)+'\n').encode())
    print(json.dumps({k:v for k,v in result.items() if k!='commands'},indent=2))

if __name__=='__main__':main()
