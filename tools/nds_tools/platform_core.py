"""Build and packaging helpers from the engine's pinned platform core."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'external/shared-cores/recomp-platform-core'))
from linux import appimage
from recomp_archive import write_mapped_zip
from recomp_windows import imports, stage_runtime_files
from recomp_build import build_command, configure_command
from recomp_toolchain import cmake_compilers, executable as resolve_tool, prepend_path
