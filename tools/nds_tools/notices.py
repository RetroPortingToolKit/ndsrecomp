"""Attribute the actual Windows payload and require its licence texts."""
import hashlib
import json
from pathlib import Path
import shutil
import zipfile

from .release import sha256

PE_SUFFIXES = {'.exe', '.dll', '.pyd'}
FONT_SUFFIXES = {'.ttf', '.otf', '.ttc', '.woff', '.woff2'}
IMAGE_SUFFIXES = {'.png', '.tga', '.jpg', '.jpeg', '.webp', '.bmp', '.svg'}


def collect(engine, build, stage, compiler, manifest, data, bundles):
    engine, build, stage, compiler = map(Path, (engine, build, stage, compiler))
    root = engine/'tools/notices'
    catalog = json.loads((root/'catalog.json').read_text())
    output = stage/'licenses'
    records, texts, packages = {}, {}, {}

    def text(source, name):
        source = Path(source)
        if not source.is_file() or not source.stat().st_size:
            raise ValueError(f'Missing required licence text: {source}')
        target = output/name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        relative = target.relative_to(stage).as_posix()
        texts[relative] = sha256(target)
        return relative

    def catalog_text(name):
        source = root/name
        if sha256(source) != catalog['texts'][name]['sha256']:
            raise ValueError(f'Licence text differs from pinned upstream: {name}')
        return text(source, 'third-party/'+name)

    project = [text(engine/name, name) for name in
               ('LICENSE', 'LICENSE-MIT', 'LICENSE-GPL', 'THIRD_PARTY_ATTRIBUTION.md')]
    for dependency in sorted((engine/'external').iterdir()):
        if not dependency.is_dir():
            continue
        candidates = [dependency/name for name in ('LICENSE', 'LICENSE.txt')]
        licence = next((p for p in candidates if p.is_file()), None)
        if licence is None:
            raise ValueError(f'Dependency has no licence: {dependency.name}')
        project.append(text(licence, dependency.name+'/'+licence.name))
    required = {
        'freebios.txt': engine/'third_party/freebios/LICENSE.txt',
        'recomp-ui.txt': engine/'third_party/recomp-ui/LICENSE',
        'imgui.txt': engine/'third_party/recomp-ui/src/third_party/imgui/LICENSE.txt',
        'libslirp.txt': engine/'runner/vendor/melonds/net/libslirp/COPYRIGHT',
        'Boost.txt': build/'dependencies/boost_1_85_0/LICENSE_1_0.txt',
        'launcher-fonts.txt': engine/'third_party/recomp-ui/assets/common/fonts/NOTICE.md',
        'launcher-images.txt': engine/'third_party/recomp-ui/assets/common/img/NOTICE.md',
    }
    for name, source in required.items():
        project.append(text(source, name))
    for dependency in (engine/'external/dynarmic/externals').iterdir():
        if dependency.name not in {'fmt', 'mcl', 'robin-map', 'xbyak', 'zycore', 'zydis'}:
            continue
        licences = sorted(p for p in dependency.iterdir() if p.is_file()
                          and p.name.startswith(('LICENSE', 'COPYING', 'COPYRIGHT')))
        if not licences:
            raise ValueError(f'Dynarmic dependency has no licence: {dependency.name}')
        project += [text(p, 'dynarmic-externals/'+dependency.name+'/'+p.name) for p in licences]
    for source in data.get('package', {}).get('notices', []):
        from .title import relative
        path = relative(manifest.parent, source)
        text(path, 'title/'+path.name)
    artwork_notices = {}
    for name, entry in data.get('package', {}).get('asset_notices', {}).items():
        from .title import relative
        source = relative(manifest.parent, entry['source'])
        notice = relative(manifest.parent, entry['notice'])
        if Path(name).suffix.lower() not in IMAGE_SUFFIXES:
            raise ValueError(f'Unsupported title artwork: {name}')
        artwork_notices[name] = (sha256(source), text(notice, 'title/'+entry['notice']))

    # Read the selected toolchain's installed package file lists. Attribution
    # follows the actual owner, rather than a list of expected DLL names.
    prefix = compiler.parent
    database = prefix.parent/'var/lib/pacman/local'
    wanted = {prefix.name+'/lib/crt2.o', prefix.name+'/include/_mingw.h'}
    for path in stage.rglob('*'):
        if path.is_file() and path.suffix.lower() in PE_SUFFIXES:
            source = compiler/path.name
            if source.is_file() and sha256(source) == sha256(path):
                wanted.add(prefix.name+'/bin/'+path.name)
    owners = {}
    for entry in sorted(database.iterdir()):
        listing = entry/'files'
        if not listing.is_file():
            continue
        files = listing.read_text(encoding='utf-8').splitlines()
        for name in wanted.intersection(files):
            if name in owners:
                raise ValueError(f'Ambiguous toolchain package: {name}')
            owners[name] = (entry.name, files)
    if wanted != owners.keys():
        raise ValueError(f'Unattributed toolchain files: {sorted(wanted-owners.keys())}')
    for package, files in owners.values():
        if package in packages:
            continue
        licences = [name for name in files if name.startswith(prefix.name+'/share/licenses/')
                    and not name.endswith('/')]
        if not licences:
            raise ValueError(f'Installed package has no licence texts: {package}')
        packages[package] = [text(prefix.parent/name, 'windows/'+name.split('/share/licenses/', 1)[1])
                             for name in licences]
    crt = 'licenses/windows/crt/COPYING.MinGW-w64-runtime.txt'
    if crt not in texts:
        raise ValueError('Static MinGW-w64 runtime notice is missing')
    original_bundles = {}
    bundle_sources = {}
    for archive, digest, relative, licence in bundles:
        if sha256(archive) != digest:
            raise ValueError(f'Bundled tool archive identity differs: {archive.name}')
        notice = text(stage/licence, 'tools/'+Path(licence).parent.name+'/'+Path(licence).name)
        bundle_sources[archive.name] = dict(sha256=digest, stage_prefix=relative, notice=notice)
        with zipfile.ZipFile(archive) as package:
            member = Path(licence).relative_to(relative).as_posix()
            if member in package.namelist() and hashlib.sha256(package.read(member)).hexdigest() != sha256(stage/licence):
                raise ValueError(f'Bundled tool licence differs from its source: {licence}')
            for name in package.namelist():
                if Path(name).suffix.lower() in PE_SUFFIXES:
                    original_bundles[(Path(relative)/name).as_posix()] = (
                        hashlib.sha256(package.read(name)).hexdigest(), notice)

    programs = {
        'nds-recomp.exe': build/'app/nds-recomp.exe',
        'nds_runner.exe': build/'runner/nds_runner.exe',
        'overlay_toolchain/nds_recompile.exe': build/'generation/recompiler/nds_recompile.exe',
    }
    shards = stage/'live-shard-cache/shard-manifest.json'
    generated = json.loads(shards.read_text()) if shards.is_file() else {}
    ui_assets = engine/'third_party/recomp-ui/assets'
    artwork = {sha256(p) for folder in (ui_assets/'common/img', ui_assets/'consoles/nds')
               for p in folder.rglob('*') if p.is_file() and p.suffix.lower() in IMAGE_SUFFIXES}
    ui_notice = 'licenses/recomp-ui.txt'
    for path in sorted(stage.rglob('*')):
        if not path.is_file() or path.is_relative_to(output):
            continue
        relative = path.relative_to(stage).as_posix()
        suffix = path.suffix.lower()
        digest = None
        notices = None
        owner = None
        if suffix in FONT_SUFFIXES or path.name in catalog['images']:
            entry = catalog['fonts' if suffix in FONT_SUFFIXES else 'images'].get(path.name)
            digest = sha256(path)
            if entry is None or digest != entry['sha256']:
                raise ValueError(f'Asset has no exact licence attribution: {relative}')
            notices = [catalog_text(name) for name in entry['texts']]
            owner = entry['family']
        elif suffix in IMAGE_SUFFIXES:
            digest = sha256(path)
            declared = artwork_notices.get(relative)
            if declared is not None and declared[0] == digest:
                notices, owner = [declared[1]], 'title-declared artwork'
            elif digest in artwork:
                notices, owner = [ui_notice], 'recomp-ui artwork'
            else:
                raise ValueError(f'Image has no source licence attribution: {relative}')
        elif suffix in PE_SUFFIXES:
            digest = sha256(path)
            source = compiler/path.name
            mingw = True
            if source.is_file() and digest == sha256(source):
                package = owners[prefix.name+'/bin/'+path.name][0]
                notices, owner = packages[package], package
            elif relative in programs and digest == sha256(programs[relative]):
                notices, owner = project, 'ndsrecomp build'
            elif relative.startswith('live-shard-cache/') and generated.get(
                    relative.removeprefix('live-shard-cache/')) == digest:
                notices, owner = project, 'compiled native game code'
            elif relative in original_bundles and original_bundles[relative][0] == digest:
                notices, owner = [original_bundles[relative][1]], 'pinned tool distribution'
                mingw = b'Mingw-w64 runtime failure:' in path.read_bytes()
            else:
                raise ValueError(f'Binary has no exact licence attribution: {relative}')
            notices = list(dict.fromkeys([*notices, *([crt] if mingw else [])]))
        if notices is not None:
            records[relative] = dict(sha256=digest, owner=owner, notices=notices)
    receipt = dict(schema=1, files=records, texts=texts, windows_packages=packages, tool_archives=bundle_sources,
                   static_runtime=crt, upstream_texts=catalog['texts'])
    (output/'SOURCES.json').write_text(json.dumps(receipt, indent=2)+'\n', encoding='utf-8')
    validate(stage)
    return receipt


def validate(stage):
    """Reject a missing notice or a changed/unattributed shipped file."""
    stage = Path(stage)
    receipt = json.loads((stage/'licenses/SOURCES.json').read_text())
    for relative, digest in receipt['texts'].items():
        if not (stage/relative).is_file() or sha256(stage/relative) != digest:
            raise ValueError(f'Missing or changed licence text: {relative}')
    for path in stage.rglob('*'):
        if not path.is_file() or path.is_relative_to(stage/'licenses'):
            continue
        if path.suffix.lower() not in PE_SUFFIXES | FONT_SUFFIXES | IMAGE_SUFFIXES:
            continue
        relative = path.relative_to(stage).as_posix()
        record = receipt['files'].get(relative)
        if record is None or record['sha256'] != sha256(path):
            raise ValueError(f'Unattributed or changed payload: {relative}')
        if not record['notices'] or any(name not in receipt['texts'] for name in record['notices']):
            raise ValueError(f'Incomplete notices: {relative}')
