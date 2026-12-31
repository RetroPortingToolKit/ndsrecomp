"""Engine-owned, finite normal-Play training for optimized builds."""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

from . import application, host, release, title


def signature(engine: Path, args) -> str:
    """Invalidate training on source/configuration changes, not documentation."""
    digest = hashlib.sha256()
    files = subprocess.check_output(
        ['git', '-C', str(engine), 'ls-files', '-z', '--cached', '--others', '--exclude-standard'])
    for name in sorted(set(files.split(b'\0'))):
        if not name:
            continue
        path = engine / os.fsdecode(name)
        if path.is_file() and (path.suffix in {'.cpp', '.cc', '.cxx', '.c', '.h', '.hpp', '.inc', '.inl', '.in', '.S', '.s', '.cmake', '.py'}
                               or path.name == 'CMakeLists.txt'):
            digest.update(name + b'\0' + path.read_bytes())
    digest.update(subprocess.check_output(['git', '-C', str(engine), 'submodule', 'status']))
    for override in (args.sdk_root, args.ui_root):
        if override:
            digest.update(subprocess.check_output(['git', '-C', str(override), 'rev-parse', 'HEAD']))
            digest.update(subprocess.check_output(['git', '-C', str(override), 'diff', '--binary']))
    digest.update(args.title.read_bytes())
    compiler = args.toolchain_bin / host.executable('g++')
    digest.update(subprocess.check_output([str(compiler), '--version']))
    game = title.load(args.title)[1]['game']
    original_sha1 = release.digest(args.rom, 'sha1') if game.get('kind') == 'firmware' else game['sha1']
    digest.update(json.dumps({'profile': args.profile, 'ipo': args.ipo, 'lto_jobs':args.lto_jobs or args.jobs,
                              'function_native': args.function_native,
                              'rom': original_sha1,
                              'sdk': str(args.sdk_root), 'ui': str(args.ui_root)}, sort_keys=True).encode())
    return digest.hexdigest()


def profiles(build: Path):
    return sorted((build / 'runner').rglob('*.gcda'))


def wait_runner(pid: int) -> int:
    # The launcher owns Play; wait for the child it reports, never enumerate or
    # terminate another game. Finite guest fields own completion, not a timer.
    if os.name != 'nt':
        raise ValueError('Waiting for a detached runner is the Windows Play path')
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
    kernel.OpenProcess.restype = ctypes.c_void_p
    kernel.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    kernel.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
    kernel.CloseHandle.argtypes = [ctypes.c_void_p]
    handle = kernel.OpenProcess(0x00100000 | 0x1000, False, pid)
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        while kernel.WaitForSingleObject(handle, 1000) == 258:
            pass
        code = ctypes.c_uint32()
        if not kernel.GetExitCodeProcess(handle, ctypes.byref(code)):
            raise ctypes.WinError(ctypes.get_last_error())
        return code.value
    finally:
        kernel.CloseHandle(handle)


def training_rom(root: Path, rom: Path, game: dict) -> Path:
    """A fresh, hash-verified cartridge copy whose folder holds every sidecar.

    The runner derives the battery save (and the coverage-manifest fallback)
    from the cartridge path, so Play must never see the original's folder.
    The folder is rebuilt each run: no stale save, nothing beside the original
    is read back or written. It stays in the build tree and is never staged.
    """
    folder = root / 'training-rom'
    if folder.is_symlink() or (folder.exists() and
                               (not folder.is_dir() or folder.resolve() != folder.absolute())):
        raise ValueError(f'Unexpected linked or non-directory training folder: {folder}')
    if folder.exists():
        shutil.rmtree(folder)
    folder.mkdir()
    copy = folder / rom.name
    shutil.copyfile(rom, copy)
    digest = release.digest(copy, 'sha1')
    firmware = game.get('kind') == 'firmware'
    expected = release.digest(rom, 'sha1') if firmware else game['sha1']
    if digest != expected or (firmware and copy.stat().st_size not in {0x20000, 0x40000}):
        raise ValueError(f'Training cartridge copy does not match the title identity: {copy}')
    return copy


def train(engine: Path, args):
    build = args.build_dir.resolve()
    root = build / 'pgo'
    root.mkdir(exist_ok=True)
    stage_args = argparse.Namespace(**vars(args))
    stage_args.stage_dir = root / 'training-player-compiled'
    # This private instrumented stage is not a release package. Training must
    # not depend on a player's runtime cache or create precompiled shard DLLs.
    stage_args.profile = 'review'
    stage_args.shard_cache_dir = root / 'training-no-shards'
    stage = application.private_stage(engine, stage_args)
    _, data = title.load(args.title)
    rom = training_rom(root, args.rom.resolve(), data['game'])
    firmware = data['game'].get('kind') == 'firmware'
    bios_settings = ''
    if firmware:
        if not args.bios_dir:
            raise ValueError('Firmware Play training requires the original BIOS pair via --bios-dir')
        # Runtime inputs are isolated alongside the firmware; never compiled
        # into the executable or copied into a player/release stage.
        for name, size, digest in (
            ('biosnds7.rom', 16384, '24f67bdea115a2c847c8813a262502ee1607b7df'),
            ('biosnds9.rom', 4096, 'bfaac75f101c135e32e2aaf541de6b1be4c8c62d')):
            source = args.bios_dir / name
            binary = source.read_bytes()
            if len(binary) != size or hashlib.sha1(binary).hexdigest() != digest:
                raise ValueError('Firmware Play training requires the supported original BIOS pair')
            target = rom.parent / name
            target.write_bytes(binary)
            bios_settings += f'\n{name.split(".")[0]}_path={target.as_posix()}'
    appdata = root / 'appdata'
    settings = appdata / data['launcher']['profile'] / 'mods.ini'
    settings.parent.mkdir(parents=True, exist_ok=True)
    settings.write_text('settings_version=13\nrom_path=' + str(rom).replace('\\', '/') +
                        bios_settings + '\ndiagnostics=false\nfullscreen=0\nvolume=100\n', encoding='utf-8')
    env = {key: value for key, value in os.environ.items() if not key.startswith(('NDS_', 'LNG_'))}
    env.update(host.hidden_environment(appdata), LNG_SCRIPT='wait-ready;play', LNG_TEST_HIDDEN='1',
               NDS_FRONTEND_HIDDEN='1', NDS_FRONTEND_AUDIO_MUTE='1',
               NDS_FRONTEND_MAX_FRAMES='900', NDS_PGO_TRAINING='1')
    log = root / 'training-launcher.log'
    print('[pgo] Training 900 frontend iterations through normal hidden, muted Play', flush=True)
    with log.open('wb') as output:
        completed = subprocess.run([str(stage / host.executable('nds-recomp'))], cwd=stage, env=env,
                                   stdout=output, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
    match = re.search(r'Game started \(process (\d+)\); log: (.+)', log.read_text(errors='replace'))
    # Off Windows the game replaces the launcher process, so the status after
    # a reported start is the game's.
    if completed.returncode and (host.WINDOWS or not match):
        raise ValueError(f'PGO launcher failed ({completed.returncode}); see {log}')
    if not match:
        raise ValueError(f'Normal Play did not start the PGO runner; see {log}')
    code = wait_runner(int(match[1])) if host.WINDOWS else completed.returncode
    if code:
        raise ValueError(f'PGO runner failed ({code}); see {match[2]}')
    files = profiles(build)
    if not files:
        raise ValueError('PGO training produced no profiles; refusing an untrained optimized build')
    input_sha1 = release.digest(rom, 'sha1')
    receipt = {'frontend_iterations': 900, 'route': 'normal firmware boot' if firmware else 'normal cartridge boot',
               'input_sha1': input_sha1,
               'scope': 'compiler training only; frontend iterations do not prove guest video progress',
               'launcher_exit': completed.returncode if host.WINDOWS else 0,
               'runner_exit': code, 'runner_log': match[2], 'profile_files': len(files),
               'runner_sha256': release.sha256(stage / host.executable('nds_runner')),
               'unvisited_code': 'retains normal optimization through partial training'}
    (root / 'training.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')


def optimized_build(engine: Path, args, build_once):
    if args.toolchain_bin is None:
        raise ValueError('Optimized builds require --toolchain-bin')
    build = args.build_dir.resolve()
    stamp = build / 'pgo' / 'source.json'
    source = signature(engine, args)
    reuse = stamp.is_file() and json.loads(stamp.read_text()).get('signature') == source and profiles(build)
    if not reuse:
        # Delete only generated compiler counters inside this exact build tree.
        # Never delete a build tree, source, save or settings directory.
        for path in profiles(build):
            path.resolve().relative_to((build / 'runner').resolve())
            if path.is_symlink():
                raise ValueError(f'Unexpected linked profile: {path}')
            path.unlink()
        generate = argparse.Namespace(**vars(args)); generate.pgo = 'generate'
        build_once(generate)
        train(engine, generate)
        stamp.write_text(json.dumps({'signature': source}, indent=2) + '\n', encoding='utf-8')
    else:
        print('[pgo] Reusing matching source/compiler/title training', flush=True)
    use = argparse.Namespace(**vars(args)); use.pgo = 'use'
    build_once(use)
