"""Linux paths of the shared builder. Runs on any host; no compiler or image needed."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

import linux_container
from nds_tools import appimage, application, elf, host, linux_notices, pgo, release, shards, static_notices

ENGINE = Path(__file__).resolve().parents[1]
ELF = b'\x7fELF' + b'\0' * 12
DATA = {'game': {'name': 'Fixture: "Hunters" & Co', 'sha1': 'x'}, 'launcher': {'profile': 'FixtureRecomp'}}


def report(needed=(), run_path='$ORIGIN/lib', versions=('GLIBC_2.35',)):
    lines = ['Dynamic Section:'] + [f'  NEEDED               {name}' for name in needed]
    if run_path is not None:
        lines.append(f'  RUNPATH              {run_path}')
    # A definition row must not be read as a requirement.
    lines += ['Version definitions:', '1 0x01 0x088af790 GLIBC_9.99', 'Version References:', '  required from libc.so.6:']
    lines += [f'    0x069691b5 0x00 02 {name}' for name in versions]
    return '\n'.join(lines) + '\n'


class Linux(unittest.TestCase):
    """Every test sees a Linux host and a private directory."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        patcher = patch.object(host, 'WINDOWS', False)
        patcher.start()
        self.addCleanup(patcher.stop)

    def file(self, name, data=ELF):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path


class HostTests(Linux):
    def test_names_follow_the_host(self):
        self.assertEqual((host.executable('gcc'), host.library_suffix()), ('gcc', '.so'))
        with patch.object(host, 'WINDOWS', True):
            self.assertEqual((host.executable('gcc'), host.library_suffix()), ('gcc.exe', '.dll'))
            self.assertEqual(host.cmake_flags(), [])
            with self.assertRaisesRegex(ValueError, 'cmake'):
                host.tool(self.root, 'cmake')
            (self.root / 'cmake.exe').touch()
            self.assertEqual(host.tool(self.root, 'cmake'), self.root / 'cmake.exe')
            self.assertEqual(host.hidden_environment('x'), {'APPDATA': 'x'})

    def test_path_order_finds_tools_after_an_unlisted_toolchain(self):
        def search(selected):
            with patch.object(host.shutil, 'which', return_value='found') as which, \
                    patch.dict(os.environ, {'PATH': os.pathsep.join(['/usr/local/bin', '/usr/bin'])}):
                host.tool(selected, 'cmake')
            return which.call_args.kwargs['path'].split(os.pathsep)
        # A pip-installed CMake earlier on PATH wins over the distribution's one
        # beside the compiler.
        self.assertEqual(search('/usr/bin'), ['/usr/local/bin', '/usr/bin'])
        self.assertEqual(search('/opt/gcc/bin'), ['/opt/gcc/bin', '/usr/local/bin', '/usr/bin'])
        with patch.object(host.shutil, 'which', return_value=None), self.assertRaisesRegex(ValueError, 'ninja'):
            host.tool(self.root, 'ninja')

    def test_toolchain_defaults_to_gcc_on_path(self):
        with patch.object(host.shutil, 'which', return_value='/usr/bin/gcc') as which:
            self.assertEqual(host.toolchain_bin(), Path('/usr/bin'))
            self.assertEqual(host.toolchain_bin(Path('/opt/bin')), Path('/opt/bin'))
        which.assert_called_once_with('gcc')

    def test_hidden_runs_cannot_open_a_window_or_touch_player_settings(self):
        environment = host.hidden_environment(self.root)
        self.assertEqual(environment['SDL_VIDEO_DRIVER'], 'offscreen')
        self.assertEqual(environment['SDL_AUDIO_DRIVER'], 'dummy')
        self.assertEqual(environment['XDG_CONFIG_HOME'], str(self.root))


class ElfTests(Linux):
    def check(self, files, **reports):
        paths = {name: self.file(name) for name in files}
        by_name = {Path(name).name.split('.')[0].replace('-', '_'): name for name in files}
        def output(command, **_):
            return reports[Path(command[-1]).name.split('.')[0].replace('-', '_')]
        self.assertEqual(set(by_name), set(reports))
        with patch.object(elf.subprocess, 'check_output', side_effect=output):
            return elf.check_dependencies(paths, 'objdump')

    def test_staged_library_on_the_run_path_closes(self):
        floor = self.check(['nds_runner', 'lib/libSDL3.so.0'],
                           nds_runner=report(['libSDL3.so.0', 'libc.so.6'], versions=['GLIBC_2.34', 'GLIBCXX_3.4.30']),
                           libSDL3=report(['libc.so.6'], None, ['GLIBC_2.9']))
        self.assertEqual(floor, {'GLIBC': '2.34', 'GLIBCXX': '3.4.30'})

    def test_library_outside_the_run_path_is_missing(self):
        with self.assertRaisesRegex(ValueError, 'nds_runner needs libSDL3.so.0'):
            self.check(['nds_runner', 'libSDL3.so.0'],
                       nds_runner=report(['libSDL3.so.0']), libSDL3=report())

    def test_unknown_library_newer_glibc_and_build_run_path_are_refused(self):
        for bad, message in ((report(['libdbus-1.so.3']), 'needs libdbus-1.so.3'),
                             (report(['libOpenGL.so.0']), 'needs libOpenGL.so.0'),
                             (report(versions=['GLIBC_2.38']), 'GLIBC_2.38, newer than .* GLIBC_2.35'),
                             (report(versions=['GLIBCXX_3.4.32']), 'GLIBCXX_3.4.32'),
                             (report(run_path='/usr/local/lib'), 'run path outside the package'),
                             (report(run_path='$ORIGIN/lib:'), 'run path outside the package')):
            with self.subTest(message=message), self.assertRaisesRegex(ValueError, message):
                self.check(['nds_runner'], nds_runner=bad)

    def test_runtime_libraries_come_from_the_configured_sdl(self):
        prefix = self.root / 'usr/local'
        library = self.file('usr/local/lib/libSDL3.so.0')
        self.file('usr/local/lib/cmake/SDL3/SDL3Config.cmake', b'')
        build = self.root / 'build'
        self.file('build/app/CMakeCache.txt', f'SDL3_DIR:PATH={prefix.as_posix()}/lib/cmake/SDL3\n'.encode())
        for name in ('build/app/nds-recomp', 'build/runner/nds_runner'):
            self.file(name)
        def output(command, **_):
            return report([] if 'libSDL3' in command[-1] else ['libSDL3.so.0', 'libm.so.6'])
        with patch.object(elf.subprocess, 'check_output', side_effect=output):
            self.assertEqual(elf.runtime_libraries(build, 'objdump'), {'lib/libSDL3.so.0': library.resolve()})
        library.unlink()
        with patch.object(elf.subprocess, 'check_output', side_effect=output), \
                self.assertRaisesRegex(ValueError, 'Required runtime library missing: libSDL3.so.0'):
            elf.runtime_libraries(build, 'objdump')


@unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('cmake') and shutil.which('cc'),
                     'needs Linux with CMake and a compiler')
class OpenGlLinkTests(Linux):
    def link(self, legacy):
        """Link with the launcher's own rule against a host that has, or lacks, the libGL link."""
        source = (Path(__file__).resolve().parents[1]/'launcher/app/CMakeLists.txt').read_text()
        rule = re.search(r'^if\(UNIX [^\n]*OpenGL_GL_PREFERENCE\)\n.*?^endif\(\)\n', source, re.MULTILINE | re.DOTALL)[0]
        root = self.root/('legacy' if legacy else 'glvnd')
        libraries, headers = root/'host/usr/lib', root/'host/usr/include/GL'
        libraries.mkdir(parents=True)
        headers.mkdir(parents=True)
        for header in ('gl.h', 'glx.h'):
            (headers/header).write_text('')
        code = root/'main.c'
        code.write_text('void glClear(unsigned mask) { (void)mask; }\n')
        for name, soname in (('libGL', 'libGL.so.1'), ('libOpenGL', 'libOpenGL.so.0'), ('libGLX', 'libGLX.so.0')):
            if legacy or name != 'libGL':
                subprocess.run(['cc', '-shared', '-fPIC', f'-Wl,-soname,{soname}', code, '-o', libraries/f'{name}.so',
                                *(['-DglClear=glXStub'] if name == 'libGLX' else [])], check=True)
        code.write_text('void glClear(unsigned); int main(int c, char **v) { (void)v; if (c > 5) glClear(0); return 0; }\n')
        (root/'CMakeLists.txt').write_text('cmake_minimum_required(VERSION 3.24)\nproject(t C)\n'+rule
                                           +'find_package(OpenGL REQUIRED)\nadd_executable(Game main.c)\n'
                                           'target_link_libraries(Game OpenGL::GL)\n')
        subprocess.run(['cmake', '-S', root, '-B', root/'build', f'-DCMAKE_FIND_ROOT_PATH={root/"host"}',
                        '-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY', '-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY'],
                       check=True, capture_output=True)
        subprocess.run(['cmake', '--build', root/'build'], check=True, capture_output=True)
        return elf.dynamic(root/'build/Game', 'objdump')[0]

    def test_the_launcher_links_libgl(self):
        needed = self.link(legacy=True)
        self.assertIn('libGL.so.1', needed)
        self.assertNotIn('libOpenGL.so.0', needed)

    def test_a_host_without_the_libgl_link_still_builds(self):
        self.assertIn('libOpenGL.so.0', self.link(legacy=False))


class NoticeTests(Linux):
    def attribution(self):
        kept = {}
        def text(source, name):
            kept[name] = Path(source).read_text()
            return 'licenses/' + name
        return linux_notices.Attribution(text, self.root / 'doc'), kept

    def test_package_and_source_built_libraries(self):
        self.file('doc/libgcc-11-dev/copyright', b'gcc terms')
        self.file('usr/local/share/licenses/SDL3/LICENSE.txt', b'zlib terms')
        library = self.file('usr/local/lib/libSDL3.so.0.2.20')
        archive = self.file('usr/lib/gcc/libgcc.a')
        owned = {'package': 'libgcc-11-dev', 'version': '11.4', 'source': 'gcc-11', 'source_version': '11.4'}
        system, kept = self.attribution()
        with patch.object(linux_notices, 'installed', side_effect=lambda path: owned if path.name == 'libgcc.a' else None):
            self.assertEqual(system.owner(archive), ('libgcc-11-dev', ['licenses/linux/libgcc-11-dev/copyright']))
            self.assertEqual(system.owner(library), ('SDL3', ['licenses/linux/SDL3/LICENSE.txt']))
            self.assertEqual(system.packages['SDL3']['version'], '0.2.20')
            self.assertEqual(system.packages['libgcc-11-dev']['source'], 'gcc-11')
            (self.root / 'usr/local/share/licenses/SDL3/LICENSE.txt').unlink()
            with self.assertRaisesRegex(ValueError, 'no licence text: SDL3'):
                self.attribution()[0].owner(library)
        self.assertEqual(kept['linux/SDL3/LICENSE.txt'], 'zlib terms')

    def test_dpkg_owner_ignores_diversions_and_other_files(self):
        path = '/usr/lib/libfoo.so.1'
        def run(command, **_):
            lines = {path: 'diversion by x from: /usr/lib/libfoo.so.1\nfoo:amd64: /usr/lib/libfoo.so.10\n',
                     '/lib/libfoo.so.1': 'libfoo1:amd64: /lib/libfoo.so.1\n'}
            return types.SimpleNamespace(stdout=lines.get(command[-1], ''))
        with patch.object(linux_notices.subprocess, 'run', side_effect=run), \
                patch.object(linux_notices.subprocess, 'check_output', return_value='libfoo1\t1.2\tfoo\t1.2') as show:
            self.assertEqual(linux_notices.installed(path)['source'], 'foo')
        self.assertEqual(show.call_args.args[0][-1], 'libfoo1:amd64')

    def test_unresolved_toolchain_file_fails(self):
        with patch.object(linux_notices.subprocess, 'check_output', return_value='libgcc.a\n'), \
                self.assertRaisesRegex(ValueError, 'Cannot attribute'):
            linux_notices.toolchain_files('gcc')

    def test_linux_program_uses_the_windows_component_rows(self):
        catalog = {'families': {}, 'components': {}, 'texts': {}, 'release_programs': {'nds_runner.exe': ['glad']}}
        with self.assertRaisesRegex(ValueError, 'nds_runner: expected release component glad'):
            static_notices.third_party(ELF, 'nds_runner', self.root, self.root, catalog)
        self.assertEqual(static_notices.third_party(ELF, 'lib/libSDL3.so.0', self.root, self.root, catalog), [])


class PayloadTests(Linux):
    def test_developer_programs_are_not_player_files(self):
        for name in ('gcc', 'bin/python3', 'python3.10', 'python3-runtime', 'tcc', 'tcc-runtime', 'nds_recompile', 'cmake'):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, 'Developer build tool'):
                release.validate_name(name)
        for name in ('nds_runner', 'nds-recomp', 'lib/libSDL3.so.0', 'licenses/upstream/python/LICENSE'):
            release.validate_name(name)

    def test_digest_matches_the_known_value(self):
        self.assertEqual(release.digest(self.file('a', b'abc'), 'sha1'), 'a9993e364706816aba3e25717850c26c9cd0d89d')

    def test_desktop_entry_and_launch_script(self):
        entry = appimage.desktop_entry(DATA['game']['name'], 'FixtureRecomp')
        self.assertIn('\nName=Fixture: "Hunters" & Co Recomp\n', entry)
        with self.assertRaises(ValueError):
            appimage.desktop_entry('a\nExec=sh', 'FixtureRecomp')
        script = appimage.app_run(DATA['game']['name'], 'FixtureRecomp')
        self.assertNotIn('@', script.replace('"$@"', ''))
        # SteamOS: system programs started by the launcher must keep their own libraries.
        self.assertNotIn('LD_LIBRARY_PATH=', script)
        self.assertNotIn('\r', script)

    def stage(self):
        for name in appimage.PROGRAMS:
            self.file('stage/' + name)
        self.file('stage/game.toml', b'[game]\n')
        return self.root / 'stage'

    def test_app_dir_holds_regular_files_with_fixed_modes(self):
        try:
            import PIL  # noqa: F401
        except ModuleNotFoundError:
            self.skipTest('Pillow is a Linux packaging requirement')
        folder = appimage.app_dir(self.stage(), self.root / 'AppDir', DATA)
        names = set(appimage.contents(folder))
        self.assertLessEqual({'AppRun', '.DirIcon', 'FixtureRecomp.desktop', 'FixtureRecomp.png',
                              'usr/bin/nds_runner', 'usr/bin/nds-recomp', 'usr/bin/game.toml'}, names)
        if os.name != 'nt':
            self.assertTrue(os.access(folder / 'usr/bin/nds_runner', os.X_OK))
            self.assertFalse(os.access(folder / 'usr/bin/game.toml', os.X_OK))

    def test_write_refuses_before_packing(self):
        stage = self.stage()
        with patch.object(elf, 'check_dependencies', return_value={}), \
                patch.object(appimage, 'tools', side_effect=AssertionError('packed')):
            self.file('stage/tcc')
            with self.assertRaisesRegex(ValueError, 'Developer build tool'):
                appimage.write(ENGINE, self.root / 'build', stage, self.root / 'a.AppImage', DATA, 'objdump')
            (stage / 'tcc').unlink()
            (stage / 'nds_runner').unlink()
            with self.assertRaisesRegex(ValueError, 'Missing release input: nds_runner'):
                appimage.write(ENGINE, self.root / 'build', stage, self.root / 'a.AppImage', DATA, 'objdump')
            existing = self.file('a.AppImage')
            with self.assertRaises(FileExistsError):
                appimage.write(ENGINE, self.root / 'build', stage, existing, DATA, 'objdump')

    def test_changed_package_content_is_refused(self):
        folder = self.root / 'AppDir'
        for name in ('AppRun', *('usr/bin/' + p for p in appimage.PROGRAMS)):
            self.file('AppDir/' + name)
        archive = self.file('a.AppImage')
        def extract(change):
            def run(command, cwd, **_):
                shutil.copytree(folder, Path(cwd) / 'squashfs-root')
                change(Path(cwd) / 'squashfs-root')
            return run
        with patch.object(appimage.os, 'access', return_value=True):
            with patch.object(appimage.subprocess, 'run', side_effect=extract(lambda root: None)):
                appimage.verify(archive, folder, self.root / 'verify')
            self.assertFalse((self.root / 'verify').exists())
            with patch.object(appimage.subprocess, 'run',
                              side_effect=extract(lambda root: (root / 'AppRun').write_bytes(b'x'))), \
                    self.assertRaisesRegex(ValueError, 'content mismatch: AppRun'):
                appimage.verify(archive, folder, self.root / 'verify')
            with patch.object(appimage.subprocess, 'run',
                              side_effect=extract(lambda root: (root / 'extra').write_bytes(b'x'))), \
                    self.assertRaisesRegex(ValueError, 'integrity check failed: extra'):
                appimage.verify(archive, folder, self.root / 'verify')

    def test_pinned_tool_with_other_bytes_is_refused(self):
        for name in appimage.TOOLS:
            self.file('build/downloads/' + name, b'other')
        with self.assertRaisesRegex(ValueError, 'Dependency digest mismatch'):
            appimage.tools(self.root / 'build')


class ShardCacheTests(Linux):
    def project(self, name, provider='current'):
        self.file('cache/gcc/' + name)
        entry = dict(dll=str(self.root / 'cache/gcc' / name), provider_id=provider, page=1, snapshot='private')
        (self.root / 'cache/live-index.json').write_text(json.dumps(
            {'rom_sha1': 'x', 'captures': {'one': entry}}))
        module = types.SimpleNamespace(provider_identity=lambda arguments: 'current')
        spec = types.SimpleNamespace(loader=types.SimpleNamespace(exec_module=lambda _: None))
        arguments = argparse.Namespace(shard_cache_dir=self.root / 'cache', profile='release')
        data = {'game': {'sha1': 'x'}, 'package': {'prebuilt_native_shards': True}}
        with patch.object(application.importlib.util, 'spec_from_file_location', return_value=spec), \
                patch.object(application.importlib.util, 'module_from_spec', return_value=module):
            return application.prebuilt_shards(ENGINE, self.root / 'build', self.root / 'stage',
                                               self.root / 'bin', arguments, data)

    def test_shared_objects_are_projected_without_private_fields(self):
        self.assertEqual(self.project('page.so'), 1)
        index = json.loads((self.root / 'stage/live-shard-cache/live-index.json').read_text())
        self.assertEqual(index['captures']['one'], {'dll': 'gcc/page.so', 'provider_id': 'current', 'page': 1})
        self.assertTrue((self.root / 'stage/live-shard-cache/gcc/page.so').is_file())

    def test_other_libraries_and_other_builds_are_refused(self):
        for name in ('page.dll', 'page.stage.so'):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, 'completed native code'):
                self.project(name)
        with self.assertRaisesRegex(ValueError, 'No native shards match'):
            self.project('page.so', provider='older')


class ShardSessionTests(Linux):
    def compile(self, stdout, code=0):
        calls = []
        def run(command, **options):
            calls.append((command, options))
            return types.SimpleNamespace(returncode=code, stdout=stdout, stderr='why')
        with patch.object(shards.subprocess, 'run', side_effect=run), patch('builtins.print'), \
                patch.dict(os.environ, {'NDS_LIVE_OVERLAY_TIER': 'x'}):
            count = shards.compile_manifests(ENGINE, self.root / 'build', self.root / 'cache', 'x',
                                             [Path('a.json'), Path('b.json')], self.root / 'bin')
        return count, calls

    def test_every_manifest_reaches_the_live_provider(self):
        self.file('cache/gcc/one.so')
        self.file('cache/gcc/two.dll')
        count, calls = self.compile('x\nNDS_SHARD_RESULT compiled=1\n')
        self.assertEqual((count, len(calls)), (1, 2))
        for (command, options), name in zip(calls, ('a.json', 'b.json')):
            self.assertEqual(command[command.index('--manifest')+1], name)
            self.assertEqual(Path(command[command.index('--gcc')+1]).name, 'gcc')
            self.assertNotIn('NDS_LIVE_OVERLAY_TIER', options['env'])

    def test_hidden_session_starts_from_a_clean_private_stage(self):
        self.file('build/shard-session/player/bios/generated-identity.bin')
        rom = self.file('Original.nds')
        seen = {}
        def stage(engine, arguments):
            self.assertFalse(arguments.stage_dir.exists())
            self.assertEqual(arguments.profile, 'review')
            arguments.stage_dir.mkdir()
            return arguments.stage_dir
        def run(command, cwd, env, **_):
            seen.update(command=command, env=env)
            Path(command[command.index('--coverage-manifest')+1]).write_text('{}')
            return types.SimpleNamespace(returncode=0)
        arguments = argparse.Namespace(build_dir=self.root / 'build', stage_dir=None, profile='release', rom=rom,
                                       bios_dir=None, frames=600, input_script=self.file('route.txt'))
        with patch.object(application, 'stage', side_effect=stage), patch.object(pgo, 'training_rom', return_value=rom), \
                patch.object(shards.subprocess, 'run', side_effect=run), patch('builtins.print'):
            manifest = shards.session(ENGINE, arguments, {'game': {'sha1': 'x'}}, self.root / 'build/shard-session')
            self.assertTrue(manifest.is_file())
            arguments.build_dir = self.root / 'elsewhere'
            with self.assertRaises(ValueError):
                shards.session(ENGINE, arguments, {'game': {'sha1': 'x'}}, self.root / 'build/shard-session')
        self.assertEqual(seen['command'][seen['command'].index('--exit-at-frame')+1], '600')
        self.assertEqual((seen['env']['SDL_VIDEO_DRIVER'], seen['env']['NDS_FRONTEND_HIDDEN']), ('offscreen', '1'))

    def test_provider_failure_is_an_error(self):
        for stdout, code in (('NDS_SHARD_RESULT compiled=0', 1), ('', 0)):
            with self.subTest(code=code), self.assertRaisesRegex(ValueError, 'provider failed .*\n?.*why'):
                self.compile(stdout, code)


class TrainingTests(Linux):
    def test_wait_for_detached_runner_is_not_used_off_windows(self):
        self.assertTrue(callable(pgo.wait_runner))
        if os.name != 'nt':
            with self.assertRaisesRegex(ValueError, 'Windows'):
                pgo.wait_runner(1)


class ContainerTests(Linux):
    def arguments(self, **changes):
        title = self.root / 'title'
        self.file('title/game.toml', b'')
        self.file('title/ndsrecomp/tools/nds.py', b'')
        (title / '.git').mkdir(exist_ok=True)
        work = self.root / 'work'
        work.mkdir(exist_ok=True)
        base = dict(title=title, work=work, rom=None, input=[], ccache=None, image='image', name=None, shell=False)
        return argparse.Namespace(**{**base, **changes})

    def test_build_command(self):
        rom, script = self.file('Original (USA).nds'), self.file('route.txt')
        command = linux_container.run_command(self.arguments(rom=rom, input=[script]), ['--profile', 'release', 'build'])
        joined = '\n'.join(command)
        self.assertIn('target=/input/original.nds,readonly', joined)
        self.assertIn('target=/input/route.txt,readonly', joined)
        self.assertEqual(command[command.index('image')+1:],
                         ['python3', '/work/title/ndsrecomp/tools/nds.py', '--title', '/work/title/game.toml',
                          '--build-dir', '/work/out/build', '--rom', '/input/original.nds', '--profile', 'release', 'build'])
        self.assertIn('--rm', command)

    def test_worktree_and_missing_engine_are_refused(self):
        arguments = self.arguments()
        (arguments.title / 'ndsrecomp/tools/nds.py').unlink()
        with self.assertRaisesRegex(ValueError, 'submodule'):
            linux_container.run_command(arguments, ['build'])
        (arguments.title / '.git').rmdir()
        self.file('title/.git', b'gitdir: elsewhere')
        with self.assertRaisesRegex(ValueError, 'worktree'):
            linux_container.run_command(arguments, ['build'])


if __name__ == '__main__':
    unittest.main()
