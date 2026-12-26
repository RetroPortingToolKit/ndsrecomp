"""Produce a title's native shard cache from hidden play of the built runner.

Code that no static bank covers runs in the counted interpreter, and the
runner records its pages in a coverage manifest. This step plays a finite
route with no visible window, or takes manifests from earlier sessions, and
gives them to the existing live provider (tools/compile_live_shards.py). The
result is the `native-shards` cache that staging projects into a package.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from . import application, host, pgo, title


def session(engine, args, data, root):
    """Run the built game hidden for args.frames; returns its coverage manifest."""
    stage_args = argparse.Namespace(**vars(args))
    # A private stage with no shards: a page that a shard already serves would
    # not be observed again. It is never a player package.
    stage_args.stage_dir, stage_args.profile = root/'player', 'review'
    stage_args.shard_cache_dir = root/'no-shards'
    stage = application.private_stage(engine, stage_args)
    rom = pgo.training_rom(root, args.rom.resolve(), data['game'])
    output = root/'session'
    if output.exists():
        shutil.rmtree(output)
    output.mkdir()
    manifest = output/'coverage.json'
    command = [stage/host.executable('nds_runner'), '--config', 'game.toml']
    if data['game'].get('kind') == 'firmware':
        if not args.bios_dir:
            raise ValueError('A firmware session requires the original BIOS pair via --bios-dir')
        command += ['--boot', 'firmware', '--firmware-path', rom,
                    '--bios7-path', args.bios_dir.resolve()/'biosnds7.rom',
                    '--bios9-path', args.bios_dir.resolve()/'biosnds9.rom']
    else:
        command += ['--boot', 'direct', '--rom', rom, '--freebios', '--generated-firmware']
    command += ['--network', 'off', '--save-path', output/'session.sav',
                '--diagnostics', 'on', '--diagnostics-dir', output/'diagnostics', '--coverage-manifest', manifest,
                # One picture, of the last frame, shows where the route ended.
                '--capture-out', output/'pictures', '--capture-from', args.frames, '--capture-to', args.frames,
                '--exit-at-frame', args.frames]
    if args.input_script:
        command += ['--input-script', args.input_script.resolve()]
    env = {key: value for key, value in os.environ.items() if not key.startswith(('NDS_', 'LNG_'))}
    env.update(host.hidden_environment(output/'settings'), NDS_FRONTEND_HIDDEN='1', NDS_FRONTEND_AUDIO_MUTE='1')
    log = output/'runner.log'
    print(f'[shards] playing {args.frames} frames hidden', flush=True)
    with log.open('wb') as stream:
        code = subprocess.run(list(map(str, command)), cwd=stage, env=env, stdout=stream, stderr=subprocess.STDOUT,
                              stdin=subprocess.DEVNULL,
                              creationflags=subprocess.CREATE_NO_WINDOW if host.WINDOWS else 0).returncode
    if code or not manifest.is_file():
        raise ValueError(f'The shard session failed ({code}); see {log}')
    return manifest


def compile_manifests(engine, build, cache, sha1, manifests, compiler, backend='gcc'):
    """Compile every page of the manifests; returns the number of libraries."""
    command = [sys.executable, '-B', engine/'tools/compile_live_shards.py', '--cache', cache, '--rom-sha1', sha1,
               '--ndsrecomp-root', engine, '--compiler', backend,
               '--recompiler', build/'generation/recompiler'/host.executable('nds_recompile'),
               '--runner-build', build/'runner', '--runner-exe', build/'runner'/host.executable('nds_runner'),
               '--gcc', compiler/host.executable('gcc'), '--include-roots']
    if backend == 'tcc':
        tools = application.developer_toolchain(engine, build, compiler)
        command += ['--tcc', tools/'tcc'/host.executable('tcc')]
    # The provider takes its batch bound from the runner; here every page is wanted.
    env = {key: value for key, value in os.environ.items() if not key.startswith('NDS_LIVE_OVERLAY_')}
    for manifest in manifests:
        done = subprocess.run([*map(str, command), '--manifest', str(manifest), '--max-pages', str(1 << 20)],
                              env=env, capture_output=True, text=True)
        result = re.search(r'^NDS_SHARD_RESULT .+$', done.stdout, re.MULTILINE)
        if done.returncode or not result:
            raise ValueError(f'The native shard provider failed ({done.returncode}) for {manifest}:\n'
                             +(done.stdout+done.stderr)[-4000:])
        print(f'[shards] {Path(manifest).name}: {result[0].removeprefix("NDS_SHARD_RESULT ")}', flush=True)
    return len(list((cache/backend).glob('*'+host.library_suffix())))


def produce(engine, args):
    _, data = title.load(args.title)
    build = args.build_dir.resolve()
    compiler = args.toolchain_bin.resolve()
    cache = (args.shard_cache_dir or build/'native-shards').resolve()
    manifests = [path.resolve() for path in args.coverage_manifest]
    if args.frames:
        root = build/'shard-session'
        root.mkdir(parents=True, exist_ok=True)
        manifests.append(session(engine, args, data, root))
    count = compile_manifests(engine, build, cache, data['game']['sha1'], manifests, compiler, args.shard_backend)
    return f'[shards] {count} {args.shard_backend} native shard(s) in {cache}'
