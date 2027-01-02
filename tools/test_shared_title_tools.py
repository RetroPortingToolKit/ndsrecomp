"""Focused public tests for shared title tooling (no retail image required)."""
import json
from pathlib import Path
import socket
import struct
import tempfile
import threading
import types
import unittest
from unittest.mock import patch
from nds_tools import cartridge, debug, release, title
import nds


class SharedToolTests(unittest.TestCase):
    def test_overlay_rejects_size_and_address_wrap_before_write(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            overlay = types.SimpleNamespace(data=b'123', ramSize=4, ramAddress=0x02000000, bssSize=0)
            with self.assertRaises(SystemExit):
                cartridge.extract_overlay(2, overlay, out)
            overlay.ramSize = 3
            overlay.ramAddress = 0xffffffff
            with self.assertRaises(SystemExit):
                cartridge.extract_overlay(2, overlay, out)
            self.assertEqual(list(out.iterdir()), [])

    def test_function_code_is_the_default_and_never_stops_a_build(self):
        def ask(choice, profile='review', kind='cartridge', failure=None):
            args = types.SimpleNamespace(function_native=choice, profile=profile)
            with patch('nds.function_native', return_value='functions', side_effect=failure) as made, patch('builtins.print'):
                return (*nds.function_code(args, {'game': {'kind': kind}}, Path('out'), 'recompiler'), made.called)
        for profile in ('quick', 'review', 'release'):
            self.assertEqual(ask('auto', profile), ('functions', '', True))
        self.assertEqual(ask('auto', 'lle')[::2], ('', False))
        self.assertEqual(ask('auto', kind='firmware')[::2], ('', False))
        self.assertEqual(ask('off'), ('', 'left out', False))
        broken = nds.subprocess.CalledProcessError(1, 'nds_recompile')
        self.assertEqual(ask('auto', failure=broken), ('', 'no usable function map', True))
        with self.assertRaises(nds.subprocess.CalledProcessError):
            ask('on', failure=broken)

    @staticmethod
    def programs_of_function_code(out, recompiler):
        with patch('nds.run') as run:
            nds.function_native(None, out, recompiler)
        argv = run.call_args.args[0]; programs = []
        for i, a in enumerate(argv):
            if a == '--program': programs.append(tuple(argv[i + 1:i + 3]))
            if a == '--programs':
                listed = [argv[i + 1].parent / name for name in argv[i + 1].read_text().splitlines()]
                programs += zip(listed[::2], listed[1::2])
        return programs[:-1]     # without the BIOS

    def test_function_code_reads_the_configuration_of_each_bank(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder); inputs = out / 'banks' / 'inputs'; inputs.mkdir(parents=True)
            # One bank without coverage keeps the title's own file, outside the inputs.
            own = out / 'overlay.toml'; merged = inputs / 'main.toml'; recompiler = out / 'recompiler'
            cartridge = [(inputs / (n + '.toml'), inputs / (n + '.bin')) for n in ('cartridge/arm9', 'ov0', 'ov1')]
            (inputs / 'cartridge').mkdir()
            for path in (own, merged, recompiler, inputs / 'main.bin', inputs / 'overlay.bin', *sum(cartridge, ())):
                path.write_text('')
            (out / 'banks' / 'bank-plan.json').write_text(json.dumps([
                {'name': 'overlay', 'cpu': 'arm9', 'role': 'overlay', 'config_path': str(own)},
                {'name': 'main', 'cpu': 'arm9', 'role': 'main', 'config_path': str(merged)},
                {'name': 'other', 'cpu': 'arm7', 'role': 'main', 'config_path': 'none'}]))
            with self.assertRaisesRegex(ValueError, 'cartridge title'):
                self.programs_of_function_code(out, recompiler)
            (inputs / 'arm9-overlays.txt').write_text('ov0.toml\nov0.bin\nov1.toml\nov1.bin\n')
            self.assertEqual(self.programs_of_function_code(out, recompiler),
                             [(merged, inputs / 'main.bin'), cartridge[0], (own, inputs / 'overlay.bin'), *cartridge[1:]])

    def test_function_code_covers_overlays_that_are_no_bank(self):
        # A cartridge with four overlays, of which one is only cleared memory. The title
        # lists one overlay and part of the main program, and not the main program itself.
        def overlay(number, address, data):
            return types.SimpleNamespace(data=data, ramSize=len(data), ramAddress=address, bssSize=32, fileID=number,
                                         staticInitStart=address, staticInitEnd=address + 4, compressed=False, compressedSize=0)
        main, table = bytes(range(64)), {0: overlay(0, 0x02010000, b'\1' * 16), 1: overlay(1, 0x02010000, b'\2' * 32),
                                         2: overlay(2, 0x02020000, b''), 7: overlay(7, 0x02010000, b'\3' * 8)}
        rom = types.SimpleNamespace(arm9=main, arm7=b'\0' * 8, arm9RamAddress=0x02000000, arm7RamAddress=0x02380000,
                                    arm9EntryAddress=0x02000010, arm7EntryAddress=0x02380000, loadArm9Overlays=lambda: table)
        library = {'ndspy': types.ModuleType('ndspy')}
        for name, value in (('rom', dict(NintendoDSRom=lambda image: rom)), ('codeCompression', dict(decompress=bytes)),
                            ('code', dict(MainCodeFile=lambda *a: types.SimpleNamespace(sections=[])))):
            module = library['ndspy.' + name] = types.ModuleType('ndspy.' + name); vars(module).update(value)
            setattr(library['ndspy'], name, module)
        with tempfile.TemporaryDirectory() as folder, patch.dict('sys.modules', library):
            out = Path(folder); recompiler = out / 'recompiler'; recompiler.write_text('')
            image = out / 'game.nds'; image.write_bytes(b'cartridge')
            manifest = out / 'game.toml'
            manifest.write_text(f'''
[game]
name = "Test"
sha1 = "{cartridge.sha1(b'cartridge')}"
rom_size = 9
[build]
banks = [{{ name = "listed", cpu = "arm9", role = "overlay", image = "overlay:1" }},
         {{ name = "slice", cpu = "arm9", role = "capture", recipe = "slice", load_address = 0x01ff8000, entry_pc = 0x01ff8000 }}]
[build.images.slice]
size = 8
segments = [{{ source = "arm9", offset = 8, at = 0, size = 8 }}]
''')
            title.prepare(manifest, image, out / 'banks', 'review')
            found = []
            for config, binary in self.programs_of_function_code(out, recompiler):
                spec = title.tomllib.loads(config.read_text())
                self.assertEqual(spec['identity']['sha1'], cartridge.sha1(binary.read_bytes()))
                found.append((spec['program']['id'], spec['program']['load_address'], binary.read_bytes(),
                              spec.get('overlay', {}).get('static_init_start')))
            # Preparing again changes no file, or every build would make the functions anew.
            times = lambda: {path: path.stat().st_mtime_ns for path in (out / 'banks').rglob('*') if path.is_file()}
            before = times()
            title.prepare(manifest, image, out / 'banks', 'review')
            again = times()
        self.assertEqual(found, [
            ('cartridge_arm9', 0x02000000, main, None),
            ('listed_ov001', 0x02010000, b'\2' * 32, 0x02010000), ('slice', 0x01ff8000, main[8:16], None),
            ('cartridge_ov000', 0x02010000, b'\1' * 16, 0x02010000), ('cartridge_ov001', 0x02010000, b'\2' * 32, 0x02010000),
            ('cartridge_ov007', 0x02010000, b'\3' * 8, 0x02010000)])
        self.assertEqual(again, before)

    def test_title_can_keep_the_jit(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'game.toml'
            game = '[game]\nsha1 = "' + '0' * 40 + '"\n'
            for value in ('function-native', 'jit'):
                path.write_text(game + f'[execution]\narm9 = "{value}"\n')
                self.assertEqual(title.load(path)[1]['execution']['arm9'], value)
            path.write_text(game + '[execution]\narm9 = "legacy"\n')
            with self.assertRaisesRegex(ValueError, 'execution.arm9'):
                title.load(path)

    def test_fragmented_and_buffered_protocol(self):
        server = socket.socket()
        self.addCleanup(server.close)
        server.bind(('127.0.0.1', 0))
        server.listen()
        def serve():
            conn, _ = server.accept()
            with conn:
                conn.recv(4096)
                conn.sendall(b'{"v":')
                conn.sendall(b'1}\n{"v":2}\n')
                conn.recv(4096)
        thread = threading.Thread(target=serve)
        thread.start()
        with debug.CaptureClient(server.getsockname()[1]) as client:
            self.assertEqual(client.command('a'), {'v': 1})
            self.assertEqual(client.cmd('b'), {'v': 2})
        thread.join()

    def test_transport_timeout_preserves_owned_runner(self):
        class Process:
            pid = 12
            def terminate(self):
                raise AssertionError('healthy runner was terminated')
        with self.assertRaisesRegex(RuntimeError, 'remains running'):
            debug.finish_owned(Process(), TimeoutError())

    def test_runtime_dll_staging_is_complete_before_copy(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            runtime, stage = root / "runtime", root / "stage"
            runtime.mkdir(); stage.mkdir()
            names = ("SDL2.dll", "SDL3.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll", "libiconv-2.dll")
            for name in names[:-1]:
                (runtime / name).write_bytes(name.encode())
            with self.assertRaisesRegex(ValueError, "libiconv"):
                release.stage_runtime_dlls(stage, runtime, ("SDL2", "SDL3"))
            self.assertEqual(list(stage.iterdir()), [])
            (runtime / names[-1]).write_bytes(names[-1].encode())
            self.assertEqual(set(release.stage_runtime_dlls(stage, runtime, ("SDL2", "SDL3"))), set(names))
            for name in names:
                self.assertEqual((stage / name).read_bytes(), (runtime / name).read_bytes())

    def test_archive_checks_payload_and_contents(self):
        for name in ('../bad', '/bad', 'C:/bad', 'bad\\name', 'game.nds', 'generated/a.c', 'Generated/a.c', 'save.sav', 'scene.ndss'):
            with self.subTest(name=name), self.assertRaises(ValueError):
                release.validate_name(name)
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            stage = out / 'stage'
            stage.mkdir()
            (stage / 'README.txt').write_text('fixture')
            digest = release.archive_stage(stage, out / 'fixture.zip')
            self.assertEqual(digest, release.sha256(out / 'fixture.zip'))
            # A Windows program that loads missing.dll at start.
            program = bytearray(1024)
            program[:2], program[0x80:0x84] = b'MZ', b'PE\0\0'
            struct.pack_into('<I', program, 0x3c, 0x80)
            struct.pack_into('<HH', program, 0x84, 0x8664, 1)
            struct.pack_into('<H', program, 0x94, 240)
            struct.pack_into('<H', program, 0x98, 0x20b)
            struct.pack_into('<H', program, 0x98 + 68, 3)
            struct.pack_into('<III', program, 0x98 + 108, 16, 0, 0)
            struct.pack_into('<II', program, 0x98 + 120, 0x1000, 40)
            struct.pack_into('<IIII', program, 0x188 + 8, 512, 0x1000, 512, 512)
            struct.pack_into('<I', program, 512 + 12, 0x1064)
            program[612:624] = b'missing.dll\0'
            (stage / 'player.exe').write_bytes(program)
            with self.assertRaisesRegex(ValueError, 'missing.dll'):
                release.archive_stage(stage, out / 'broken.zip')
            self.assertFalse((out / 'broken.zip').exists())


if __name__ == '__main__':
    unittest.main()
