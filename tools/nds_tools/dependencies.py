"""Pinned build-only prerequisites; no installation or machine-wide changes."""
from pathlib import Path, PurePosixPath
import tempfile
import shutil
from .platform_core import extract_pinned, fetch_pinned

# Official release metadata:
# https://archives.boost.io/release/1.85.0/source/boost_1_85_0.tar.gz.json
BOOST_VERSION='1.85.0'
BOOST_ARCHIVE='boost_1_85_0.tar.gz'
BOOST_SHA256='be0d91732d5b0cc6fbb275c7939974457e79b54d6f07ce2e3dfdd68bef883b0b'

def boost_headers(build):
    root=Path(build)/'dependencies';destination=root/'boost_1_85_0'
    if (destination/'boost/version.hpp').is_file() and (destination/'source.sha256').is_file():
        if (destination/'source.sha256').read_text()==BOOST_SHA256:return destination
    url=f'https://archives.boost.io/release/{BOOST_VERSION}/source/{BOOST_ARCHIVE}'
    archive=fetch_pinned(url,BOOST_SHA256,root/BOOST_ARCHIVE)
    # Dynarmic uses Boost::boost. Select headers and the license only.
    def skip(member):
        name=PurePosixPath(member.name)
        return not member.isfile() or (name.parts[:2]!=('boost_1_85_0','boost') and
                                       name.as_posix()!='boost_1_85_0/LICENSE_1_0.txt')
    with tempfile.TemporaryDirectory(dir=root) as folder:
        staged=extract_pinned(archive,BOOST_SHA256,Path(folder)/'headers',skip=skip,strip_components=1,
                              required=('boost/version.hpp','LICENSE_1_0.txt'))
        if destination.exists():
            shutil.copytree(staged,destination,dirs_exist_ok=True)
        else:
            staged.rename(destination)
    (destination/'source.sha256').write_text(BOOST_SHA256,encoding='ascii')
    return destination
