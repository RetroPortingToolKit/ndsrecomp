"""Attribute the libraries and compiler runtime of a Linux payload; fail closed.

The owner of an installed file comes from the distribution package database
(dpkg). A library built from source, such as SDL3 in the release container,
is attributed to its installation prefix, whose licence text must be installed
with it. The licence text of every owner is staged as licenses/linux/<owner>.
"""
from pathlib import Path
import re
import subprocess

# Code the GCC driver links into every program: C start-up objects, the static
# part of the C library and the GCC support library, plus C++ header code.
ALWAYS_LINKED = ('crt1.o', 'crtbeginS.o', 'libc_nonshared.a', 'libgcc.a', 'libstdc++.a')


def installed(path):
    """Package fields for one installed file, or None when no package owns it."""
    path = str(path)
    # A merged /usr keeps some files registered under their former directory.
    for name in dict.fromkeys([path, path.removeprefix('/usr'), '/usr'+path]):
        found = subprocess.run(['dpkg-query', '--search', name], capture_output=True, text=True)
        for line in found.stdout.splitlines():
            owner, _, file = line.partition(': ')
            if file == name and not owner.startswith('diversion '):
                fields = subprocess.check_output(
                    ['dpkg-query', '--show', '--showformat',
                     '${Package}\\t${Version}\\t${source:Package}\\t${source:Version}', owner.split(',')[0]], text=True)
                return dict(zip(('package', 'version', 'source', 'source_version'), fields.split('\t')))
    return None


def toolchain_files(gcc):
    result = []
    for name in ALWAYS_LINKED:
        path = Path(subprocess.check_output([str(gcc), f'-print-file-name={name}'], text=True).strip())
        if not path.is_absolute():
            raise ValueError(f'Cannot attribute statically linked toolchain file: {name}')
        result.append(path.resolve())
    return result


class Attribution:
    """Owners of the installed files in one stage, with their staged notices."""

    def __init__(self, text, documents='/usr/share/doc'):
        self.text = text
        self.documents = Path(documents)
        self.packages = {}

    def owner(self, path):
        """(owner name, [staged notice names]) of one installed file."""
        path = Path(path).resolve()
        fields = installed(path)
        if fields is not None:
            name, licence = fields['package'], self.documents/fields['package']/'copyright'
            origin = {key: fields[key] for key in ('version', 'source', 'source_version')}
        else:
            library = re.match(r'lib(\w+)\.so', path.name)
            if not library:
                raise ValueError(f'Installed file has no package: {path}')
            name = library[1]
            prefix = next((parent.parent for parent in path.parents if parent.name.startswith('lib')), None)
            licence = Path(prefix or '/')/'share/licenses'/name/'LICENSE.txt'
            origin = {'version': path.name.partition('.so.')[2], 'source': f'{name}, built from source'}
        if name not in self.packages:
            if not licence.is_file():
                raise ValueError(f'Installed package has no licence text: {name} ({licence})')
            self.packages[name] = dict(origin, notices=[self.text(licence.resolve(), f'linux/{name}/{licence.name}')])
        return name, self.packages[name]['notices']

    def runtime(self, gcc):
        """Notices of the toolchain code inside every program this build links."""
        return list(dict.fromkeys(name for path in toolchain_files(gcc) for name in self.owner(path)[1]))
