"""Shared libraries, dependency closure and the C library floor of a Linux payload."""
from pathlib import Path, PurePosixPath
import re
import subprocess

MAGIC = b'\x7fELF'

# Player packages run on the oldest supported distribution release, Ubuntu 22.04.
FLOOR = {'GLIBC': (2, 35), 'GLIBCXX': (3, 4, 30), 'CXXABI': (1, 3, 13), 'GCC': (12, 0, 0)}

# Provided by every desktop Linux system. The C++ and GCC runtimes stay with the
# system: a graphics driver loaded into the game may need a newer one than ours.
SYSTEM_LIBRARIES = {
    'ld-linux-x86-64.so.2', 'libc.so.6', 'libm.so.6', 'libdl.so.2', 'libpthread.so.0', 'librt.so.1',
    'libgcc_s.so.1', 'libstdc++.so.6', 'libGL.so.1', 'libOpenGL.so.0', 'libEGL.so.1', 'libGLX.so.0',
}

RUNPATH = '$ORIGIN/lib'


def is_elf(path):
    with Path(path).open('rb') as source:
        return source.read(4) == MAGIC


def dynamic(path, objdump):
    """(needed libraries, run paths, required symbol versions) of one ELF file."""
    report = subprocess.check_output([str(objdump), '-p', str(path)], text=True, stderr=subprocess.STDOUT)
    needed = re.findall(r'^\s*NEEDED\s+(\S+)', report, re.MULTILINE)
    paths = [part for value in re.findall(r'^\s*(?:RUNPATH|RPATH)\s+(\S*)', report, re.MULTILINE)
             for part in value.split(':')]
    # "Version References" rows: hash, flags, index, name. Definitions of a
    # library's own versions have another shape and are not requirements.
    versions = re.findall(r'^\s*0x[0-9a-f]+\s+0x[0-9a-f]+\s+\d+\s+(\S+)', report, re.MULTILINE)
    return needed, paths, versions


def check_dependencies(files, objdump):
    """Check the Linux loader contract against staged paths only.

    `files` maps names inside the player folder to files. Every needed library
    is a system library, or is staged where the program's own relative run path
    looks. Returns the highest required version of each symbol-version family.
    """
    problems, floor = [], {}
    for name, path in sorted(files.items()):
        if not is_elf(path):
            continue
        needed, paths, versions = dynamic(path, objdump)
        folder = PurePosixPath(name).parent
        searched = []
        for entry in paths:
            if entry != '$ORIGIN' and not entry.startswith('$ORIGIN/'):
                problems.append(f'{name} has a run path outside the package: {entry or "(empty)"}')
                continue
            searched.append((folder/entry.removeprefix('$ORIGIN').lstrip('/')).as_posix())
        for library in needed:
            if library in SYSTEM_LIBRARIES:
                continue
            if not any((PurePosixPath(place)/library).as_posix() in files for place in searched):
                problems.append(f'{name} needs {library}')
        for version in versions:
            family, _, number = version.partition('_')
            if family not in FLOOR or not re.fullmatch(r'\d+(\.\d+)*', number):
                continue
            value = tuple(map(int, number.split('.')))
            floor[family] = max(floor.get(family, ()), value)
            if value > FLOOR[family]:
                problems.append(f'{name} needs {version}, newer than the supported '
                                f'{family}_{".".join(map(str, FLOOR[family]))}')
    if problems:
        raise ValueError('Shared library closure is broken: '+'; '.join(sorted(set(problems))))
    return {family: '.'.join(map(str, value)) for family, value in sorted(floor.items())}


def sdl_prefix(build):
    """The SDL3 installation that the application was configured with."""
    cache = Path(build)/'app/CMakeCache.txt'
    match = re.search(r'^SDL3_DIR:\w+=(.+)$', cache.read_text(), re.MULTILINE)
    if not match or match[1].endswith('NOTFOUND'):
        raise ValueError(f'The application build names no SDL3 installation: {cache}')
    return Path(match[1])


def runtime_libraries(build, objdump):
    """{staged name: source} of every library the player folder must carry."""
    build = Path(build)
    places = [p for p in sdl_prefix(build).parents if p.name.startswith('lib') or p.parent.name.startswith('lib')]
    result, queue = {}, [build/'app/nds-recomp', build/'runner/nds_runner']
    while queue:
        for library in dynamic(queue.pop(), objdump)[0]:
            target = 'lib/'+library
            if library in SYSTEM_LIBRARIES or target in result:
                continue
            source = next((place/library for place in places if (place/library).is_file()), None)
            if source is None:
                raise ValueError(f'Required runtime library missing: {library} (searched '
                                 +', '.join(map(str, places))+')')
            result[target] = source.resolve()
            queue.append(source)
    return result
