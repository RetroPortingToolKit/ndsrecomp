"""Notices for the native code inside the shipped embedded Python; fail closed.

Ported from snesrecomp tools/release/helper_notices.py for an unpacked
python.org embeddable distribution. The player package ships it so that
nds_runner.exe can run overlay_toolchain/compile_live_shards.py, the live
overlay provider that recompiles uncovered guest code into native shards.

tools/notices/python/SOURCES.json names the reviewed distribution (archive
SHA-256), every native file in it with its full SHA-256, the version evidence
(bytes in the file), the components it contains and the licence texts of
each. A native file (or zip member) with no entry, a changed hash, missing
evidence, a library family no listed component covers, or a missing or
changed text stops packaging.
"""
import hashlib
import io
import json
from pathlib import Path
import re
import zipfile

from .release import sha256

CATALOG = Path(__file__).resolve().parents[1]/'notices/python'
NATIVE_SUFFIXES = ('.pyd', '.dll', '.exe', '.so')


def load_catalog(root=CATALOG):
    return json.loads((Path(root)/'SOURCES.json').read_text(encoding='utf-8'))


def distribution(catalog, archive_sha256):
    return next((entry for entry in catalog['distributions'].values()
                 if entry['archive_sha256'] == archive_sha256), None)


def native_files(root):
    """(relative name, bytes) of every native file below root, zip members included."""
    root = Path(root)
    for path in sorted(root.rglob('*')):
        if not path.is_file():
            continue
        name = path.relative_to(root).as_posix()
        data = path.read_bytes()
        if name.lower().endswith(NATIVE_SUFFIXES) or data[:2] == b'MZ':
            yield name, data
        elif data[:4] == b'PK\x03\x04':
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                for member in archive.namelist():
                    inner = archive.read(member)
                    if member.lower().endswith(NATIVE_SUFFIXES) or inner[:2] == b'MZ':
                        yield name+'!'+member, inner


def plan(root, entry, catalog, bundle_notice, catalog_root=CATALOG):
    """{module: (components, [notice keys])} for one unpacked distribution.

    A notice key is either a committed text file name or 'bundle' (the
    distribution's own licence file, staged by the caller). Raises listing
    every problem.
    """
    problems, result = [], {}
    bundle_text = Path(bundle_notice).read_bytes() if Path(bundle_notice).is_file() else b''
    if hashlib.sha256(bundle_text).hexdigest() != entry['licence_sha256']:
        problems.append(f'distribution licence differs from the reviewed one: {entry["licence"]}')

    def notices(name, components):
        keys = []
        for component in components:
            meta = catalog['components'][component]
            if not meta['notices'] and not meta.get('no_notice_reason'):
                problems.append(f'{name}: component {component} has no notice and no recorded reason')
            for notice in meta['notices']:
                if 'bundle' in notice:
                    text, key = bundle_text, 'bundle'
                else:
                    key = notice['file']
                    source = Path(catalog_root)/key
                    reviewed = catalog['texts'].get(key)
                    if reviewed is None or not source.is_file() or sha256(source) != reviewed['sha256']:
                        problems.append(f'{name}: committed notice differs from its provenance: {key}')
                        continue
                    text = source.read_bytes()
                if 'contains' in notice and notice['contains'].encode('utf-8') not in text:
                    problems.append(f'{name}: notice {key} lacks the {component} text')
                    continue
                if key not in keys:
                    keys.append(key)
        return keys

    for name, data in native_files(root):
        module = entry['modules'].get(name)
        digest = hashlib.sha256(data).hexdigest()
        if module is None:
            problems.append(f'{name}: native module with no reviewed entry (sha256 {digest})')
            continue
        if digest != module['sha256']:
            problems.append(f'{name}: not the reviewed build (sha256 {digest})')
            continue
        for pattern in module['evidence']:
            if not re.search(pattern.encode('latin-1'), data):
                problems.append(f'{name}: version evidence {pattern!r} missing')
        listed = set()
        for component in module['components']:
            listed.update(catalog['components'][component].get('families', ()))
        for family, patterns in catalog['families'].items():
            if family not in listed and any(re.search(p.encode('latin-1'), data) for p in patterns):
                problems.append(f'{name}: contains {family} code that maps to no notice')
        result[name] = (list(module['components']), notices(name, module['components']))
    for name, meta in entry.get('other_files', {}).items():
        path = Path(root)/name
        if not path.is_file():
            continue
        if sha256(path) != meta['sha256']:
            problems.append(f'{name}: not the reviewed file (sha256 {sha256(path)})')
            continue
        result[name] = (list(meta['components']), notices(name, meta['components']))
    if problems:
        raise ValueError('Refusing packaging, embedded Python notices are incomplete:\n  '+'\n  '.join(problems))
    return result
