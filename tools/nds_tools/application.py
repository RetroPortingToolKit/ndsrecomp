"""Shared application staging and compiled player releases."""
from pathlib import Path
import json
import argparse
import hashlib
import re
import importlib.util
import shlex
import shutil
import subprocess
import sys
import urllib.request
import zipfile
from . import appimage, elf, host, notices, release, title

TOOLS = (
    ('python-3.13.1-embed-amd64.zip', 'https://www.python.org/ftp/python/3.13.1/python-3.13.1-embed-amd64.zip',
     '7b7923ff0183a8b8fca90f6047184b419b108cb437f75fc1c002f9d2f8bcec16'),
    ('tcc-0.9.27-win64-bin.zip', 'https://download.savannah.gnu.org/releases/tinycc/tcc-0.9.27-win64-bin.zip',
     '34a721949a2583fdff725312da092fa0f5f1f284b702e6f811c6954714faabb2'),
)


def copy(source, destination):
    destination=Path(destination);destination.parent.mkdir(parents=True,exist_ok=True)
    shutil.copy2(source,destination)


def default_source(repo):
    repo=Path(repo)
    if subprocess.check_output(['git','-C',str(repo),'status','--porcelain'],text=True).strip():
        raise ValueError(f'Release source is not committed: {repo.name}')
    remote=subprocess.check_output(['git','-C',str(repo),'ls-remote','--symref','origin','HEAD'],text=True)
    refs=[line.split()[1] for line in remote.splitlines() if line.startswith('ref: ')]
    if len(refs)!=1 or not refs[0].startswith('refs/heads/'):raise ValueError('Cannot resolve remote default branch')
    branch=refs[0].removeprefix('refs/heads/')
    current=subprocess.check_output(['git','-C',str(repo),'branch','--show-current'],text=True).strip()
    if current and current!=branch:raise ValueError(f'Release checkout must use {branch}: {repo.name}')
    subprocess.run(['git','-C',str(repo),'fetch','origin',branch],check=True)
    subprocess.run(['git','-C',str(repo),'merge-base','--is-ancestor','HEAD','FETCH_HEAD'],check=True)


# Paths a packaging-tools commit may change relative to the commit that built
# the artifacts. Nothing here is compiled, shipped or read by the build.
PACKAGING_ONLY = re.compile(r'(tools/nds_tools/|tools/notices/|docs/|packaging/linux/).*|tools/test_[^/]*\.py|'
                            r'tools/package_release\.py|tools/linux_container\.py')


def packaging_engine(engine, built):
    """The tools commit when it differs from the built engine only in packaging tools.

    Returns None when the checkout is the built commit. Otherwise the built
    commit must be an ancestor of the checkout and every changed path must be
    packaging-only, so the payload staged from the checkout is the built one.
    """
    head=subprocess.check_output(['git','-C',str(engine),'rev-parse','HEAD'],text=True).strip()
    if head==built:return None
    if not re.fullmatch(r'[0-9a-f]{40}',built):
        raise ValueError(f'Release artifact source changed: build engine is not a full commit id: {built}')
    ancestor=subprocess.run(['git','-C',str(engine),'merge-base','--is-ancestor',built,head],capture_output=True,text=True)
    if ancestor.returncode:
        raise ValueError(f'Release artifact source changed: engine {built} is not an ancestor of the packaging tools {head}')
    # Every changed path, by both names: no rename pairing (a move lists the old
    # path too), no user diff settings that hide submodule moves or narrow the
    # paths, NUL-separated so spaces and unusual names arrive whole.
    changed=subprocess.check_output(['git','-C',str(engine),'diff','--name-only','--no-renames','--no-relative',
                                     '--ignore-submodules=none','--no-ext-diff','-z',built,head])
    changed=[path for path in changed.decode('utf-8','surrogateescape').split('\0') if path]
    outside=sorted(path for path in changed if not PACKAGING_ONLY.fullmatch(path))
    if outside:
        raise ValueError('Release artifact source changed: packaging tools differ from the built engine outside '
                         'tools/nds_tools/, tools/notices/, tools/test_*.py and docs/: '+', '.join(outside))
    return head


def linux_developer_toolchain(engine, build):
    """The provider layout over the system's Python and TinyCC, for source builds.

    The TinyCC wrapper names the exact compiler and support files, so its own
    digest, which is part of the provider identity, follows either of them.
    """
    tools=build/'developer-toolchain'/'overlay_toolchain'
    runtime=shutil.which('tcc')
    if not runtime:raise ValueError('Building TinyCC shards on Linux needs the tcc package')
    runtime=Path(runtime).resolve()
    places=subprocess.check_output([str(runtime),'-print-search-dirs'],text=True)
    support=re.search(r'^install: (.+)$',places,re.MULTILINE)
    if not support or not (Path(support[1])/'libtcc1.a').is_file():
        raise ValueError('Cannot locate the TinyCC runtime support (libtcc1.a)')
    support=Path(support[1])
    tree=hashlib.sha256()
    for path in sorted(p for p in support.rglob('*') if p.is_file()):
        tree.update(path.relative_to(support).as_posix().encode()+b'\0'+release.sha256(path).encode())
    def script(path,command,*comments):
        path.parent.mkdir(parents=True,exist_ok=True)
        path.write_text('\n'.join(['#!/bin/sh',*('# '+line for line in comments),command,'']),encoding='utf-8',newline='\n')
        path.chmod(0o755)
    script(tools/'tcc/tcc',f'exec {shlex.quote(str(runtime))} "$@"',
           'tcc-runtime-sha256='+release.sha256(runtime),'tcc-support-sha256='+tree.hexdigest())
    script(tools/'python/bin/python3',f'exec {shlex.quote(sys.executable)} "$@"')
    copy(build/'generation/recompiler/nds_recompile',tools/'nds_recompile')
    copy(engine/'tools/compile_live_shards.py',tools/'compile_live_shards.py')
    copy(engine/'recompiler/armv4t/runtime_arm.h',tools/'include/runtime_arm.h')
    copy(engine/'recompiler/armv4t/nds_cycles.h',tools/'include/nds_cycles.h')
    copy(engine/'external/arm-recomp-core/common/runtime_arm_types.h',tools/'include/runtime_arm_types.h')
    return tools


def developer_toolchain(engine, build, compiler):
    """Source-build tools only; this directory is never a player payload."""
    if not host.WINDOWS:return linux_developer_toolchain(engine,build)
    tools=build/'developer-toolchain'/'overlay_toolchain'
    cache=build/'downloads';cache.mkdir(parents=True,exist_ok=True)
    for filename,url,digest in TOOLS:
        archive=cache/filename
        if not archive.is_file():
            print(f'[package] fetching pinned {filename}',flush=True)
            urllib.request.urlretrieve(url,archive)
        if release.sha256(archive)!=digest:raise ValueError(f'Dependency digest mismatch: {filename}')
        target=tools/'python' if filename.startswith('python') else tools
        target.mkdir(parents=True,exist_ok=True)
        with zipfile.ZipFile(archive) as package:
            for member in package.infolist():
                relative=Path(member.filename)
                if relative.is_absolute() or '..' in relative.parts or ':' in member.filename:
                    raise ValueError('Unsafe toolchain archive member')
            package.extractall(target)
    copy(build/'generation/recompiler/nds_recompile.exe',tools/'nds_recompile.exe')
    copy(engine/'tools/compile_live_shards.py',tools/'compile_live_shards.py')
    copy(engine/'recompiler/armv4t/runtime_arm.h',tools/'include/runtime_arm.h')
    copy(engine/'recompiler/armv4t/nds_cycles.h',tools/'include/nds_cycles.h')
    copy(engine/'external/arm-recomp-core/common/runtime_arm_types.h',tools/'include/runtime_arm_types.h')
    for name in ('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll'):
        copy(compiler/name,tools/name)
    notice=engine/'licenses/TinyCC-0.9.27-COPYING.txt'
    copy(notice,tools/'tcc/COPYING')
    return tools


def prebuilt_shards(engine, build, destination, compiler, args, data):
    """Stage compatible compiled code; exclude private snapshots and work files.

    The existing provider produces the source cache while the original image
    runs. Packages receive libraries and a relative index, with no runtime captures.
    """
    source=(args.shard_cache_dir or build/'native-shards').resolve()
    index_path=source/'live-index.json'
    required=args.profile=='release' and data.get('package',{}).get('prebuilt_native_shards',False)
    if not index_path.is_file():
        if required:raise ValueError('This title release requires its runtime-produced native shard cache')
        return 0
    index=json.loads(index_path.read_text(encoding='utf-8-sig'))
    if index.get('rom_sha1')!=data['game']['sha1']:raise ValueError('Native shard cache belongs to another cartridge')
    spec=importlib.util.spec_from_file_location('nds_live_provider',engine/'tools/compile_live_shards.py')
    provider=importlib.util.module_from_spec(spec);spec.loader.exec_module(provider)
    backends={Path(entry.get('dll','')).parent.name for entry in index.get('captures',{}).values() if entry.get('dll')}
    tools=developer_toolchain(engine,build,compiler) if 'tcc' in backends else None
    expected={}
    for backend in sorted(backends & {'gcc','tcc'}):
        expected[backend]=provider.provider_identity(argparse.Namespace(
            compiler=backend,gcc=str(compiler/host.executable('gcc')),
            tcc=str(tools/'tcc'/host.executable('tcc')) if tools else '',
            recompiler=build/'generation/recompiler'/host.executable('nds_recompile'),
            runtime_include=[engine/'recompiler/armv4t',engine/'external/arm-recomp-core/common'],
            generated_opt='-O2',max_function_bytes=512))
    projected={'schema':2,'rom_sha1':data['game']['sha1'],'captures':{}}
    hashes={}
    allowed=('candidate_id','provider_id','generation_id','cpu','page','page_sha1','entries','entry_roots')
    cache=destination/'live-shard-cache'
    for key,entry in sorted(index.get('captures',{}).items()):
        if not entry.get('dll'):continue
        path=Path(entry['dll'])
        if not path.is_absolute():path=source/path
        path=path.resolve();relative=path.relative_to(source)
        if len(relative.parts)!=2 or relative.parts[0] not in expected:
            raise ValueError('Indexed native shard is outside its backend directory')
        if path.suffix.lower()!=host.library_suffix() or path.name.endswith('.stage'+host.library_suffix()):
            raise ValueError('Only completed native code libraries can be staged')
        if entry.get('provider_id')!=expected[relative.parts[0]]:continue
        if not path.is_file():raise ValueError('Indexed native shard is missing')
        target=cache/relative
        if path!=target.resolve():copy(path,target)
        selected={name:entry[name] for name in allowed if name in entry}
        selected['dll']=relative.as_posix()
        projected['captures'][key]=selected
        hashes[relative.as_posix()]=release.sha256(path)
    if required and not hashes:raise ValueError('No native shards match the built provider identity')
    if hashes:
        cache.mkdir(parents=True,exist_ok=True)
        (cache/'live-index.json').write_text(json.dumps(projected,indent=2)+'\n',encoding='utf-8')
        (cache/'shard-manifest.json').write_text(json.dumps(hashes,indent=2)+'\n',encoding='utf-8')
    print(f'[package] staged {len(hashes)} precompiled native shard(s)',flush=True)
    return len(hashes)


def stage(engine, args, packaging=None):
    manifest,data=title.load(args.title);build=args.build_dir.resolve()
    destination=(args.stage_dir or build/'player').resolve()
    if destination.drive.upper()=='C:':raise ValueError('Choose a non-system staging drive')
    if (destination/'overlay_toolchain').exists():
        raise ValueError('Player stage contains old developer tools; choose a fresh --stage-dir')
    destination.mkdir(parents=True,exist_ok=True)
    compiler=args.toolchain_bin.resolve()
    launcher,runner=host.executable('nds-recomp'),host.executable('nds_runner')
    for source,name in [(build/'app'/launcher,launcher),(build/'runner'/runner,runner),
                        (manifest,'game.toml'),(engine/'LICENSE','LICENSE'),(engine/'LICENSE-MIT','LICENSE-MIT'),
                        (engine/'LICENSE-GPL','LICENSE-GPL')]:copy(source,destination/name)
    # recomp-ui stages its selected console artwork and fonts beside the app.
    shutil.copytree(build/'app/assets',destination/'assets',dirs_exist_ok=True)
    libraries=(release.runtime_dll_files(compiler,['SDL3']) if host.WINDOWS else
               elf.runtime_libraries(build,host.tool(compiler,'objdump')))
    for name,source in libraries.items():copy(source,destination/name)
    identity=json.loads((build/'build-identity.json').read_text())
    (destination/'build-identity.json').write_text(json.dumps(identity,indent=2)+'\n',encoding='utf-8')
    prebuilt_shards(engine,build,destination,compiler,args,data)
    for path in destination.rglob('*'):
        if path.is_file():release.validate_name(path.relative_to(destination).as_posix())
    notices.collect(engine,build,destination,compiler,manifest,data,[],
        {'engine':identity['engine'],'packaging_engine':packaging} if packaging else None)
    (destination/'SOURCE.txt').write_text(source_text(identity,packaging,
        firmware=data['game'].get('kind')=='firmware'),encoding='utf-8')
    return destination


def private_stage(engine, args):
    """A fresh stage for one unattended run inside the build tree.

    The game keeps its state beside itself, so the folder of an earlier run
    holds files that no stage may contain.
    """
    destination=args.stage_dir.resolve()
    destination.relative_to(args.build_dir.resolve())
    if destination.exists():shutil.rmtree(destination)
    return stage(engine,args)


def source_text(identity, packaging=None, firmware=False):
    return ('Built from source with the shared ndsrecomp build.\n'
            'Source and pinned dependencies: https://github.com/RetroPortingToolKit/ndsrecomp\n'
            'Engine commit: '+identity['engine']+'\n'+
            ('Packaging engine commit: '+packaging+'\n' if packaging else '')+
            'Title commit: '+identity['title']+'\n'+
            ('Select your original firmware in the launcher; provide the original BIOS pair when asked.\n'
             if firmware else
             'Select your original cartridge in the launcher. No BIOS dump is required.\n'))


def package(engine,args):
    if args.profile!='release':raise ValueError('The packager requires the engine release profile')
    manifest,data=title.load(args.title)
    default_source(engine);default_source(manifest.parent)
    for line in subprocess.check_output(['git','-C',str(engine),'submodule','status','--recursive'],text=True).splitlines():
        if not line.startswith(' '):raise ValueError('Release dependency is not at its source pin')
        default_source(engine/line.split()[1])
    build=args.build_dir.resolve()
    cache=(build/'runner/CMakeCache.txt').read_text()
    for setting in ('NDS_DIAGNOSTIC_RINGS:INTERNAL=OFF','NDS_LEAN_DIAGNOSTICS:BOOL=ON',
                    'NDS_CORE_IPO:BOOL=ON','NDS_PGO_MODE:STRING=USE',
                    'NDS_PGO_REQUIRE_PROFILE:BOOL=ON',
                    'NDS_REVIEW_INTERFACE:INTERNAL=OFF',
                    'NDS_RETAIL_BIOS_BANKS:BOOL=OFF','CMAKE_BUILD_TYPE:STRING=Release'):
        if setting not in cache:
            raise ValueError('Release runner must be optimized, use FreeBIOS and disable all development sampling/rings/listeners')
    identity=json.loads((build/'build-identity.json').read_text())
    if identity['profile']!='release':raise ValueError('Quick artifacts cannot be packaged as a release')
    if not identity.get('ipo') or identity.get('pgo')!='USE':
        raise ValueError('Release artifacts require IPO and trained PGO from the shared build')
    # The engine checkout is the built commit, or newer packaging-only tools.
    packaging=packaging_engine(engine,identity['engine'])
    head=subprocess.check_output(['git','-C',str(manifest.parent),'rev-parse','HEAD'],text=True).strip()
    if identity['title']!=head:raise ValueError('Release artifact source changed: title')
    pinned=subprocess.check_output(['git','-C',str(manifest.parent),'ls-tree','HEAD','ndsrecomp'],text=True).split()
    if len(pinned)<3 or pinned[2]!=identity['engine']:raise ValueError('Title must pin the built engine source commit')
    destination=stage(engine,args,packaging)
    notices.validate(destination)
    return write_package(engine,args,destination)


def write_package(engine, args, destination):
    """Archive one complete stage as this host's player package."""
    if host.WINDOWS:
        # The existing archive validator checks names/private payload and DLL closure.
        return release.archive_stage(destination,args.archive,args.toolchain_bin/'objdump.exe')
    manifest,data=title.load(args.title)
    artwork=data['launcher'].get('boxart')
    return appimage.write(engine,args.build_dir.resolve(),destination,args.archive,data,
                          host.tool(args.toolchain_bin,'objdump'),
                          title.relative(manifest.parent,artwork) if artwork else None)


def package_review(engine, args):
    """Archive an optimized private review without claiming player release eligibility."""
    manifest, _ = title.load(args.title)
    build = args.build_dir.resolve()
    identity = json.loads((build/'build-identity.json').read_text())
    if identity.get('profile') != 'review' or identity.get('pgo') != 'OFF' or not identity.get('ipo'):
        raise ValueError('Private review requires the optimized, non-instrumented review build')
    for directory in ('runner', 'app'):
        values = {}
        for line in (build/directory/'CMakeCache.txt').read_text().splitlines():
            if line.startswith(('#', '//')) or '=' not in line:
                continue
            key, value = line.split('=', 1)
            values[key.split(':', 1)[0]] = value
        if values.get('CMAKE_BUILD_TYPE') != 'Release':
            raise ValueError('Private review requires optimized Release binaries')
        for language in ('C', 'CXX'):
            if '-O3' not in values.get('CMAKE_'+language+'_FLAGS_RELEASE', '').split():
                raise ValueError('Private review requires the established -O3 flags')
        if directory == 'runner':
            expected = {'NDS_CORE_IPO':'ON', 'NDS_PGO_MODE':'OFF',
                        'NDS_DIAGNOSTIC_RINGS':'OFF', 'NDS_LEAN_DIAGNOSTICS':'ON',
                        'NDS_REVIEW_INTERFACE':'ON', 'NDS_RETAIL_BIOS_BANKS':'OFF'}
            if any(values.get(key) != value for key, value in expected.items()):
                raise ValueError('Private review configuration differs from the optimized review profile')
    for source in (engine, manifest.parent):
        if subprocess.check_output(['git','-C',str(source),'status','--porcelain'],text=True).strip():
            raise ValueError('Private review sources must be committed and clean')
    for line in subprocess.check_output(['git','-C',str(engine),'submodule','status','--recursive'],text=True).splitlines():
        if not line.startswith(' '):
            raise ValueError('Private review dependencies must match their source pins')
    head = subprocess.check_output(['git','-C',str(manifest.parent),'rev-parse','HEAD'],text=True).strip()
    pin = subprocess.check_output(['git','-C',str(manifest.parent),'ls-tree','HEAD','ndsrecomp'],text=True).split()
    if head != identity['title'] or len(pin) < 3 or pin[2] != identity['engine']:
        raise ValueError('Private review title must match the compiled source and engine pin')
    packaging = packaging_engine(engine, identity['engine'])
    destination = stage(engine, args, packaging)
    marker = {'purpose':'private-review', 'release_eligible':False,
              'compiled_source':identity, 'packaging_engine':packaging,
              'configuration':'optimized Release, IPO, PGO off, private review interface'}
    (destination/'private-review.json').write_text(json.dumps(marker,indent=2)+'\n',encoding='utf-8')
    notices.validate(destination)
    digest = write_package(engine,args,destination)
    report = {**marker, 'archive':args.archive.name, 'archive_sha256':digest,
              'archive_bytes':args.archive.stat().st_size,
              'checks':{'optimized_configuration':True,'compiled_source_pins':True,
                        'notices':True,'runtime_dependency_closure':True,'archive_integrity':True},
              'members':sorted(path.relative_to(destination).as_posix()
                               for path in destination.rglob('*') if path.is_file())}
    args.archive.with_suffix('.package-report.json').write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
    return digest
