#!/usr/bin/env python3
"""Engine-owned Nintendo DS build and packaging entry."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from nds_tools import title, application, dependencies, host, pgo, shards

ENGINE = Path(__file__).resolve().parents[1]


def run(argv, cwd=None):
    print('[build] ' + subprocess.list2cmdline(list(map(str, argv))), flush=True)
    subprocess.run(list(map(str, argv)), cwd=cwd, check=True)


def function_native(args, out, recompiler):
    """One C function for each guest function of the ARM9; docs/function-native.md."""
    inputs=out/'banks'/'inputs'; target=out/'functions'; target.mkdir(exist_ok=True)
    plan=json.loads((out/'banks'/'bank-plan.json').read_text())
    listed=inputs/'arm9-overlays.txt'
    if not listed.exists(): raise ValueError('Function code needs the ARM9 images of a cartridge title')
    # Every program of the cartridge, listed as a bank or not. A bank has its own
    # configuration; the recompiler takes images that are the same as one program with
    # the entries of both. All are discovered together, the main one first.
    banks=[(b['role'],(Path(b['config_path']),inputs/(b['name']+'.bin'))) for b in plan if b['cpu']=='arm9']
    first=[*(p for role,p in banks if role=='main'),(inputs/'cartridge'/'arm9.toml',inputs/'cartridge'/'arm9.bin'),
           *(p for role,p in banks if role!='main')]
    bios=(ENGINE/'bios'/'freebios9.toml',ENGINE/'third_party'/'freebios'/'drastic_bios_arm9.bin')
    argv=[recompiler,'--discover',target/'arm9.map.json','--emit-functions',target,'--prefix','fn9','--nds-timing']
    for pair in first: argv+=['--program',*pair]
    argv+=['--programs',listed,'--program',*bios]
    files=[recompiler,*(f for pair in (*first,bios) for f in pair),listed,*(inputs/f for f in listed.read_text().splitlines())]
    # The names of the inputs too: a file that is gone must not leave old code behind.
    wanted=subprocess.list2cmdline(list(map(str,argv))); stamp=target/'arm9.stamp'
    newest=max(p.stat().st_mtime for p in files)
    if not stamp.exists() or stamp.read_text()!=wanted or stamp.stat().st_mtime<newest:
        for old in target.glob('fn9*'): old.unlink()
        run(argv); stamp.write_text(wanted)
    return target


def function_code(args, data, out, recompiler):
    """Its directory, or none and why; fallbacks in the runner's report name these."""
    if args.function_native=='off': return '', 'left out'
    if args.function_native=='auto':
        if args.profile=='lle': return '', 'left out of a reference build'
        if data['game'].get('kind')=='firmware': return '', 'a firmware title has no ARM9 image to map'
    try:
        return function_native(args, out, recompiler), ''
    except (subprocess.CalledProcessError, ValueError) as failure:
        if args.function_native=='on': raise
        # The ARM9 of this title keeps the JIT and says no_function_map.
        print(f'[build] WARNING: no function code for the ARM9, the title falls back to the JIT: {failure}', flush=True)
        return '', 'no usable function map'


def build(args):
    if args.pgo == 'auto' and args.profile in {'review', 'release'}:
        return pgo.optimized_build(ENGINE, args, build_once)
    return build_once(args)


def build_once(args):
    manifest, data = title.load(args.title)
    firmware = data['game'].get('kind') == 'firmware'
    out = args.build_dir.resolve(); out.mkdir(parents=True, exist_ok=True)
    compiler = host.toolchain_bin(args.toolchain_bin)
    if not compiler:
        raise ValueError(f'A {"MinGW" if host.WINDOWS else "GCC"} toolchain is required; supply --toolchain-bin')
    compiler = compiler.resolve()
    cmake, ninja = host.tool(compiler, 'cmake'), host.tool(compiler, 'ninja')
    flags = ['-G', 'Ninja', f'-DCMAKE_MAKE_PROGRAM={ninja}', f'-DCMAKE_C_COMPILER={compiler/host.executable("gcc")}',
             f'-DCMAKE_CXX_COMPILER={compiler/host.executable("g++")}', f'-DNDS_BUILD_PROFILE={args.profile}',
             f'-DPython3_EXECUTABLE={sys.executable}', f'-DNDSRECOMP_COMPILE_JOBS={args.jobs}', '-DNDSRECOMP_LINK_JOBS=1',
             '-DCMAKE_POLICY_VERSION_MINIMUM=3.5','-DCMAKE_C_FLAGS_DEBUG=-O0 -g0','-DCMAKE_CXX_FLAGS_DEBUG=-O0 -g0']
    flags.append(f'-DNDS_RECOMP_UI_ROOT={(args.ui_root or ENGINE/"third_party/recomp-ui").resolve()}')
    flags.append('-DNDS_STANDARD_REVIEW=' + ('OFF' if args.profile == 'release' else 'ON'))
    flags += host.cmake_flags()
    # Keep compiler diagnostics useful without embedding the build machine's
    # source paths in player binaries. Generated code stays in this build tree.
    maps=' '.join(f'"-ffile-prefix-map={p}=."' for p in [ENGINE, manifest.parent, out])
    flags += [f'-DCMAKE_C_FLAGS={maps}', f'-DCMAKE_CXX_FLAGS={maps}']
    generation = out/'generation'; banks = out/'banks'
    run([cmake,'-S',ENGINE/'tools'/'title-build','-B',generation,*flags,
         f'-DNDS_TITLE_MANIFEST={manifest}',f'-DNDS_TITLE_ROM={args.rom.resolve()}',f'-DNDS_TITLE_OUTPUT={banks}'])
    run([cmake,'--build',generation,'--target','nds_generate_banks','--parallel',str(args.jobs)])
    recompiler = generation/'recompiler'/host.executable('nds_recompile')
    bios=out/'bios-code'; bios.mkdir(exist_ok=True)
    for bank, config, image in [('freebios_arm9','freebios9.toml','drastic_bios_arm9.bin'),
                                ('freebios_arm7','freebios7.toml','drastic_bios_arm7.bin')]:
        stamp=bios/(bank+'.stamp'); source=ENGINE/'third_party'/'freebios'/image
        if not stamp.exists() or max(recompiler.stat().st_mtime,source.stat().st_mtime,(ENGINE/'bios'/config).stat().st_mtime)>stamp.stat().st_mtime:
            run([recompiler,'--config',ENGINE/'bios'/config,'--bin',source,'--out',bios,'--bank',bank])
            stamp.write_text('generated\n')
    if args.bios_dir and not firmware:
        for bank, config, image in [('arm9_bios','biosnds9.toml','biosnds9.rom'),('arm7_bios','biosnds7.toml','biosnds7.rom')]:
            run([recompiler,'--config',ENGINE/'bios'/config,'--bin',args.bios_dir/image,'--out',bios,'--bank',bank])
    functions,no_functions=function_code(args, data, out, recompiler)
    runner=out/'runner'
    ipo = args.ipo == 'on' or (args.ipo == 'auto' and args.profile in {'review', 'release'})
    mode = {'auto':'OFF', 'off':'OFF', 'generate':'GENERATE', 'use':'USE'}[args.pgo]
    main_ref=subprocess.run(['git','-C',str(ENGINE),'rev-parse','refs/remotes/origin/main'],capture_output=True,text=True)
    audit_main=main_ref.stdout.strip() if main_ref.returncode==0 else 'unavailable'
    audit_pin=data.get('framework',{}).get('pin','unavailable')
    if not isinstance(audit_pin,str) or len(audit_pin)!=40 or any(c not in '0123456789abcdef' for c in audit_pin):audit_pin='unavailable'
    audit_manifest=hashlib.sha256(manifest.read_bytes()).hexdigest()
    runtime_flags=[f'-DNDS_ACCELERATED_RENDERER={data.get("build",{}).get("renderer","OPENGL")}',
                   f'-DNDS_AUDIT_MAIN_SHA={audit_main}',f'-DNDS_AUDIT_DECLARED_PIN={audit_pin}',
                   f'-DNDS_AUDIT_MANIFEST_SHA256={audit_manifest}',
                   f'-DNDS_CORE_IPO={"ON" if ipo else "OFF"}', f'-DNDS_PGO_MODE={mode}',
                   f'-DNDS_CORE_IPO_JOBS={args.lto_jobs or args.jobs}', '-DNDS_PGO_REQUIRE_PROFILE=ON']
    runtime_flags.append(f'-DNDS_RUNTIME_TITLE={data["game"]["name"]}')
    menu_button=data.get('launcher',{}).get('runtime_menu_button','start')
    if menu_button not in ('start','select'):
        raise ValueError('runtime_menu_button must be start or select')
    runtime_flags.append(f'-DNDS_RUNTIME_MENU_SELECT={int(menu_button=="select")}')
    view=data.get('build',{}).get('single_screen')
    runtime_flags.append('-DNDS_SINGLE_SCREEN_SOURCE=' + (str(title.relative(manifest.parent,view)) if view else ''))
    if data['game'].get('version'):
        runtime_flags.append(f'-DNDS_TITLE_VERSION={data["game"]["version"]}')
    # Optional and off by default (docs/VISUAL_REMIX.md). This only builds the
    # adapter in; a remix still needs a package the player enables.
    remix_flags=['-DNDS_ENABLE_VISUAL_REMIX=ON'] if args.visual_remix else []
    runtime_flags += remix_flags
    if args.remix_core_dir:
        if not args.visual_remix:raise ValueError('--remix-core-dir requires --visual-remix')
        runtime_flags.append(f'-DRECOMP_REMIX_CORE_DIR={args.remix_core_dir.resolve()}')
    # CPU execution is the engine default. Only the deliberate LLE build opts
    # out; image-specific whole services are separate declared capabilities.
    native=args.profile!='lle'
    services=data.get('services',{})
    unknown=set(services)-{'offline_arm7','whole_assets'}
    if unknown:raise ValueError(f'Unknown native service capabilities: {sorted(unknown)}')
    if any(type(value) is not bool for value in services.values()):
        raise ValueError('Native service capabilities must be booleans')
    if services.get('whole_assets',False) and not services.get('offline_arm7',False):
        raise ValueError('Whole asset services require the offline ARM7 capability')
    if native:
        boost=dependencies.boost_headers(out)
        sdk=args.sdk_root or ENGINE/'external'/'dynarmic'
        if not (sdk/'src'/'dynarmic'/'interface'/'A32'/'config.h').is_file():
            raise ValueError('Initialize the pinned native CPU SDK source dependency')
        runtime_flags += [f'-DNDS_ARM9_DYNARMIC_ROOT={sdk.resolve()}','-DNDS_NATIVE_CPU=ON',
                          f'-DBOOST_ROOT={boost}','-DBoost_NO_SYSTEM_PATHS=ON',
                          '-DNDS_ARM7_NATIVE=ON','-DNDS_NATIVE_CONTROL=ON',
                          '-DNDS_ARM9_OBSERVATION_SERVICE=ON',
                          f'-DNDS_OFFLINE_ARM7={"ON" if services.get("offline_arm7",False) else "OFF"}',
                          f'-DNDS_WHOLE_ASSETS={"ON" if services.get("whole_assets",False) else "OFF"}']
    else:
        # Reusing an LLE/other-title tree must not retain a native SDK selection.
        runtime_flags += ['-DNDS_ARM9_DYNARMIC_ROOT=','-DNDS_NATIVE_CPU=OFF','-DNDS_ARM7_NATIVE=OFF',
                          '-DNDS_NATIVE_CONTROL=OFF','-DNDS_ARM9_OBSERVATION_SERVICE=OFF',
                          '-DNDS_OFFLINE_ARM7=OFF','-DNDS_WHOLE_ASSETS=OFF']
    run([cmake,'-S',ENGINE/'runner','-B',runner,*flags,f'-DNDS_GENERATED_DIR={bios}',
         '-DNDS_BOOTSTRAP_FIRMWARE=ON',f'-DNDS_TITLE_BANK_DIR={"" if firmware else banks/"recomp"}',
         f'-DNDS_FUNCTION_NATIVE_DIR={functions}',
         f'-DNDS_FUNCTION_NATIVE_NO_MAP={"ON" if no_functions == "no usable function map" else "OFF"}',
         f'-DNDS_RETAIL_BIOS_BANKS={"ON" if args.bios_dir and not firmware else "OFF"}',
         f'-DNDS_TITLE_ROM_SHA1={data["game"]["sha1"]}','-DNDS_SDL_BACKEND=SDL3',*runtime_flags])
    run([cmake,'--build',runner,'--target','nds_runner','--parallel',str(args.jobs)])
    app=out/'app'; boxart=data.get('launcher',{}).get('boxart')
    app_flags=[f'-DNDS_TITLE_BOXART={title.relative(manifest.parent,boxart)}'] if boxart else []
    app_flags += remix_flags
    run([cmake,'-S',ENGINE/'launcher'/'app','-B',app,*flags,f'-DNDS_TITLE_MANIFEST={manifest}',*app_flags])
    run([cmake,'--build',app,'--target','nds-recomp','--parallel',str(args.jobs)])
    identity={'profile':args.profile,'ipo':ipo,'pgo':mode,'title_sha1':data['game']['sha1'],
              'local_main':audit_main,'declared_engine_pin':audit_pin,'manifest_sha256':audit_manifest,
              'engine':subprocess.check_output(['git','-C',str(ENGINE),'rev-parse','HEAD'],text=True).strip(),
              'title':subprocess.check_output(['git','-C',str(manifest.parent),'rev-parse','HEAD'],text=True).strip(),
              'function_native':bool(functions),'function_native_absent':no_functions,
              'banks':[b['name'] for b in json.loads((banks/'bank-plan.json').read_text())]}
    (out/'build-identity.json').write_text(json.dumps(identity,indent=2),encoding='utf-8')


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--title',type=Path,required=True)
    p.add_argument('--build-dir',type=Path,required=True)
    p.add_argument('--profile',choices=['quick','review','release','lle','qa-stop-on-miss'],default='quick')
    p.add_argument('--rom',type=Path,help='Original cartridge or firmware image declared by the title')
    p.add_argument('--toolchain-bin',type=Path)
    p.add_argument('--ui-root',type=Path)
    p.add_argument('--bios-dir',type=Path,help='BIOS inputs; firmware titles use them only at runtime during Play training')
    p.add_argument('--sdk-root',type=Path,help='Explicit development override for the pinned native CPU SDK')
    p.add_argument('--pgo',choices=['auto','off','generate','use'],default='auto',
                   help='Optimized profiles train through normal Play and use matching compiler profiles')
    p.add_argument('--ipo',choices=['auto','on','off'],default='auto',
                   help='LTO for engine targets; defaults on in optimized profiles')
    p.add_argument('--function-native',choices=['auto','on','off'],default='auto',
                   help='Function code of the ARM9, which it runs on by default: auto builds it where the title allows, '
                        'on fails when it cannot, off leaves it out')
    p.add_argument('--lto-jobs',type=int,help='LTO partitions; allow about 3 GiB each and retain host memory headroom')
    p.add_argument('--cache-dir',type=Path,help='Shared engine cache for every title (or NDS_CACHE_DIR)')
    p.add_argument('--visual-remix',action='store_true',
                   help='Build the optional Visual Remix adapter (off by default; see docs/VISUAL_REMIX.md)')
    p.add_argument('--remix-core-dir',type=Path,help='Remix core source tree to link in place of the public stub; it must be GPL-compatible for a distributed build')
    p.add_argument('--jobs',type=int,default=4)
    p.add_argument('--plan-file',type=Path)
    p.add_argument('--bank')
    p.add_argument('--recompiler',type=Path)
    p.add_argument('--stage-dir',type=Path)
    p.add_argument('--shard-cache-dir',type=Path,help='Runtime-produced native shard cache to stage; defaults to the build native-shards directory')
    p.add_argument('--archive',type=Path)
    p.add_argument('--input-script',type=Path,help='shards: scripted input for the hidden run that observes uncompiled code')
    p.add_argument('--frames',type=int,help='shards: guest frames of that hidden run')
    p.add_argument('--coverage-manifest',type=Path,action='append',default=[],
                   help='shards: a coverage manifest from another play session of this title; repeatable')
    p.add_argument('--shard-backend',choices=['gcc','tcc'],default='gcc')
    p.add_argument('command',choices=['plan','prepare','bank','header','build','shards','stage','package'])
    args=p.parse_args()
    # A Linux compiler directory rarely needs naming; Windows keeps asking for it.
    if not host.WINDOWS:args.toolchain_bin=host.toolchain_bin(args.toolchain_bin)
    if args.build_dir.resolve().drive.upper()=='C:': p.error('Choose a non-system build drive')
    if args.command in {'plan','prepare','build','package'} and not args.rom: p.error('An original title image is required')
    if args.jobs<1: p.error('--jobs must be positive')
    if args.lto_jobs is not None and args.lto_jobs<1:p.error('--lto-jobs must be positive')
    if args.command=='shards' and not (args.coverage_manifest or (args.rom and args.frames)):
        p.error('Choose --rom with --frames for a hidden run, or --coverage-manifest from an earlier session')
    if args.frames is not None and args.frames<1:p.error('--frames must be positive')
    if args.command in {'shards','stage','package'} and not args.toolchain_bin:p.error('--toolchain-bin is required for staging')
    if args.command=='package' and (args.profile!='release' or not args.archive):p.error('Packaging needs --profile release and --archive')
    firmware = title.load(args.title)[1]['game'].get('kind') == 'firmware'
    if args.command=='package' and (args.ui_root or args.sdk_root or (args.bios_dir and not firmware)):
        p.error('Release packaging uses pinned dependencies and FreeBIOS; development overrides and BIOS dumps are not allowed')
    if args.command=='package' and (args.pgo not in {'auto','use'} or args.ipo=='off'):
        p.error('Release packaging requires IPO and trained PGO')
    args.build_dir.mkdir(parents=True,exist_ok=True)
    # Process-local output roots also cover compilers and cached dependencies.
    out=args.build_dir.resolve()
    for name, directory in {'TEMP':'temp','TMP':'temp','APPDATA':'appdata'}.items():
        destination=out/directory; destination.mkdir(parents=True,exist_ok=True)
        os.environ[name]=str(destination)
    cache=args.cache_dir or Path(os.environ.get('NDS_CACHE_DIR') or
        str(Path(os.environ.get('XDG_CACHE_HOME') or os.environ.get('LOCALAPPDATA') or
                 str(Path.home()/'.cache'))/'ndsrecomp'))
    cache=cache.resolve()
    if cache.drive.upper()=='C:':p.error('Choose a non-system shared --cache-dir or NDS_CACHE_DIR')
    os.environ['NDS_CACHE_DIR']=str(cache)
    for name, directory in {'XDG_CACHE_HOME':cache,'CCACHE_DIR':cache/'ccache','SCCACHE_DIR':cache/'sccache'}.items():
        destination=Path(os.environ.get(name) or directory).resolve()
        if destination.drive.upper()=='C:':p.error(f'{name} must use a non-system drive')
        destination.mkdir(parents=True,exist_ok=True);os.environ[name]=str(destination)
    if Path(os.environ.get('LOCALAPPDATA','C:/')).drive.upper()=='C:':
        destination=out/'local';destination.mkdir(exist_ok=True);os.environ['LOCALAPPDATA']=str(destination)
    if args.command=='header': title.launcher_header(args.title,args.build_dir/'nds_title_data.h',args.profile)
    elif args.command=='prepare': title.prepare(args.title,args.rom,args.build_dir,args.profile)
    elif args.command=='bank': title.generate_bank(args.build_dir,args.bank,args.recompiler)
    elif args.command=='plan': title.cmake_plan(args.title,args.build_dir,args.profile,sys.executable,Path(__file__).resolve(),args.rom,args.plan_file)
    elif args.command=='shards': print(shards.produce(ENGINE,args))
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
