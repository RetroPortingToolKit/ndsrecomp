"""Shared application staging, existing live-provider payload and releases."""
from pathlib import Path
import json
import shutil
import subprocess
import urllib.request
import zipfile
from . import release, title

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


def live_provider(engine, build, stage, compiler):
    tools=stage/'overlay_toolchain';cache=build/'downloads';cache.mkdir(parents=True,exist_ok=True)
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
    copy(engine/'external/arm-recomp-core/common/runtime_arm_types.h',tools/'include/runtime_arm_types.h')
    for name in ('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll'):
        copy(compiler/name,tools/name)
    notice=engine/'licenses/TinyCC-0.9.27-COPYING.txt'
    copy(notice,tools/'tcc/COPYING')


def stage(engine, args):
    manifest,data=title.load(args.title);build=args.build_dir.resolve()
    destination=(args.stage_dir or build/'player').resolve()
    if destination.drive.upper()=='C:':raise ValueError('Choose a non-system staging drive')
    destination.mkdir(parents=True,exist_ok=True)
    compiler=args.toolchain_bin.resolve()
    for source,name in [(build/'app/nds-recomp.exe','nds-recomp.exe'),(build/'runner/nds_runner.exe','nds_runner.exe'),
                        (manifest,'game.toml'),(engine/'LICENSE','LICENSE'),(engine/'LICENSE-MIT','LICENSE-MIT'),
                        (engine/'LICENSE-GPL','LICENSE-GPL')]:copy(source,destination/name)
    # recomp-ui stages its selected console artwork and fonts beside the app.
    shutil.copytree(build/'app/assets',destination/'assets',dirs_exist_ok=True)
    for name,source in release.runtime_dll_files(compiler,['SDL3']).items():copy(source,destination/name)
    boost_notice=build/'dependencies/boost_1_85_0/LICENSE_1_0.txt'
    if boost_notice.is_file():copy(boost_notice,destination/'licenses/Boost.txt')
    for dependency in (engine/'external').iterdir():
        if not dependency.is_dir():continue
        for name in ('LICENSE','LICENSE.txt','LICENSE-SCOPE.md','UPSTREAM.md'):
            if (dependency/name).is_file():copy(dependency/name,destination/'licenses'/dependency.name/name)
    for name in ('gcc-libs','SDL3','libiconv','libwinpthread'):
        notices=compiler.parent/'share/licenses'/name
        if notices.is_dir():
            for notice in notices.rglob('*'):
                if notice.is_file():copy(notice,destination/'licenses'/name/notice.relative_to(notices))
    for source in (engine/'external/dynarmic/externals').glob('*/LICENSE*'):
        if source.is_file():copy(source,destination/'licenses/dynarmic-externals'/source.parent.name/source.name)
    # Title-specific component credits/notices are data, never a private packager.
    for source in data.get('package',{}).get('notices',[]):
        path=title.relative(manifest.parent,source);copy(path,destination/'licenses'/path.name)
    identity=json.loads((build/'build-identity.json').read_text())
    (destination/'build-identity.json').write_text(json.dumps(identity,indent=2)+'\n',encoding='utf-8')
    live_provider(engine,build,destination,compiler)
    (destination/'SOURCE.txt').write_text(
        'Built from source with the shared ndsrecomp build.\n'
        'Source and pinned dependencies: https://github.com/RetroPortingToolKit/ndsrecomp\n'
        'Engine commit: '+identity['engine']+'\nTitle commit: '+identity['title']+'\n'
        'Select your original cartridge in the launcher. No BIOS dump is required.\n',encoding='utf-8')
    return destination


def package(engine,args):
    if args.profile!='release':raise ValueError('The packager requires the engine release profile')
    manifest,data=title.load(args.title)
    default_source(engine);default_source(manifest.parent)
    for line in subprocess.check_output(['git','-C',str(engine),'submodule','status','--recursive'],text=True).splitlines():
        if not line.startswith(' '):raise ValueError('Release dependency is not at its source pin')
        default_source(engine/line.split()[1])
    build=args.build_dir.resolve()
    cache=(build/'runner/CMakeCache.txt').read_text()
    if 'NDS_DIAGNOSTIC_RINGS:INTERNAL=OFF' not in cache or 'CMAKE_BUILD_TYPE:STRING=Release' not in cache:
        raise ValueError('Release runner must be optimized with diagnostic rings/listener disabled')
    identity=json.loads((build/'build-identity.json').read_text())
    if identity['profile']!='release':raise ValueError('Quick artifacts cannot be packaged as a release')
    for repo,key in [(engine,'engine'),(manifest.parent,'title')]:
        head=subprocess.check_output(['git','-C',str(repo),'rev-parse','HEAD'],text=True).strip()
        if identity[key]!=head:raise ValueError(f'Release artifact source changed: {key}')
    pinned=subprocess.check_output(['git','-C',str(manifest.parent),'ls-tree','HEAD','ndsrecomp'],text=True).split()
    if len(pinned)<3 or pinned[2]!=identity['engine']:raise ValueError('Title must pin the built engine source commit')
    destination=stage(engine,args)
    # The existing archive validator checks names/private payload and DLL closure.
    return release.archive_stage(destination,args.archive,args.toolchain_bin/'objdump.exe',embedded_python=True)
