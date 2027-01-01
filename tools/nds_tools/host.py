"""What differs between the build hosts: program names, toolchain and libraries."""
import os
from pathlib import Path
import shutil
from .platform_core import prepend_path, resolve_tool

WINDOWS = os.name == 'nt'


def executable(name):
    """A program's file name on this host."""
    return name+'.exe' if WINDOWS else name


def library_suffix():
    return '.dll' if WINDOWS else '.so'


def toolchain_bin(selected=None):
    """The selected toolchain directory, else the one that holds gcc on PATH."""
    if selected:
        return Path(selected)
    found = shutil.which(executable('gcc'))
    return Path(found).parent if found else None


def tool(compiler, name):
    """A build tool that belongs to the selected toolchain.

    A MinGW toolchain directory holds everything. On Linux CMake, Ninja and
    binutils may be in other directories, so PATH decides; a toolchain
    directory that is not on PATH comes before it.
    """
    if WINDOWS:
        return resolve_tool(executable(name), bin_dir=compiler)
    path = os.environ.get('PATH', os.defpath)
    if str(compiler) not in path.split(os.pathsep):
        path = prepend_path({'PATH': path}, compiler)['PATH']
    return resolve_tool(name, path=path)


def cmake_flags():
    """Shipped Linux programs find their bundled libraries beside themselves.

    The relative path is linked in, so no launch script exports
    LD_LIBRARY_PATH to the programs of the player's system.
    """
    if WINDOWS:
        return []
    return ['-DCMAKE_BUILD_WITH_INSTALL_RPATH=ON', '-DCMAKE_INSTALL_RPATH=$ORIGIN/lib']


def hidden_environment(settings):
    """Environment for an unattended launcher or game run with no visible window."""
    if WINDOWS:
        return {'APPDATA': str(settings)}
    # SDL's offscreen driver needs no display server and cannot show a window.
    return {'XDG_CONFIG_HOME': str(settings), 'XDG_DATA_HOME': str(settings/'data'),
            'XDG_CACHE_HOME': str(settings/'cache'),
            'SDL_VIDEO_DRIVER': 'offscreen', 'SDL_AUDIO_DRIVER': 'dummy'}
