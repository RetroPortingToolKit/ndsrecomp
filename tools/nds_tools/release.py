"""Common portable release payload checks and verified ZIP writing."""
import hashlib
import json
import re
from pathlib import Path, PurePosixPath
from .platform_core import payload, sha256, stage_runtime_files, write_entries


def digest(path, algorithm):
    """Hexadecimal digest of a file (hashlib.file_digest needs Python 3.11)."""
    result = hashlib.new(algorithm)
    with Path(path).open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            result.update(chunk)
    return result.hexdigest()


def validate_name(name):
    path = PurePosixPath(name)
    if (not name or "\\" in name or path.is_absolute() or ".." in path.parts
            or ":" in name or name.endswith("/")):
        raise ValueError(f"Unsafe archive path: {name}")
    tools={'python.exe','pythonw.exe','tcc.exe','gcc.exe','g++.exe','clang.exe','clang++.exe',
           'cmake.exe','ninja.exe','nds_recompile.exe','compile_live_shards.py',
           'runtime_arm.h','nds_cycles.h','runtime_arm_types.h'}
    # The same tools as Linux programs; python3.10 and tcc-runtime included.
    linux_tools={'nds_recompile','cmake','ninja','gcc','g++','clang','clang++'}
    if (path.name.casefold() in tools | linux_tools
            or re.fullmatch(r'python(\d+(\.\d+)*)?(-runtime)?|tcc(-runtime)?', path.name.casefold())
            or {'overlay_toolchain','developer-toolchain'} & {part.casefold() for part in path.parts}):
        raise ValueError(f"Developer build tool is not a player payload: {name}")
    if (path.suffix.lower() in {".nds", ".rom", ".sav", ".ndss", ".bin", ".gpr"}
            or "generated" in {part.casefold() for part in path.parts}
            or "psx.enhancement.cd-speed" in name or "psx.enhancement.fast-loading" in name):
        raise ValueError(f"Private or derived payload: {name}")


def write_archive(out, files, extra=None):
    extra = extra or {}
    if set(files) & set(extra):
        raise ValueError("Duplicate release entries")
    names = list(files) + list(extra)
    for name in names:
        validate_name(name)
    for path in files.values():
        if not Path(path).is_file():
            raise ValueError(f"Missing release input: {path}")
    out = Path(out)
    out.parent.mkdir(parents=True, exist_ok=True)
    entries = [(name, Path(path)) for name, path in sorted(files.items())]
    entries.extend((name, value.encode('utf-8') if isinstance(value, str) else value)
                   for name, value in sorted(extra.items()))
    identity = (json.loads(Path(files['build-identity.json']).read_text(encoding='utf-8'))
                if 'build-identity.json' in files else {})
    data = payload(entries, sources=identity, notices=[name for name in names if name.startswith('licenses/')])
    write_entries(out, data)
    return sha256(out)


def runtime_dll_files(runtime_bin, backends):
    """Select the common MinGW/SDL runtime closure before copying any file."""
    backends = tuple(dict.fromkeys(backends))
    if not backends or any(name not in {"SDL2", "SDL3"} for name in backends):
        raise ValueError("Select SDL2 and/or SDL3 for the release runtime")
    names = [name + ".dll" for name in backends]
    names += ["libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll"]
    if "SDL3" in backends:
        names.append("libiconv-2.dll")
    files = {name: Path(runtime_bin) / name for name in names}
    for source in files.values():
        if not source.is_file():
            raise ValueError(f"Required runtime DLL missing: {source}")
    return files


def stage_runtime_dlls(stage, runtime_bin, backends):
    stage = Path(stage)
    if not stage.is_dir() or stage.is_symlink():
        raise ValueError("Runtime stage must be an existing real directory")
    files = runtime_dll_files(runtime_bin, backends)
    for name in files:
        if (stage / name).exists() or (stage / name).is_symlink():
            raise ValueError(f"Runtime stage already contains {name}")
    stage_runtime_files(stage, files)
    return list(files)


def archive_stage(stage, out):
    """Archive a player stage. The shared writer checks that no library is missing."""
    stage = Path(stage).resolve()
    files = {}
    for path in stage.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"Release links are not allowed: {path}")
        if path.is_file():
            path.resolve().relative_to(stage)
            files[path.relative_to(stage).as_posix()] = path
    return write_archive(out, files)
