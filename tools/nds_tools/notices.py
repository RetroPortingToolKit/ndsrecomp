"""Attribute the actual player payload and require its licence texts."""
import hashlib
import json
from pathlib import Path
import shutil
import zipfile

from . import elf, host, linux_notices, python_notices, static_notices
from .release import sha256

PE_SUFFIXES = {'.exe', '.dll', '.pyd'}
FONT_SUFFIXES = {'.ttf', '.otf', '.ttc', '.woff', '.woff2'}
IMAGE_SUFFIXES = {'.png', '.tga', '.jpg', '.jpeg', '.webp', '.bmp', '.svg'}


def is_native(path):
    return path.suffix.lower() in PE_SUFFIXES or elf.is_elf(path)


def collect(engine, build, stage, compiler, manifest, data, bundles, recorded=None):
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
    external = engine/'external'
    # shared-cores groups independent projects. Keep each one's licence,
    # including the nested toolchain used by the platform helpers.
    shared = external/'shared-cores'
    dependencies = [p for p in external.iterdir() if p.is_dir() and p != shared]
    dependencies.extend(p for p in shared.iterdir() if p.is_dir())
    dependencies.append(shared/'recomp-platform-core'/'toolchains')
    for dependency in sorted(dependencies):
        candidates = [dependency/name for name in ('LICENSE', 'LICENSE.txt')]
        licence = next((p for p in candidates if p.is_file()), None)
        if licence is None:
            raise ValueError(f'Dependency has no licence: {dependency.name}')
        project.append(text(licence, licence.relative_to(external).as_posix()))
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

    # A stage holds the programs of one system: ELF for Linux, else Windows PEs.
    linux = any(elf.is_elf(path) for path in stage.rglob('*') if path.is_file())
    if linux:
        system = linux_notices.Attribution(text)
        runtime_notices = system.runtime(compiler/'gcc')
        libraries = elf.runtime_libraries(build, host.tool(compiler, 'objdump'))
        prefix, owners, static_evidence, archives, crt, mingw_static = None, {}, {}, {}, None, []
    else:
        prefix, owners, static_evidence, archives, crt, mingw_static = _mingw(stage, output, compiler, text, texts, packages)
    original_bundles = {}
    bundle_sources = {}
    python_root, static_root = root/'python', root/'static'
    python_catalog = python_notices.load_catalog(python_root)
    python_payloads = {}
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
            embedded_python = any(Path(name).name.lower().startswith('python3') and
                                  Path(name).suffix.lower() == '.dll' for name in package.namelist())
        distribution = python_notices.distribution(python_catalog, digest)
        if embedded_python and distribution is None:
            raise ValueError(f'Embedded Python distribution is not in the reviewed notice catalog: {archive.name}')
        if distribution is not None:
            plan = python_notices.plan(stage/relative, distribution, python_catalog, stage/licence, python_root)
            python_payloads[relative] = {
                name: (components, [notice if key == 'bundle' else
                                    text(python_root/key, 'third-party/python/'+key) for key in keys])
                for name, (components, keys) in plan.items()}

    programs = {
        'nds-recomp': build/'app/nds-recomp',
        'nds_runner': build/'runner/nds_runner',
    } if linux else {
        'nds-recomp.exe': build/'app/nds-recomp.exe',
        'nds_runner.exe': build/'runner/nds_runner.exe',
    }
    shards = stage/'live-shard-cache/shard-manifest.json'
    generated = json.loads(shards.read_text()) if shards.is_file() else {}
    ui_assets = engine/'third_party/recomp-ui/assets'
    artwork = {sha256(p) for folder in (ui_assets/'common/img', ui_assets/'consoles/nds')
               for p in folder.rglob('*') if p.is_file() and p.suffix.lower() in IMAGE_SUFFIXES}
    ui_notice = 'licenses/recomp-ui.txt'
    static_catalog = static_notices.load_catalog(static_root)
    static_records = {}

    def static_texts(relative, data):
        """Notices for third-party code found inside one shipped PE."""
        names, result = [], []
        for name, entry in static_notices.third_party(data, relative, engine, build, static_catalog, static_root):
            names.append(name)
            for notice in entry['notices']:
                if 'file' in notice:
                    result.append(text(static_root/notice['file'], 'third-party/static/'+notice['file']))
                    continue
                staged = stage/notice['staged']
                if notice['staged'] not in texts or not staged.is_file():
                    raise ValueError(f'{relative}: {name} notice is not staged: {notice["staged"]}')
                if 'sha256_lf' in notice and static_notices.lf_sha256(staged) != notice['sha256_lf']:
                    raise ValueError(f'{relative}: {name} notice differs from its upstream text: {notice["staged"]}')
                if 'contains' in notice and notice['contains'].encode('utf-8') not in \
                        staged.read_bytes().replace(b'\r\n', b'\n'):
                    raise ValueError(f'{relative}: {name} notice lacks its licence text: {notice["staged"]}')
                result.append(notice['staged'])
        return names, result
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
        elif linux and elf.is_elf(path):
            digest = sha256(path)
            if relative in libraries and digest == sha256(libraries[relative]):
                owner, notices = system.owner(libraries[relative])
            else:
                if relative in programs and digest == sha256(programs[relative]):
                    owner = 'ndsrecomp build'
                elif relative.startswith('live-shard-cache/') and generated.get(
                        relative.removeprefix('live-shard-cache/')) == digest:
                    owner = 'compiled native game code'
                else:
                    raise ValueError(f'Binary has no exact licence attribution: {relative}')
                components, keys = static_texts(relative, path.read_bytes())
                if components:
                    static_records[relative] = {'third_party': components}
                notices = list(dict.fromkeys([*project, *runtime_notices, *keys]))
        elif suffix in PE_SUFFIXES:
            digest = sha256(path)
            source = compiler/path.name
            mingw = True
            payload = next((prefix_ for prefix_ in python_payloads
                            if relative.startswith(prefix_.rstrip('/')+'/')), None)
            attributed_package = source.is_file() and digest == sha256(source)
            if attributed_package:
                package = owners[prefix.name+'/bin/'+path.name][0]
                notices, owner = packages[package], package
            elif relative in programs and digest == sha256(programs[relative]):
                notices, owner = project, 'ndsrecomp build'
            elif relative.startswith('live-shard-cache/') and generated.get(
                    relative.removeprefix('live-shard-cache/')) == digest:
                notices, owner = project, 'compiled native game code'
            elif relative in original_bundles and original_bundles[relative][0] == digest:
                notices, owner = [original_bundles[relative][1]], 'pinned tool distribution'
                mingw = static_notices.MINGW_MARKER in path.read_bytes()
            else:
                raise ValueError(f'Binary has no exact licence attribution: {relative}')
            extra, static = [], {}
            if mingw:
                # crt2.o/libmingw*.a and libgcc/libgcc_eh are in every MinGW program.
                extra += [crt, *mingw_static]
            for library in static_evidence.get(relative, {}):
                extra += packages[owners[archives[library]][0]]
            if static_evidence.get(relative):
                static['toolchain'] = static_evidence[relative]
            if payload is not None:
                name = relative[len(payload.rstrip('/'))+1:]
                if name not in python_payloads[payload]:
                    raise ValueError(f'Embedded Python module has no reviewed notice entry: {relative}')
                components, keys = python_payloads[payload][name]
                extra += keys
                static['python_components'] = components
            elif not attributed_package:
                components, keys = static_texts(relative, path.read_bytes())
                extra += keys
                if components:
                    static['third_party'] = components
            if static:
                static_records[relative] = static
            notices = list(dict.fromkeys([*notices, *extra]))
        if notices is not None:
            records[relative] = dict(sha256=digest, owner=owner, notices=notices)
    for payload, modules in python_payloads.items():
        for name, (components, keys) in modules.items():
            relative = (Path(payload)/name).as_posix()
            if '!' in name or Path(name).suffix.lower() in PE_SUFFIXES:
                continue
            records[relative] = dict(sha256=sha256(stage/relative), owner='pinned tool distribution',
                                     notices=keys)
            static_records[relative] = dict(python_components=components)
    toolchain = dict(linux_packages=system.packages) if linux else dict(windows_packages=packages)
    receipt = dict(schema=2, files=records, texts=texts, **toolchain, tool_archives=bundle_sources,
                   static_runtime=runtime_notices if linux else crt, static_code=static_records,
                   upstream_texts=catalog['texts'],
                   static_upstream_texts=static_catalog['texts'], python_upstream_texts=python_catalog['texts'])
    if recorded:
        # Packaged by newer packaging-only tools: the built engine and the tools commit.
        receipt.update(recorded)
    (output/'SOURCES.json').write_text(json.dumps(receipt, indent=2)+'\n', encoding='utf-8')
    validate(stage)
    return receipt


def _mingw(stage, output, compiler, text, texts, packages):
    """Owners of the MinGW toolchain files inside a Windows stage."""
    # Read the selected toolchain's installed package file lists. Attribution
    # follows the actual owner, rather than a list of expected DLL names.
    prefix = compiler.parent
    database = prefix.parent/'var/lib/pacman/local'
    installed = {}
    for entry in sorted(database.iterdir()):
        if (entry/'files').is_file() and (entry/'desc').is_file():
            installed[entry.name] = (_fields(entry/'desc'), entry/'files')
    wanted = {prefix.name+'/include/_mingw.h'} | {prefix.name+'/'+name for name in static_notices.STATIC_CRT}
    package_dlls = set()
    for path in stage.rglob('*'):
        if path.is_file() and path.suffix.lower() in PE_SUFFIXES:
            source = compiler/path.name
            if source.is_file() and sha256(source) == sha256(path):
                wanted.add(prefix.name+'/bin/'+path.name)
                package_dlls.add(path)
    # Statically linked toolchain code: libgcc/libgcc_eh in every MinGW
    # program (the driver's -lgcc -lgcc_eh), and any other toolchain library
    # whose marker bytes or COFF symbols a shipped PE carries.
    static_evidence = {}
    for path in sorted(stage.rglob('*')):
        if (path.is_file() and path.suffix.lower() in PE_SUFFIXES and path not in package_dlls
                and not path.is_relative_to(output)):
            found = static_notices.toolchain_evidence(path.read_bytes())
            if found:
                static_evidence[path.relative_to(stage).as_posix()] = found
    driver = prefix.name+'/bin/gcc.exe'
    gcc_files = [files for _, files in installed.values() if driver in files.read_text(encoding='utf-8').splitlines()]
    if len(gcc_files) != 1:
        raise ValueError(f'Cannot attribute the compiler driver: {driver}')
    gcc_listing = gcc_files[0].read_text(encoding='utf-8').splitlines()
    always = []
    for leaf in static_notices.ALWAYS_LINKED_GCC:
        matches = [name for name in gcc_listing if name.startswith(prefix.name+'/lib/gcc/')
                   and name.rsplit('/', 1)[-1] == leaf]
        if len(matches) != 1:
            raise ValueError(f'Cannot attribute statically linked toolchain library: {leaf}')
        always.append(matches[0])
    wanted.update(always)
    archives = {library: prefix.name+'/'+archive for library, archive, _, _ in static_notices.STATIC_LIBRARIES}
    for found in static_evidence.values():
        wanted.update(archives[library] for library in found)
    owners = {}
    for package, (_, listing) in installed.items():
        files = listing.read_text(encoding='utf-8').splitlines()
        for name in wanted.intersection(files):
            if name in owners:
                raise ValueError(f'Ambiguous toolchain package: {name}')
            owners[name] = (package, files)
    if wanted != owners.keys():
        raise ValueError(f'Unattributed toolchain files: {sorted(wanted-owners.keys())}')
    for package, files in owners.values():
        if package in packages:
            continue
        licences = _licence_files(prefix, package, files, installed)
        if not licences:
            raise ValueError(f'Installed package has no licence texts: {package}')
        packages[package] = [text(prefix.parent/name, 'windows/'+name.split('/share/licenses/', 1)[1])
                             for name in licences]
    crt = 'licenses/windows/crt/COPYING.MinGW-w64-runtime.txt'
    if crt not in texts:
        raise ValueError('Static MinGW-w64 runtime notice is missing')
    mingw_static = list(dict.fromkeys(
        name for archive in [prefix.name+'/lib/crt2.o', *always] for name in packages[owners[archive][0]]))
    return prefix, owners, static_evidence, archives, crt, mingw_static


def _fields(path):
    """%KEY% blocks of a pacman desc file."""
    result, key = {}, None
    for line in Path(path).read_text(encoding='utf-8').splitlines():
        if len(line) > 2 and line[0] == line[-1] == '%':
            key = line.strip('%')
            result[key] = []
        elif not line:
            key = None
        elif key:
            result[key].append(line)
    return result


def _licence_files(prefix, package, files, installed):
    """A package's installed licence texts, else those of its split sibling.

    MSYS2 splits one source package into several binary packages and only one
    of them carries the shared texts (for GCC: gcc-libs). A sibling must have
    the same base package and the exact same version.
    """
    def own(listing):
        return [name for name in listing if name.startswith(prefix.name+'/share/licenses/')
                and not name.endswith('/')]
    if own(files):
        return own(files)
    description = installed[package][0]
    base = (description.get('BASE') or description['NAME'])[0]
    for other, (fields, listing) in installed.items():
        if (other != package and (fields.get('BASE') or fields['NAME'])[0] == base
                and fields['VERSION'] == description['VERSION']):
            texts = own(listing.read_text(encoding='utf-8').splitlines())
            if texts:
                return texts
    return []


def validate(stage):
    """Reject a missing notice or a changed/unattributed shipped file."""
    stage = Path(stage)
    receipt = json.loads((stage/'licenses/SOURCES.json').read_text())
    for relative, digest in receipt['texts'].items():
        if not (stage/relative).is_file() or sha256(stage/relative) != digest:
            raise ValueError(f'Missing or changed licence text: {relative}')
    for relative, record in receipt['files'].items():
        if not (stage/relative).is_file() or sha256(stage/relative) != record['sha256']:
            raise ValueError(f'Recorded payload is missing or changed: {relative}')
        if not record['notices'] or any(name not in receipt['texts'] for name in record['notices']):
            raise ValueError(f'Incomplete notices: {relative}')
    for relative, static in receipt.get('static_code', {}).items():
        if relative not in receipt['files']:
            raise ValueError(f'Statically linked code has no payload record: {relative}')
    for path in stage.rglob('*'):
        if not path.is_file() or path.is_relative_to(stage/'licenses'):
            continue
        if path.suffix.lower() not in FONT_SUFFIXES | IMAGE_SUFFIXES and not is_native(path):
            continue
        relative = path.relative_to(stage).as_posix()
        record = receipt['files'].get(relative)
        if record is None or record['sha256'] != sha256(path):
            raise ValueError(f'Unattributed or changed payload: {relative}')
        if not record['notices'] or any(name not in receipt['texts'] for name in record['notices']):
            raise ValueError(f'Incomplete notices: {relative}')
