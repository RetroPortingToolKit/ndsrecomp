"""Windows package notices: static toolchain/third-party code and embedded Python."""
import hashlib
import io
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import types
import unittest
from unittest import mock
import zipfile

from nds_tools import application, notices, python_notices, static_notices

ROOT = Path(__file__).resolve().parent/'notices'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pe(*chunks, symbols=()):
    """A minimal PE image: MZ/PE headers, the given bytes and a COFF symbol table."""
    body = b''.join(chunks)
    strings, table = b'', b''
    for name in symbols:
        raw = name.encode('latin-1')
        if len(raw) <= 8:
            field = raw.ljust(8, b'\0')
        else:
            field = b'\0\0\0\0'+struct.pack('<I', 4+len(strings))
            strings += raw+b'\0'
        table += field+struct.pack('<IhHBB', 0, 1, 0, 2, 0)
    header = bytearray(0x40)
    header[:2] = b'MZ'
    header[0x3c:0x40] = struct.pack('<I', 0x40)
    pointer = 0x40+24+len(body)
    coff = b'PE\0\0'+struct.pack('<HHIIIHH', 0x8664, 1, 0, pointer, len(symbols), 0, 0)
    return bytes(header)+coff+body+table+struct.pack('<I', 4+len(strings))+strings


class ToolchainEvidenceTests(unittest.TestCase):
    def test_marker_bytes_find_static_winpthreads(self):
        found = static_notices.toolchain_evidence(pe(b'..mingw-w64-libraries/winpthreads/src/thread.c'))
        self.assertIn('winpthreads', found)

    def test_defined_symbol_finds_static_library(self):
        found = static_notices.toolchain_evidence(pe(symbols=['pthread_create', 'GOMP_parallel']))
        self.assertEqual({'winpthreads', 'libgomp'}, set(found))

    def test_import_thunk_is_not_static_code(self):
        found = static_notices.toolchain_evidence(pe(symbols=['pthread_mutex_lock', '__imp_pthread_mutex_lock']))
        self.assertNotIn('winpthreads', found)

    def test_libstdcxx_header_code_is_found(self):
        self.assertIn('libstdc++', static_notices.toolchain_evidence(pe(b'St9exception')))


class StaticCatalogTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.engine, self.build, self.catalog_root = self.root/'engine', self.root/'build', self.root/'catalog'
        for folder in (self.engine, self.build, self.catalog_root):
            folder.mkdir()
        (self.engine/'tinyfd.c').write_bytes(b'char tinyfd_version[8] = "3.21.3";\r\n')
        (self.catalog_root/'tinyfd-notice.txt').write_bytes(b'zlib licence text\n')
        self.catalog = {
            'texts': {'tinyfd-notice.txt': {'sha256': sha(b'zlib licence text\n')}},
            'families': {'tinyfiledialogs': ['tinyfd_'], 'zlib': ['incorrect header check']},
            'components': {'tinyfiledialogs-3.21.3': {
                'families': ['tinyfiledialogs'], 'evidence': ['\\x003\\.21\\.3\\x00'],
                'source': [{'path': 'tinyfd.c', 'sha256_lf': sha(b'char tinyfd_version[8] = "3.21.3";\n')}],
                'notices': [{'file': 'tinyfd-notice.txt'}]}},
            'release_programs': {'nds-recomp.exe': ['tinyfiledialogs-3.21.3']},
        }
        self.binary = pe(b'tinyfd_query\x003.21.3\x00')

    def tearDown(self):
        self.temp.cleanup()

    def scan(self, data=None, relative='nds-recomp.exe'):
        return static_notices.third_party(data or self.binary, relative, self.engine, self.build,
                                          self.catalog, self.catalog_root)

    def test_reviewed_component_is_attributed(self):
        self.assertEqual(['tinyfiledialogs-3.21.3'], [name for name, _ in self.scan()])

    def test_unreviewed_version_refuses(self):
        with self.assertRaisesRegex(ValueError, 'tinyfiledialogs code .*unreviewed'):
            self.scan(pe(b'tinyfd_query\x003.21.4\x00'), 'other.exe')

    def test_unknown_library_family_refuses(self):
        with self.assertRaisesRegex(ValueError, 'zlib code'):
            self.scan(pe(b'tinyfd_query\x003.21.3\x00incorrect header check'))

    def test_changed_source_pin_refuses(self):
        (self.engine/'tinyfd.c').write_bytes(b'char tinyfd_version[8] = "3.21.4";\n')
        with self.assertRaisesRegex(ValueError, 'source of tinyfiledialogs-3.21.3 differs'):
            self.scan()

    def test_changed_committed_text_refuses(self):
        (self.catalog_root/'tinyfd-notice.txt').write_bytes(b'edited\n')
        with self.assertRaisesRegex(ValueError, 'committed notice differs'):
            self.scan()

    def test_invisible_release_component_refuses(self):
        with self.assertRaisesRegex(ValueError, 'expected release component tinyfiledialogs-3.21.3 not detected'):
            self.scan(pe(b'stripped'))

    def test_committed_catalog_is_consistent(self):
        catalog = static_notices.load_catalog(ROOT/'static')
        for name, meta in catalog['texts'].items():
            self.assertEqual(meta['sha256'], sha((ROOT/'static'/name).read_bytes()), name)
        for name, entry in catalog['components'].items():
            self.assertTrue(entry['notices'], name)
            self.assertTrue(set(entry['families']) <= catalog['families'].keys(), name)
            for notice in entry['notices']:
                self.assertTrue('file' in notice and notice['file'] in catalog['texts'] or 'staged' in notice, name)
        for program, names in catalog['release_programs'].items():
            self.assertTrue(set(names) <= catalog['components'].keys(), program)


class PythonCatalogTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.payload, self.catalog_root = self.root/'python', self.root/'catalog'
        self.payload.mkdir()
        self.catalog_root.mkdir()
        self.modules = {'python313.dll': b'MZ core 3.13.1 incorrect header check',
                        'pyexpat.pyd': b'MZ expat_2.6.4 ', 'vcruntime140.dll': b'MZ Microsoft'}
        for name, data in self.modules.items():
            (self.payload/name).write_bytes(data)
        (self.payload/'LICENSE.txt').write_bytes(b'PSF Microsoft Distributable Code')
        (self.payload/'python313.zip').write_bytes(self.zip({'os.pyc': b'code'}))
        texts = {'zlib.txt': b'zlib licence\n', 'expat.txt': b'expat licence\n'}
        for name, data in texts.items():
            (self.catalog_root/name).write_bytes(data)
        self.catalog = {
            'texts': {name: {'sha256': sha(data)} for name, data in texts.items()},
            'families': {'zlib': ['incorrect header check'], 'expat': ['expat_\\d+\\.\\d+\\.\\d+']},
            'components': {
                'cpython': {'notices': [{'bundle': 'LICENSE.txt', 'contains': 'PSF'}]},
                'msvc': {'notices': [{'bundle': 'LICENSE.txt', 'contains': 'Microsoft Distributable Code'}]},
                'zlib': {'families': ['zlib'], 'notices': [{'file': 'zlib.txt'}]},
                'expat': {'families': ['expat'], 'notices': [{'file': 'expat.txt'}]}},
        }
        self.entry = {'licence': 'LICENSE.txt', 'licence_sha256': sha(b'PSF Microsoft Distributable Code'),
                      'modules': {
                          'python313.dll': {'components': ['cpython', 'msvc', 'zlib'], 'evidence': ['3\\.13\\.1']},
                          'pyexpat.pyd': {'components': ['cpython', 'msvc', 'expat'], 'evidence': ['expat_2\\.6\\.4\\b']},
                          'vcruntime140.dll': {'components': ['msvc'], 'evidence': []}},
                      'other_files': {'python313.zip': {'sha256': sha((self.payload/'python313.zip').read_bytes()),
                                                        'components': ['cpython']}}}
        for name, data in self.modules.items():
            self.entry['modules'][name]['sha256'] = sha(data)

    def tearDown(self):
        self.temp.cleanup()

    @staticmethod
    def zip(members):
        buffer = io.BytesIO()
        with zipfile.ZipFile(buffer, 'w') as archive:
            for name, data in members.items():
                archive.writestr(name, data)
        return buffer.getvalue()

    def plan(self):
        return python_notices.plan(self.payload, self.entry, self.catalog, self.payload/'LICENSE.txt',
                                   self.catalog_root)

    def test_reviewed_distribution_maps_every_module(self):
        result = self.plan()
        self.assertEqual(['bundle', 'zlib.txt'], result['python313.dll'][1])
        self.assertEqual(['bundle', 'expat.txt'], result['pyexpat.pyd'][1])
        self.assertIn('python313.zip', result)

    def test_unknown_native_module_refuses(self):
        (self.payload/'_new.pyd').write_bytes(b'MZ new')
        with self.assertRaisesRegex(ValueError, '_new.pyd: native module with no reviewed entry'):
            self.plan()

    def test_native_zip_member_refuses(self):
        (self.payload/'python313.zip').write_bytes(self.zip({'hidden.pyd': b'MZ x'}))
        with self.assertRaisesRegex(ValueError, 'python313.zip!hidden.pyd: native module with no reviewed entry'):
            self.plan()

    def test_changed_module_refuses(self):
        (self.payload/'pyexpat.pyd').write_bytes(b'MZ expat_2.6.5 ')
        with self.assertRaisesRegex(ValueError, 'pyexpat.pyd: not the reviewed build'):
            self.plan()

    def test_missing_version_evidence_refuses(self):
        self.entry['modules']['pyexpat.pyd']['evidence'] = ['expat_2\\.7\\.0']
        with self.assertRaisesRegex(ValueError, 'version evidence'):
            self.plan()

    def test_library_without_component_refuses(self):
        self.entry['modules']['python313.dll']['components'] = ['cpython', 'msvc']
        with self.assertRaisesRegex(ValueError, 'python313.dll: contains zlib code that maps to no notice'):
            self.plan()

    def test_changed_committed_text_refuses(self):
        (self.catalog_root/'expat.txt').write_bytes(b'edited\n')
        with self.assertRaisesRegex(ValueError, 'committed notice differs from its provenance: expat.txt'):
            self.plan()

    def test_changed_distribution_licence_refuses(self):
        (self.payload/'LICENSE.txt').write_bytes(b'PSF only')
        with self.assertRaisesRegex(ValueError, 'distribution licence differs'):
            self.plan()

    def test_unicode_data_needs_its_notice(self):
        catalog = python_notices.load_catalog(ROOT/'python')
        self.catalog['families']['unicode-ucd'] = catalog['families']['unicode-ucd']
        data = b'MZ based on the UnicodeData.txt file version\n15.1.0'
        (self.payload/'unicodedata.pyd').write_bytes(data)
        self.entry['modules']['unicodedata.pyd'] = {'sha256': sha(data), 'components': ['cpython', 'msvc'],
                                                    'evidence': []}
        with self.assertRaisesRegex(ValueError, 'unicodedata.pyd: contains unicode-ucd code that maps to no notice'):
            self.plan()
        text = 'unicode-license-v3-20261205.txt'
        self.catalog['texts'][text] = catalog['texts'][text]
        shutil.copyfile(ROOT/'python'/text, self.catalog_root/text)
        self.catalog['components']['unicode-ucd-15.1.0'] = catalog['components']['unicode-ucd-15.1.0']
        self.entry['modules']['unicodedata.pyd']['components'].append('unicode-ucd-15.1.0')
        self.assertEqual(['bundle', text], self.plan()['unicodedata.pyd'][1])
        entry = python_notices.distribution(
            catalog, '7b7923ff0183a8b8fca90f6047184b419b108cb437f75fc1c002f9d2f8bcec16')
        for module in ('unicodedata.pyd', 'python313.dll'):
            self.assertIn('unicode-ucd-15.1.0', entry['modules'][module]['components'])
        self.assertTrue((ROOT/'python'/text).read_bytes().startswith(b'UNICODE LICENSE V3\n'))

    def test_committed_catalog_is_consistent(self):
        catalog = python_notices.load_catalog(ROOT/'python')
        for name, meta in catalog['texts'].items():
            self.assertEqual(meta['sha256'], sha((ROOT/'python'/name).read_bytes()), name)
        for name, meta in catalog['components'].items():
            self.assertTrue(meta['notices'] or meta.get('no_notice_reason'), name)
            for notice in meta['notices']:
                self.assertTrue('bundle' in notice or notice['file'] in catalog['texts'], name)
                if 'contains' in notice and 'file' in notice:
                    self.assertIn(notice['contains'].encode(), (ROOT/'python'/notice['file']).read_bytes(), name)
        entry = python_notices.distribution(
            catalog, '7b7923ff0183a8b8fca90f6047184b419b108cb437f75fc1c002f9d2f8bcec16')
        self.assertIsNotNone(entry)
        for name, module in entry['modules'].items():
            self.assertTrue(set(module['components']) <= catalog['components'].keys(), name)


class CollectTests(unittest.TestCase):
    """notices.collect over a synthetic engine, build, stage and MSYS2 database."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        root = Path(self.temp.name)
        self.engine, self.build, self.stage = root/'engine', root/'build', root/'stage'
        self.msys = root/'msys'
        self.compiler = self.msys/'mingw64/bin'

        def write(path, data=b'text\n'):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        self.write = write
        for name in ('LICENSE', 'LICENSE-MIT', 'LICENSE-GPL', 'THIRD_PARTY_ATTRIBUTION.md',
                     'external/core/LICENSE', 'external/dynarmic/LICENSE.txt',
                     'external/dynarmic/externals/fmt/LICENSE.rst',
                     'third_party/freebios/LICENSE.txt', 'third_party/recomp-ui/LICENSE',
                     'third_party/recomp-ui/src/third_party/imgui/LICENSE.txt',
                     'runner/vendor/melonds/net/libslirp/COPYRIGHT',
                     'third_party/recomp-ui/assets/common/fonts/NOTICE.md',
                     'third_party/recomp-ui/assets/common/img/NOTICE.md'):
            write(self.engine/name, name.encode()+b'\n')
        (self.engine/'third_party/recomp-ui/assets/consoles/nds').mkdir(parents=True)
        write(self.engine/'tinyfd.c', b'char tinyfd_version[8] = "3.21.3";\n')
        notices_root = self.engine/'tools/notices'
        write(notices_root/'catalog.json', json.dumps({'texts': {}, 'fonts': {}, 'images': {}}).encode())
        write(notices_root/'static/tinyfd-notice.txt', b'tinyfiledialogs zlib licence\n')
        write(notices_root/'static/SOURCES.json', json.dumps({
            'texts': {'tinyfd-notice.txt': {'sha256': sha(b'tinyfiledialogs zlib licence\n')}},
            'families': {'tinyfiledialogs': ['tinyfd_']},
            'components': {'tinyfiledialogs-3.21.3': {
                'families': ['tinyfiledialogs'], 'evidence': ['\\x003\\.21\\.3\\x00'],
                'source': [{'path': 'tinyfd.c', 'contains': '"3.21.3"'}],
                'notices': [{'file': 'tinyfd-notice.txt'}]}},
            'release_programs': {'nds-recomp.exe': ['tinyfiledialogs-3.21.3']}}).encode())
        write(notices_root/'python/SOURCES.json', json.dumps({
            'texts': {}, 'families': {}, 'components': {}, 'distributions': {}}).encode())
        write(self.build/'dependencies/boost_1_85_0/LICENSE_1_0.txt')
        marker = b'Mingw-w64 runtime failure:'
        programs = {'app/nds-recomp.exe': pe(marker, b'St9exception tinyfd_query\x003.21.3\x00'),
                    'runner/nds_runner.exe': pe(marker, b'..mingw-w64-libraries/winpthreads/src/x.c'),
                    'generation/recompiler/nds_recompile.exe': pe(marker)}
        for name, data in programs.items():
            write(self.build/name, data)
        write(self.stage/'nds-recomp.exe', programs['app/nds-recomp.exe'])
        write(self.stage/'nds_runner.exe', programs['runner/nds_runner.exe'])
        write(self.compiler/'gcc.exe', b'MZ gcc')
        write(self.compiler/'libstdc++-6.dll', b'MZ libstdc++')
        write(self.stage/'libstdc++-6.dll', b'MZ libstdc++')
        self.packages = {
            'mingw-w64-x86_64-crt-git-13-1': ('mingw-w64-x86_64-crt-git', 'mingw-w64-crt-git', '13-1',
                                              ['lib/crt2.o', 'lib/dllcrt2.o', 'lib/libmingw32.a', 'lib/libmingwex.a',
                                               'share/licenses/crt/COPYING.MinGW-w64-runtime.txt']),
            'mingw-w64-x86_64-headers-git-13-1': ('mingw-w64-x86_64-headers-git', 'mingw-w64-headers-git', '13-1',
                                                  ['include/_mingw.h', 'share/licenses/headers/COPYING']),
            'mingw-w64-x86_64-gcc-15.2.0-9': ('mingw-w64-x86_64-gcc', 'mingw-w64-gcc', '15.2.0-9',
                                              ['bin/gcc.exe', 'lib/gcc/x86_64-w64-mingw32/15.2.0/libgcc.a',
                                               'lib/gcc/x86_64-w64-mingw32/15.2.0/libgcc_eh.a', 'lib/libstdc++.a']),
            'mingw-w64-x86_64-gcc-libs-15.2.0-9': ('mingw-w64-x86_64-gcc-libs', 'mingw-w64-gcc', '15.2.0-9',
                                                   ['bin/libstdc++-6.dll', 'share/licenses/gcc-libs/COPYING.RUNTIME']),
            'mingw-w64-x86_64-winpthreads-13-1': ('mingw-w64-x86_64-winpthreads', 'mingw-w64-winpthreads', '13-1',
                                                  ['lib/libwinpthread.a', 'share/licenses/winpthreads/COPYING']),
        }
        self.write_database()

    def write_database(self):
        local = self.msys/'var/lib/pacman/local'
        if local.exists():
            shutil.rmtree(local)
        for folder, (name, base, version, files) in self.packages.items():
            self.write(local/folder/'desc', f'%NAME%\n{name}\n\n%VERSION%\n{version}\n\n%BASE%\n{base}\n\n'.encode())
            self.write(local/folder/'files', ('%FILES%\n'+''.join(f'mingw64/{f}\n' for f in files)).encode())
            for relative in files:
                if relative.startswith('share/licenses/'):
                    self.write(self.msys/'mingw64'/relative, relative.encode()+b'\n')

    def tearDown(self):
        self.temp.cleanup()

    def collect(self, bundles=()):
        return notices.collect(self.engine, self.build, self.stage, self.compiler, self.engine/'game.toml',
                               {}, list(bundles))

    def test_static_toolchain_and_third_party_notices(self):
        receipt = self.collect()
        launcher = receipt['files']['nds-recomp.exe']['notices']
        self.assertIn('licenses/windows/gcc-libs/COPYING.RUNTIME', launcher)
        self.assertIn('licenses/windows/crt/COPYING.MinGW-w64-runtime.txt', launcher)
        self.assertIn('licenses/third-party/static/tinyfd-notice.txt', launcher)
        self.assertEqual(['tinyfiledialogs-3.21.3'], receipt['static_code']['nds-recomp.exe']['third_party'])
        self.assertIn('libstdc++', receipt['static_code']['nds-recomp.exe']['toolchain'])
        self.assertIn('licenses/windows/winpthreads/COPYING', receipt['files']['nds_runner.exe']['notices'])
        # libgcc/libgcc_eh are linked into every MinGW program, even without libstdc++ code.
        self.assertNotIn('libstdc++', receipt['static_code']['nds_runner.exe']['toolchain'])
        self.assertIn('licenses/windows/gcc-libs/COPYING.RUNTIME', receipt['files']['nds_runner.exe']['notices'])
        self.assertNotIn('packaging_engine', receipt)
        notices.validate(self.stage)

    def test_recompiler_binary_refuses(self):
        # nds_recompile mixes PolyForm and GPL source, so no package may carry it.
        built = (self.build/'generation/recompiler/nds_recompile.exe').read_bytes()
        for relative in ('nds_recompile.exe', 'overlay_toolchain/nds_recompile.exe'):
            path = self.stage/relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(built)
            with self.assertRaisesRegex(ValueError, 'Binary has no exact licence attribution: .*nds_recompile.exe'):
                self.collect()
            path.unlink()

    def test_packaging_engine_is_recorded_only_when_given(self):
        plain = (self.collect(), (self.stage/'licenses/SOURCES.json').read_bytes())
        recorded = {'engine': 'e'*40, 'packaging_engine': 'p'*40}
        receipt = notices.collect(self.engine, self.build, self.stage, self.compiler, self.engine/'game.toml',
                                  {}, [], recorded)
        self.assertEqual(recorded, {key: receipt[key] for key in recorded})
        self.assertEqual(plain[1], notices.collect(self.engine, self.build, self.stage, self.compiler,
                                                   self.engine/'game.toml', {}, []) and
                         (self.stage/'licenses/SOURCES.json').read_bytes())
        notices.validate(self.stage)

    def test_unattributed_static_library_refuses(self):
        del self.packages['mingw-w64-x86_64-winpthreads-13-1']
        self.write_database()
        with self.assertRaisesRegex(ValueError, 'Unattributed toolchain files: .*libwinpthread.a'):
            self.collect()

    def test_split_package_sibling_must_match_version(self):
        name, base, _, files = self.packages['mingw-w64-x86_64-gcc-libs-15.2.0-9']
        self.packages['mingw-w64-x86_64-gcc-libs-15.2.0-9'] = (name, base, '15.1.0-1', files)
        self.write_database()
        with self.assertRaisesRegex(ValueError, 'no licence texts: mingw-w64-x86_64-gcc-15.2.0-9'):
            self.collect()

    def test_unreviewed_embedded_python_refuses(self):
        archive = self.build/'downloads/python-embed.zip'
        archive.parent.mkdir(parents=True)
        with zipfile.ZipFile(archive, 'w') as package:
            package.writestr('python313.dll', b'MZ python')
            package.writestr('LICENSE.txt', b'PSF')
        with zipfile.ZipFile(archive) as package:
            package.extractall(self.stage/'overlay_toolchain/python')
        bundle = (archive, sha(archive.read_bytes()), 'overlay_toolchain/python',
                  'overlay_toolchain/python/LICENSE.txt')
        with self.assertRaisesRegex(ValueError, 'Embedded Python distribution is not in the reviewed notice catalog'):
            self.collect([bundle])

    def test_validate_refuses_removed_static_text(self):
        self.collect()
        (self.stage/'licenses/third-party/static/tinyfd-notice.txt').unlink()
        with self.assertRaisesRegex(ValueError, 'Missing or changed licence text'):
            notices.validate(self.stage)


def git(repo, *args):
    return subprocess.check_output(['git', '-C', str(repo), '-c', 'user.name=test', '-c', 'user.email=test@invalid',
                                    '-c', 'commit.gpgsign=false', *args], text=True).strip()


class PackagingEngineTests(unittest.TestCase):
    """Newer packaging-only tools may package artifacts built at an older engine commit."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.engine = Path(self.temp.name)/'engine'
        self.engine.mkdir()
        git(self.engine, 'init', '-q', '-b', 'main')
        self.commit({'runner/src/main.cpp': 'int main;', 'tools/nds_tools/application.py': 'a',
                     'tools/compile_live_shards.py': 'provider', 'docs/SHARED_APPLICATION.md': 'doc'})
        self.built = git(self.engine, 'rev-parse', 'HEAD')

    def tearDown(self):
        self.temp.cleanup()

    def commit(self, files):
        for name, text in files.items():
            path = self.engine/name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        git(self.engine, 'add', '-A')
        git(self.engine, 'commit', '-q', '-m', 'change')
        return git(self.engine, 'rev-parse', 'HEAD')

    def test_built_commit_needs_no_record(self):
        self.assertIsNone(application.packaging_engine(self.engine, self.built))

    def test_packaging_only_descendant_is_accepted(self):
        head = self.commit({'tools/nds_tools/application.py': 'b', 'tools/notices/static/SOURCES.json': '{}',
                            'tools/test_release_notices.py': 't', 'docs/SHARED_APPLICATION.md': 'doc 2'})
        self.assertEqual(head, application.packaging_engine(self.engine, self.built))

    def test_shipped_or_built_path_refuses_and_is_named(self):
        self.commit({'tools/nds_tools/application.py': 'b', 'tools/compile_live_shards.py': 'provider 2'})
        with self.assertRaisesRegex(ValueError, r'outside .*: tools/compile_live_shards\.py$'):
            application.packaging_engine(self.engine, self.built)

    def test_nested_test_path_is_not_packaging_only(self):
        self.commit({'tools/title-build/test_x.py': 'x'})
        with self.assertRaisesRegex(ValueError, 'tools/title-build/test_x.py'):
            application.packaging_engine(self.engine, self.built)

    def test_move_into_packaging_paths_names_the_old_path(self):
        git(self.engine, 'mv', 'tools/compile_live_shards.py', 'tools/nds_tools/live_shards.py')
        git(self.engine, 'commit', '-q', '-m', 'move')
        with self.assertRaisesRegex(ValueError, r'and docs/: tools/compile_live_shards\.py$'):
            application.packaging_engine(self.engine, self.built)

    def test_paths_with_spaces_arrive_whole(self):
        head = self.commit({'docs/release notes.md': 'notes'})
        self.assertEqual(head, application.packaging_engine(self.engine, self.built))
        self.commit({'runner/src/new file.cpp': 'x'})
        with self.assertRaisesRegex(ValueError, r'and docs/: runner/src/new file\.cpp$'):
            application.packaging_engine(self.engine, self.built)

    def test_submodule_move_is_listed_despite_user_config(self):
        git(self.engine, 'update-index', '--add', '--cacheinfo', f'160000,{self.built},external/core')
        git(self.engine, 'commit', '-q', '-m', 'submodule')
        # After the commit: older git versions apply this to "nothing to commit" too.
        git(self.engine, 'config', 'diff.ignoreSubmodules', 'all')
        with self.assertRaisesRegex(ValueError, r'and docs/: external/core$'):
            application.packaging_engine(self.engine, self.built)

    def test_build_engine_must_be_a_full_commit_id(self):
        self.commit({'docs/SHARED_APPLICATION.md': 'doc 2'})
        with self.assertRaisesRegex(ValueError, 'not a full commit id'):
            application.packaging_engine(self.engine, 'HEAD~1')

    def test_non_ancestor_refuses(self):
        git(self.engine, 'checkout', '-q', '-b', 'side', self.built)
        other = self.commit({'docs/SHARED_APPLICATION.md': 'other'})
        git(self.engine, 'checkout', '-q', 'main')
        self.commit({'docs/SHARED_APPLICATION.md': 'main'})
        with self.assertRaisesRegex(ValueError, 'is not an ancestor of the packaging tools'):
            application.packaging_engine(self.engine, other)

    def test_equal_commits_keep_source_text(self):
        identity = {'engine': 'e'*40, 'title': 't'*40}
        self.assertEqual('Built from source with the shared ndsrecomp build.\n'
                         'Source and pinned dependencies: https://github.com/RetroPortingToolKit/ndsrecomp\n'
                         'Engine commit: '+'e'*40+'\nTitle commit: '+'t'*40+'\n'
                         'Select your original cartridge in the launcher. No BIOS dump is required.\n',
                         application.source_text(identity))
        self.assertIn('Engine commit: '+'e'*40+'\nPackaging engine commit: '+'p'*40+'\n',
                      application.source_text(identity, 'p'*40))

    def test_firmware_source_text(self):
        text = application.source_text({'engine':'e'*40,'title':'t'*40},firmware=True)
        self.assertIn('Select your original firmware in the launcher;',text)
        self.assertIn('provide the original BIOS pair when asked.',text)
        self.assertNotIn('No BIOS dump is required',text)

    def package(self, pin):
        """application.package up to staging, with a title pinning `pin`."""
        title = Path(self.temp.name)/'title'
        title.mkdir()
        git(title, 'init', '-q', '-b', 'main')
        (title/'game.toml').write_text('')
        git(title, 'add', 'game.toml')
        git(title, 'update-index', '--add', '--cacheinfo', f'160000,{pin},ndsrecomp')
        git(title, 'commit', '-q', '-m', 'pin')
        build = Path(self.temp.name)/'build'
        (build/'runner').mkdir(parents=True)
        (build/'runner/CMakeCache.txt').write_text('\n'.join((
            'NDS_DIAGNOSTIC_RINGS:INTERNAL=OFF', 'NDS_LEAN_DIAGNOSTICS:BOOL=ON', 'NDS_CORE_IPO:BOOL=ON',
            'NDS_PGO_MODE:STRING=USE', 'NDS_PGO_REQUIRE_PROFILE:BOOL=ON', 'NDS_REVIEW_INTERFACE:INTERNAL=OFF',
            'NDS_RETAIL_BIOS_BANKS:BOOL=OFF', 'CMAKE_BUILD_TYPE:STRING=Release')))
        (build/'build-identity.json').write_text(json.dumps({
            'profile': 'release', 'ipo': True, 'pgo': 'USE', 'engine': self.built,
            'title': git(title, 'rev-parse', 'HEAD')}))
        args = types.SimpleNamespace(profile='release', title=title/'game.toml', build_dir=build)
        staged = []

        class Staged(Exception):
            pass

        def stage(_engine, _args, packaging=None):
            staged.append(packaging)
            raise Staged

        with mock.patch.object(application, 'default_source'), \
                mock.patch.object(application.title, 'load', return_value=(title/'game.toml', {})), \
                mock.patch.object(application, 'stage', side_effect=stage):
            with self.assertRaises(Staged):
                application.package(self.engine, args)
        return staged[0]

    def test_package_records_packaging_tools_commit(self):
        head = self.commit({'tools/nds_tools/notices.py': 'n'})
        self.assertEqual(head, self.package(self.built))

    def test_package_still_requires_the_title_pin(self):
        newer = self.commit({'tools/nds_tools/notices.py': 'n'})
        with self.assertRaisesRegex(ValueError, 'Title must pin the built engine source commit'):
            self.package(newer)


if __name__ == '__main__':
    unittest.main()
