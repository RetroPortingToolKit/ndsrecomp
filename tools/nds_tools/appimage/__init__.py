"""Write one staged player folder as a self-contained, verified AppImage."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import urllib.request

from .. import elf, release

# Fixed release tags, never "continuous": those files are rebuilt in place.
# The runtime is pinned too, so appimagetool never fetches one itself.
TOOLS = {
    'appimagetool-x86_64.AppImage': (
        'https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage',
        'ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0'),
    'runtime-x86_64': (
        'https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64',
        '2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d'),
}
PROGRAMS = ('nds-recomp', 'nds_runner')


def tools(build):
    folder = Path(build)/'downloads'
    folder.mkdir(parents=True, exist_ok=True)
    result = {}
    for name, (url, digest) in TOOLS.items():
        path = folder/name
        if not path.is_file():
            print(f'[package] fetching pinned {name}', flush=True)
            partial = folder/(name+'.part')
            urllib.request.urlretrieve(url, partial)
            partial.replace(path)
        if release.sha256(path) != digest:
            raise ValueError(f'Dependency digest mismatch: {name}')
        path.chmod(0o755)
        result[name] = path
    return result


def icon(artwork, destination):
    """A 256 pixel square icon from the title's cover, or a plain tile without one."""
    from PIL import Image
    canvas = Image.new('RGBA', (256, 256), (0, 0, 0, 0) if artwork else (162, 62, 64, 255))
    if artwork:
        with Image.open(artwork) as cover:
            cover = cover.convert('RGBA')
            cover.thumbnail((256, 256), Image.LANCZOS)
            canvas.paste(cover, ((256-cover.width)//2, (256-cover.height)//2))
    canvas.save(destination, 'PNG')


def desktop_entry(name, profile):
    if any(ord(character) < 32 for character in name):
        raise ValueError('The title name has control characters')
    return ('[Desktop Entry]\nType=Application\nName='+name.replace('\\', '\\\\')+' Recomp\n'
            f'Exec=nds-recomp\nIcon={profile}\nCategories=Game;\nTerminal=false\n')


def app_run(name, profile):
    text = (Path(__file__).with_name('AppRun.in')).read_text(encoding='utf-8')
    return text.replace('@NAME@', ' '.join(name.split())).replace('@PROFILE@', profile)


def app_dir(stage, folder, data, artwork=None):
    """Lay out the AppDir. It holds regular files only, with fixed modes."""
    profile = data['launcher']['profile']
    if not re.fullmatch(r'[A-Za-z0-9._-]+', profile):
        raise ValueError(f'The title profile is not a plain file name: {profile}')
    if folder.exists():
        shutil.rmtree(folder)
    shutil.copytree(stage, folder/'usr/bin')
    entry = desktop_entry(data['game']['name'], profile)
    for name in (f'{profile}.desktop', f'usr/share/applications/{profile}.desktop'):
        (folder/name).parent.mkdir(parents=True, exist_ok=True)
        (folder/name).write_text(entry, encoding='utf-8', newline='\n')
    picture = folder/f'usr/share/icons/hicolor/256x256/apps/{profile}.png'
    picture.parent.mkdir(parents=True)
    icon(artwork, picture)
    for name in (f'{profile}.png', '.DirIcon'):
        shutil.copyfile(picture, folder/name)
    (folder/'AppRun').write_text(app_run(data['game']['name'], profile), encoding='utf-8', newline='\n')
    for path in folder.rglob('*'):
        if path.is_file():
            path.chmod(0o755 if path.name == 'AppRun' or elf.is_elf(path) else 0o644)
        else:
            path.chmod(0o755)
    return folder


def contents(root):
    result = {}
    for path in Path(root).rglob('*'):
        if path.is_symlink():
            raise ValueError(f'Release links are not allowed: {path}')
        if path.is_file():
            result[path.relative_to(root).as_posix()] = path
    return result


def verify(archive, folder, scratch):
    """Read the finished file back: same names, same bytes, runnable programs."""
    if scratch.exists():
        shutil.rmtree(scratch)
    scratch.mkdir(parents=True)
    subprocess.run([str(archive.resolve()), '--appimage-extract'], cwd=scratch, check=True, stdout=subprocess.DEVNULL)
    expected, packed = contents(folder), contents(scratch/'squashfs-root')
    if expected.keys() != packed.keys():
        raise ValueError('Package integrity check failed: '+', '.join(sorted(expected.keys() ^ packed.keys())))
    for name, path in expected.items():
        if release.sha256(packed[name]) != release.sha256(path):
            raise ValueError(f'Package content mismatch: {name}')
    for name in ('AppRun', *('usr/bin/'+program for program in PROGRAMS)):
        if not os.access(packed[name], os.X_OK):
            raise ValueError(f'Package program is not executable: {name}')
    shutil.rmtree(scratch)


def write(engine, build, stage, archive, data, objdump, artwork=None):
    """Check a player stage, then pack it. Returns the AppImage's SHA-256."""
    build, stage, archive = Path(build), Path(stage).resolve(), Path(archive)
    if archive.exists():
        raise FileExistsError(f'Package already exists: {archive}')
    files = contents(stage)
    for name in files:
        release.validate_name(name)
    for program in PROGRAMS:
        if program not in files:
            raise ValueError(f'Missing release input: {program}')
    floor = elf.check_dependencies(files, objdump)
    print('[package] highest required system versions: '
          + ', '.join(f'{family} {version}' for family, version in floor.items()), flush=True)
    work = build/'appimage'
    folder = app_dir(stage, work/'AppDir', data, artwork)
    selected = tools(build)
    archive.parent.mkdir(parents=True, exist_ok=True)
    environment = {**os.environ, 'APPDIR': str(folder),
                   'APPIMAGETOOL_BIN': str(selected['appimagetool-x86_64.AppImage'])}
    subprocess.run(['bash', '-euo', 'pipefail', '-c', 'source "$1"; nds_package_appimage "$2" --runtime-file "$3"',
                    'package', str(Path(engine)/'tools/package_appimage.sh'), str(archive.resolve()),
                    str(selected['runtime-x86_64'])], env=environment, check=True)
    verify(archive, folder, work/'verify')
    return release.sha256(archive)
