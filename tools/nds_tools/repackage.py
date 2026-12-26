"""Package an existing release build tree without building it again.

`tools/nds.py package` always builds first, which records the checkout running
it as the build engine. This entry point skips that step so a newer engine
checkout whose changes since the built commit are packaging-only (see
application.packaging_engine) can package a release built at the title's pin.
Every check of application.package still applies. Usage, from the engine root:

    python -m tools.nds_tools.repackage --title <title>/game.toml --build-dir <build>
        --toolchain-bin <msys2>/mingw64/bin --archive <out.zip> [--stage-dir <dir>]

On Linux the archive is an AppImage and --toolchain-bin defaults to the
directory of the gcc on PATH.
"""
import argparse
from pathlib import Path
import sys

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from nds_tools import application, host
else:
    from . import application, host

ENGINE = Path(__file__).resolve().parents[2]


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--title', type=Path, required=True)
    p.add_argument('--build-dir', type=Path, required=True)
    p.add_argument('--toolchain-bin', type=Path, required=host.WINDOWS)
    p.add_argument('--archive', type=Path, required=True)
    p.add_argument('--stage-dir', type=Path)
    p.add_argument('--shard-cache-dir', type=Path,
                   help='Runtime-produced native shard cache to stage; defaults to the build native-shards directory')
    args = p.parse_args(argv)
    if args.build_dir.resolve().drive.upper() == 'C:':
        p.error('Choose a non-system build drive')
    if not (args.build_dir/'build-identity.json').is_file():
        p.error('Choose an existing release build tree')
    args.profile = 'release'
    args.toolchain_bin = host.toolchain_bin(args.toolchain_bin)
    if not args.toolchain_bin:
        p.error('No gcc on PATH; supply --toolchain-bin')
    print(application.package(ENGINE, args))


if __name__ == '__main__':
    main()
