"""Build and packaging helpers from the engine's pinned platform core."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'external/shared-cores/recomp-platform-core'))
import recomp_closure
from linux import appimage
from recomp_archive import payload, sha256, write_entries, write_mapped_zip
from recomp_windows import imports, stage_runtime_files
from recomp_project import read_manifest
from recomp_build import build_command, configure_command
from recomp_toolchain import (cmake_compilers, executable as resolve_tool, extract_pinned,
                              fetch_pinned, prepend_path)
