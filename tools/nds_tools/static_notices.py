"""Code statically linked into shipped programs, found by its bytes; fail closed.

Ported from snesrecomp tools/release/windows_notices.py. Two classes:

* Toolchain libraries. The GCC driver always links the MinGW-w64 startup
  objects plus libgcc and libgcc_eh into a MinGW program. Other toolchain
  libraries (winpthreads, libstdc++, libgomp, libquadmath, libatomic) are in a
  PE only when it carries their marker bytes or defines one of their COFF
  symbols. Import thunks (a symbol that also has an ``__imp_`` entry) belong
  to a DLL import, not to static code, and are not evidence.
* Third-party code. tools/notices/static/SOURCES.json names every library
  family the scan knows, the reviewed components of each family with the
  version evidence (bytes in the PE and/or pinned source files) and the
  licence texts that cover them. A family found in a PE with no matching
  reviewed component, a changed source pin, a missing or changed text, or an
  expected release component that the scan cannot see stops packaging.
"""
import json
from pathlib import Path
import re

from .release import sha256

CATALOG = Path(__file__).resolve().parents[1]/'notices/static'

STATIC_CRT = ('lib/crt2.o', 'lib/dllcrt2.o', 'lib/libmingw32.a', 'lib/libmingwex.a')
ALWAYS_LINKED_GCC = ('libgcc.a', 'libgcc_eh.a')
MINGW_MARKER = b'Mingw-w64 runtime failure:'

# (library, archive below the toolchain prefix, marker bytes, COFF symbol pattern)
STATIC_LIBRARIES = (
    ('winpthreads', 'lib/libwinpthread.a', (b'mingw-w64-libraries/winpthreads/src/',),
     r'^(pthread_(create|join|mutex_lock|once|cond_wait|key_create)|nanosleep|clock_gettime)$'),
    ('libstdc++', 'lib/libstdc++.a', (b'St9exception', b'N9__gnu_cxx', b'__gnu_cxx::'),
     r'^(_ZNSt|_ZNKSt|_ZSt|_ZN9__gnu_cxx|__cxa_(throw|begin_catch|guard_acquire))'),
    ('libgomp', 'lib/libgomp.a', (b'OMP_NUM_THREADS', b'GOMP_'), r'^GOMP_'),
    ('libquadmath', 'lib/libquadmath.a', (), r'^quadmath_'),
    ('libatomic', 'lib/libatomic.a', (),
     r'^__atomic_(load|store|exchange|compare_exchange|fetch_add)_(1|2|4|8|16)$'),
)


def coff_symbols(data):
    """Defined external COFF symbol names of a PE image (empty when stripped)."""
    try:
        header = int.from_bytes(data[0x3c:0x40], 'little')
        if data[:2] != b'MZ' or data[header:header+4] != b'PE\0\0':
            return set()
        pointer = int.from_bytes(data[header+12:header+16], 'little')
        count = int.from_bytes(data[header+16:header+20], 'little')
        strings = pointer+18*count
        if not pointer or not count or strings+4 > len(data):
            return set()
        result, index = set(), 0
        while index < count:
            entry = data[pointer+18*index:pointer+18*index+18]
            section = int.from_bytes(entry[12:14], 'little', signed=True)
            if entry[16] == 2 and section > 0:
                if entry[:4] == b'\0\0\0\0':
                    start = strings+int.from_bytes(entry[4:8], 'little')
                    end = data.find(b'\0', start)
                    name = data[start:end if end >= 0 else len(data)]
                else:
                    name = entry[:8].split(b'\0', 1)[0]
                result.add(name.decode('latin-1'))
            index += 1+entry[17]
        return result
    except (IndexError, ValueError):
        return set()


def toolchain_evidence(data):
    """{library: evidence} for toolchain libraries statically inside one PE."""
    symbols = coff_symbols(data)
    found = {}
    for library, _, markers, pattern in STATIC_LIBRARIES:
        evidence = [marker.decode('latin-1') for marker in markers if marker in data]
        evidence += sorted(s for s in symbols if re.search(pattern, s) and '__imp_'+s not in symbols)[:3]
        if evidence:
            found[library] = evidence[:3]
    return found


def lf_sha256(path):
    """SHA-256 with CRLF folded to LF, so a checkout's line endings do not matter."""
    import hashlib
    return hashlib.sha256(Path(path).read_bytes().replace(b'\r\n', b'\n')).hexdigest()


def load_catalog(root=CATALOG):
    return json.loads((Path(root)/'SOURCES.json').read_text(encoding='utf-8'))


def _source_holds(check, engine, build):
    base, _, relative = check['path'].rpartition(':')
    path = (Path(build) if base == 'build' else Path(engine))/relative
    if not path.is_file():
        return False
    if 'sha256_lf' in check and lf_sha256(path) != check['sha256_lf']:
        return False
    if 'contains' in check and check['contains'].encode('utf-8') not in path.read_bytes():
        return False
    return True


def third_party(data, relative, engine, build, catalog, catalog_root=CATALOG):
    """Reviewed components found in one PE and their notices; raises on any gap.

    Returns [(component name, entry, [notice dicts])]. Committed notices are
    hash-checked here; staged ones are checked by the caller once staged.
    """
    problems, found = [], []
    families = {name: [p for p in patterns if re.search(p.encode('latin-1'), data)]
                for name, patterns in catalog['families'].items()}
    families = {name: hits for name, hits in families.items() if hits}
    matched = set()
    for name, entry in catalog['components'].items():
        if not set(entry['families']) & families.keys():
            continue
        if not all(re.search(p.encode('latin-1'), data) for p in entry.get('evidence', ())):
            continue
        if not all(_source_holds(check, engine, build) for check in entry.get('source', ())):
            problems.append(f'{relative}: source of {name} differs from the reviewed version')
            continue
        for notice in entry['notices']:
            if 'file' in notice:
                source = Path(catalog_root)/notice['file']
                meta = catalog['texts'].get(notice['file'])
                if meta is None or not source.is_file() or sha256(source) != meta['sha256']:
                    problems.append(f'{relative}: committed notice differs from its provenance: {notice["file"]}')
        matched.update(entry['families'])
        found.append((name, entry))
    for family in sorted(families.keys()-matched):
        problems.append(f'{relative}: contains {family} code ({families[family][0]}) '
                        'with no reviewed component and notice (unreviewed version or unknown library)')
    # A Linux program holds the same components as its .exe.
    expected = catalog.get('release_programs', {})
    for name in expected.get(relative, expected.get(relative+'.exe', ())):
        if name not in {component for component, _ in found}:
            problems.append(f'{relative}: expected release component {name} not detected '
                            '(evidence no longer visible; update the catalog markers)')
    if problems:
        raise ValueError('Refusing packaging, static code notices are incomplete:\n  '+'\n  '.join(problems))
    return found
