#!/usr/bin/env python3
"""Run the shared builder in the pinned Linux release container.

    python tools/linux_container.py --title <title checkout> --work <directory> \\
        [--rom original.nds] [--input FILE ...] -- <tools/nds.py arguments>

The container is defined by packaging/linux. Everything that a build writes
goes to --work on the host, never into the container or its image:

    /work/title  the title checkout, with this engine as its submodule
    /work/out    --work; the build tree is /work/out/build
    /ccache      --ccache, shared by every checkout and title
    /input       --rom as /input/original.nds, each --input by its file name;
                 read only

--title, --build-dir, --rom and --cache-dir are passed to tools/nds.py. With
--shell the words after -- are a command to run instead of builder arguments.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys

ENGINE = Path(__file__).resolve().parents[1]
IMAGE = 'nds-linux-release:ubuntu22.04'
RECIPE = 'packaging/linux/release.Dockerfile'


def image_command(image, base=None):
    return ['docker', 'build', '-t', image, '-f', str(ENGINE/RECIPE),
            *(['--build-arg', f'BASE_IMAGE={base}'] if base else []), str(ENGINE)]


def mount(source, target, read_only=False):
    # --mount, unlike -v, refuses a missing source instead of creating it.
    value = f'type=bind,source={Path(source).resolve()},target={target}'
    if ',' in str(source):
        raise ValueError(f'Docker cannot mount a path with a comma: {source}')
    return ['--mount', value+(',readonly' if read_only else '')]


def run_command(args, words):
    title = args.title.resolve()
    title = title if title.is_dir() else title.parent
    if not (title/'game.toml').is_file():
        raise ValueError(f'Not a title checkout: {title}')
    if not (title/'.git').is_dir():
        raise ValueError('Use a normal clone of the title: a git worktree names a directory outside the container')
    if not (title/'ndsrecomp/tools/nds.py').is_file():
        raise ValueError('The title checkout has no engine: git submodule update --init --recursive')
    command = ['docker', 'run', '--rm', '--init', '--workdir', '/work/out',
               *mount(title, '/work/title'), *mount(args.work, '/work/out'),
               '--env', 'NDS_CACHE_DIR=/work/out/cache', '--env', 'HOME=/work/out/home',
               '--env', 'PYTHONDONTWRITEBYTECODE=1',
               # The mounted checkout belongs to the host's user.
               '--env', 'GIT_CONFIG_COUNT=1', '--env', 'GIT_CONFIG_KEY_0=safe.directory',
               '--env', 'GIT_CONFIG_VALUE_0=*']
    if args.name:
        command += ['--name', args.name]
    if hasattr(os, 'getuid'):
        command += ['--user', f'{os.getuid()}:{os.getgid()}']
    if args.ccache:
        command += [*mount(args.ccache, '/ccache'), '--env', 'CCACHE_DIR=/ccache']
    else:
        command += ['--env', 'CCACHE_DISABLE=1']
    if args.rom:
        command += mount(args.rom, '/input/original.nds', True)
    names = {'original.nds'}
    for path in args.input:
        if path.name in names:
            raise ValueError(f'Two inputs have the same name: {path.name}')
        names.add(path.name)
        command += mount(path, '/input/'+path.name, True)
    command.append(args.image)
    if args.ccache:
        command.append('nds-ccache-run')
    if args.shell:
        return [*command, *words]
    return [*command, 'python3', '/work/title/ndsrecomp/tools/nds.py', '--title', '/work/title/game.toml',
            '--build-dir', '/work/out/build', *(['--rom', '/input/original.nds'] if args.rom else []), *words]


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    words = []
    if '--' in argv:
        at = argv.index('--')
        argv, words = argv[:at], argv[at+1:]
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--title', type=Path, required=True, help='Title checkout, or its game.toml')
    p.add_argument('--work', type=Path, required=True, help='Host directory for everything the build writes')
    p.add_argument('--rom', type=Path)
    p.add_argument('--input', type=Path, action='append', default=[], help='Extra read-only file at /input/<name>')
    p.add_argument('--ccache', type=Path, default=os.environ.get('NDS_LINUX_CCACHE_DIR'),
                   help='Persistent compiler cache directory (or NDS_LINUX_CCACHE_DIR)')
    p.add_argument('--image', default=IMAGE)
    p.add_argument('--base-image', help='Toolchain image for building --image, instead of the pinned one')
    p.add_argument('--name', help='Container name')
    p.add_argument('--shell', action='store_true')
    args = p.parse_args(argv)
    if not words:
        p.error('Give tools/nds.py arguments, or a command with --shell, after --')
    for path in filter(None, (args.work, args.ccache)):
        if path.resolve().drive.upper() == 'C:':
            p.error(f'Choose a non-system drive: {path}')
        path.mkdir(parents=True, exist_ok=True)
    (args.work/'home').mkdir(exist_ok=True)
    try:
        command = run_command(args, words)
    except ValueError as error:
        p.error(str(error))
    if subprocess.run(['docker', 'image', 'inspect', args.image], stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL).returncode:
        subprocess.run(image_command(args.image, args.base_image), check=True)
    print('[container] '+subprocess.list2cmdline(command), flush=True)
    return subprocess.run(command).returncode


if __name__ == '__main__':
    sys.exit(main())
