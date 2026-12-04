#!/usr/bin/env python3
"""Engine-owned Nintendo DS build and packaging entry."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from nds_tools import title, application, dependencies

ENGINE = Path(__file__).resolve().parents[1]


def run(argv, cwd=None):
    print('[build] ' + subprocess.list2cmdline(list(map(str, argv))), flush=True)
    subprocess.run(list(map(str, argv)), cwd=cwd, check=True)


def build(args):
    manifest, data = title.load(args.title)
    out = args.build_dir.resolve(); out.mkdir(parents=True, exist_ok=True)
    compiler = args.toolchain_bin or (Path(shutil.which('gcc.exe')).parent if shutil.which('gcc.exe') else None)
    if not compiler:
        raise ValueError('A MinGW toolchain is required; supply --toolchain-bin')
    compiler = compiler.resolve()
    cmake, ninja = compiler/'cmake.exe', compiler/'ninja.exe'
    flags = ['-G', 'Ninja', f'-DCMAKE_MAKE_PROGRAM={ninja}', f'-DCMAKE_C_COMPILER={compiler/"gcc.exe"}',
             f'-DCMAKE_CXX_COMPILER={compiler/"g++.exe"}', f'-DNDS_BUILD_PROFILE={args.profile}',
             f'-DPython3_EXECUTABLE={sys.executable}', f'-DNDSRECOMP_COMPILE_JOBS={args.jobs}', '-DNDSRECOMP_LINK_JOBS=1',
             '-DCMAKE_POLICY_VERSION_MINIMUM=3.5','-DCMAKE_C_FLAGS_DEBUG=-O0 -g0','-DCMAKE_CXX_FLAGS_DEBUG=-O0 -g0']
    if args.ui_root: flags.append(f'-DNDS_RECOMP_UI_ROOT={args.ui_root.resolve()}')
    # Keep compiler diagnostics useful without embedding the build machine's
    # source paths in player binaries. Generated code stays in this build tree.
    maps=' '.join(f'"-ffile-prefix-map={p}=."' for p in [ENGINE, manifest.parent, out])
    flags += [f'-DCMAKE_C_FLAGS={maps}', f'-DCMAKE_CXX_FLAGS={maps}']
    generation = out/'generation'; banks = out/'banks'
    run([cmake,'-S',ENGINE/'tools'/'title-build','-B',generation,*flags,
         f'-DNDS_TITLE_MANIFEST={manifest}',f'-DNDS_TITLE_ROM={args.rom.resolve()}',f'-DNDS_TITLE_OUTPUT={banks}'])
    run([cmake,'--build',generation,'--target','nds_generate_banks','--parallel',str(args.jobs)])
    recompiler = generation/'recompiler'/'nds_recompile.exe'
    bios=out/'bios-code'; bios.mkdir(exist_ok=True)
    for bank, config, image in [('freebios_arm9','freebios9.toml','drastic_bios_arm9.bin'),
                                ('freebios_arm7','freebios7.toml','drastic_bios_arm7.bin')]:
        stamp=bios/(bank+'.stamp'); source=ENGINE/'third_party'/'freebios'/image
        if not stamp.exists() or max(recompiler.stat().st_mtime,source.stat().st_mtime,(ENGINE/'bios'/config).stat().st_mtime)>stamp.stat().st_mtime:
            run([recompiler,'--config',ENGINE/'bios'/config,'--bin',source,'--out',bios,'--bank',bank])
            stamp.write_text('generated\n')
    if args.bios_dir:
        for bank, config, image in [('arm9_bios','biosnds9.toml','biosnds9.rom'),('arm7_bios','biosnds7.toml','biosnds7.rom')]:
            run([recompiler,'--config',ENGINE/'bios'/config,'--bin',args.bios_dir/image,'--out',bios,'--bank',bank])
    runner=out/'runner'
    runtime_flags=[f'-DNDS_ACCELERATED_RENDERER={data.get("build",{}).get("renderer","COMPUTE")}']
    native=data.get('build',{}).get('native_cpu',False) and args.profile!='lle'
    if native:
        boost=dependencies.boost_headers(out)
        sdk=args.sdk_root or ENGINE/'external'/'dynarmic'
        if not (sdk/'src'/'dynarmic'/'interface'/'A32'/'config.h').is_file():
            raise ValueError('Initialize the pinned native CPU SDK source dependency')
        runtime_flags += [f'-DNDS_ARM9_DYNARMIC_ROOT={sdk.resolve()}','-DNDS_NATIVE_CPU=ON',
                          f'-DBOOST_ROOT={boost}','-DBoost_NO_SYSTEM_PATHS=ON',
                          '-DNDS_ARM7_NATIVE=ON','-DNDS_NATIVE_CONTROL=ON',
                          '-DNDS_ARM9_OBSERVATION_SERVICE=ON','-DNDS_OFFLINE_ARM7=ON','-DNDS_WHOLE_ASSETS=ON']
    else:
        # Reusing an LLE/other-title tree must not retain a native SDK selection.
        runtime_flags += ['-DNDS_ARM9_DYNARMIC_ROOT=','-DNDS_NATIVE_CPU=OFF','-DNDS_ARM7_NATIVE=OFF',
                          '-DNDS_NATIVE_CONTROL=OFF','-DNDS_ARM9_OBSERVATION_SERVICE=OFF',
                          '-DNDS_OFFLINE_ARM7=OFF','-DNDS_WHOLE_ASSETS=OFF']
    run([cmake,'-S',ENGINE/'runner','-B',runner,*flags,f'-DNDS_GENERATED_DIR={bios}',
         '-DNDS_BOOTSTRAP_FIRMWARE=ON',f'-DNDS_TITLE_BANK_DIR={banks/"recomp"}',
         f'-DNDS_RETAIL_BIOS_BANKS={"ON" if args.bios_dir else "OFF"}',
         f'-DNDS_TITLE_ROM_SHA1={data["game"]["sha1"]}','-DNDS_SDL_BACKEND=SDL3',*runtime_flags])
    run([cmake,'--build',runner,'--target','nds_runner','--parallel',str(args.jobs)])
    app=out/'app'; boxart=data.get('launcher',{}).get('boxart')
    app_flags=[f'-DNDS_TITLE_BOXART={title.relative(manifest.parent,boxart)}'] if boxart else []
    run([cmake,'-S',ENGINE/'launcher'/'app','-B',app,*flags,f'-DNDS_TITLE_MANIFEST={manifest}',*app_flags])
    run([cmake,'--build',app,'--target','nds-recomp','--parallel',str(args.jobs)])
    identity={'profile':args.profile,'title_sha1':data['game']['sha1'],
              'engine':subprocess.check_output(['git','-C',str(ENGINE),'rev-parse','HEAD'],text=True).strip(),
              'title':subprocess.check_output(['git','-C',str(manifest.parent),'rev-parse','HEAD'],text=True).strip(),
              'banks':[b['name'] for b in json.loads((banks/'bank-plan.json').read_text())]}
    (out/'build-identity.json').write_text(json.dumps(identity,indent=2),encoding='utf-8')


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--title',type=Path,required=True)
    p.add_argument('--build-dir',type=Path,required=True)
    p.add_argument('--profile',choices=['quick','release','lle','qa-stop-on-miss'],default='quick')
    p.add_argument('--rom',type=Path)
    p.add_argument('--toolchain-bin',type=Path)
    p.add_argument('--ui-root',type=Path)
    p.add_argument('--bios-dir',type=Path)
    p.add_argument('--sdk-root',type=Path,help='Explicit development override for the pinned native CPU SDK')
    p.add_argument('--jobs',type=int,default=2)
    p.add_argument('--plan-file',type=Path)
    p.add_argument('--bank')
    p.add_argument('--recompiler',type=Path)
    p.add_argument('--stage-dir',type=Path)
    p.add_argument('--archive',type=Path)
    p.add_argument('command',choices=['plan','prepare','bank','header','build','stage','package'])
    args=p.parse_args()
    if args.build_dir.resolve().drive.upper()=='C:': p.error('Choose a non-system build drive')
    if args.command in {'plan','prepare','build','package'} and not args.rom: p.error('An original cartridge is required')
    if args.jobs<1: p.error('--jobs must be positive')
    if args.command in {'stage','package'} and not args.toolchain_bin:p.error('--toolchain-bin is required for staging')
    if args.command=='package' and (args.profile!='release' or not args.archive):p.error('Packaging needs --profile release and --archive')
    args.build_dir.mkdir(parents=True,exist_ok=True)
    # Process-local output roots also cover compilers and cached dependencies.
    out=args.build_dir.resolve()
    for name, directory in {'TEMP':'temp','TMP':'temp','APPDATA':'appdata',
                            'XDG_CACHE_HOME':'cache','CCACHE_DIR':'cache/ccache',
                            'SCCACHE_DIR':'cache/sccache'}.items():
        destination=out/directory; destination.mkdir(parents=True,exist_ok=True)
        os.environ[name]=str(destination)
    if Path(os.environ.get('LOCALAPPDATA','C:/')).drive.upper()=='C:':
        destination=out/'local';destination.mkdir(exist_ok=True);os.environ['LOCALAPPDATA']=str(destination)
    if args.command=='header': title.launcher_header(args.title,args.build_dir/'nds_title_data.h',args.profile)
    elif args.command=='prepare': title.prepare(args.title,args.rom,args.build_dir,args.profile)
    elif args.command=='bank': title.generate_bank(args.build_dir,args.bank,args.recompiler)
    elif args.command=='plan': title.cmake_plan(args.title,args.build_dir,args.profile,sys.executable,Path(__file__).resolve(),args.rom,args.plan_file)
    elif args.command=='stage': print(application.stage(ENGINE,args))
    elif args.command=='package':
        manifest,_=title.load(args.title)
        application.default_source(ENGINE);application.default_source(manifest.parent)
        identity=args.build_dir/'build-identity.json'
        if identity.is_file() and json.loads(identity.read_text())['profile']!='release':
            raise ValueError('Choose a release build tree; the packager refuses quick artifacts')
        build(args)
        print(application.package(ENGINE,args))
    else: build(args)


if __name__=='__main__':
    main()
