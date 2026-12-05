"""Pinned build-only prerequisites; no installation or machine-wide changes."""
from pathlib import Path, PurePosixPath
import tarfile
import urllib.request
from .release import sha256

# Official release metadata:
# https://archives.boost.io/release/1.85.0/source/boost_1_85_0.tar.gz.json
BOOST_VERSION='1.85.0'
BOOST_ARCHIVE='boost_1_85_0.tar.gz'
BOOST_SHA256='be0d91732d5b0cc6fbb275c7939974457e79b54d6f07ce2e3dfdd68bef883b0b'

def boost_headers(build):
    root=Path(build)/'dependencies';destination=root/'boost_1_85_0'
    if (destination/'boost/version.hpp').is_file() and (destination/'source.sha256').is_file():
        if (destination/'source.sha256').read_text()==BOOST_SHA256:return destination
    root.mkdir(parents=True,exist_ok=True)
    archive=root/BOOST_ARCHIVE
    if not archive.is_file():
        print('[build] fetching pinned Boost headers',flush=True)
        urllib.request.urlretrieve(f'https://archives.boost.io/release/{BOOST_VERSION}/source/{BOOST_ARCHIVE}',archive)
    if sha256(archive)!=BOOST_SHA256:raise ValueError('Boost source checksum mismatch')
    # Dynarmic uses Boost::boost, so no Boost libraries, tools or tests are built.
    # Extract headers and their notice only, with normal files and containment.
    with tarfile.open(archive,'r:gz') as package:
        for member in package:
            name=PurePosixPath(member.name)
            if name.parts[:2]!=('boost_1_85_0','boost') and name.as_posix()!='boost_1_85_0/LICENSE_1_0.txt':continue
            if '..' in name.parts or name.is_absolute() or not member.isfile():continue
            target=root/Path(*name.parts);target.resolve().relative_to(root.resolve())
            target.parent.mkdir(parents=True,exist_ok=True)
            with package.extractfile(member) as source,target.open('wb') as output:
                import shutil
                shutil.copyfileobj(source,output)
    (destination/'source.sha256').write_text(BOOST_SHA256,encoding='ascii')
    return destination
