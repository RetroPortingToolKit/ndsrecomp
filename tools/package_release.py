"""Stage shared DS runtime files or validate and archive a release payload."""
import argparse
from pathlib import Path
from nds_tools.release import archive_stage, stage_runtime_dlls
from nds_tools import host
from nds_tools.application import package_review
if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    stage = commands.add_parser("stage-runtime")
    stage.add_argument("--stage", type=Path, required=True)
    stage.add_argument("--runtime-bin", type=Path, required=True)
    stage.add_argument("--sdl-backend", action="append", choices=("SDL2", "SDL3"), required=True)
    archive = commands.add_parser("archive")
    archive.add_argument("--stage", type=Path, required=True)
    archive.add_argument("--out", type=Path, required=True)
    archive.add_argument("--objdump", type=Path)
    archive.add_argument("--embedded-python", action="store_true")
    review = commands.add_parser("private-review", help="Archive existing optimized review binaries; never release eligible")
    review.add_argument("--title", type=Path, required=True)
    review.add_argument("--build-dir", type=Path, required=True)
    review.add_argument("--stage", dest="stage_dir", type=Path, required=True)
    review.add_argument("--out", dest="archive", type=Path, required=True)
    review.add_argument("--toolchain-bin", type=Path, required=host.WINDOWS)
    review.add_argument("--shard-cache-dir", type=Path)
    review.set_defaults(profile="review")
    args = parser.parse_args()
    if args.command == "stage-runtime":
        print("Staged:", ", ".join(stage_runtime_dlls(args.stage, args.runtime_bin, args.sdl_backend)))
    elif args.command == "archive":
        print(archive_stage(args.stage, args.out, args.objdump, args.embedded_python), args.out)
    else:
        args.toolchain_bin = host.toolchain_bin(args.toolchain_bin)
        if not args.toolchain_bin:
            parser.error("No gcc on PATH; supply --toolchain-bin")
        print(package_review(Path(__file__).resolve().parent.parent,args),args.archive)
