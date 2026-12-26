# Linux release build image: the pinned toolchain, ccache and the builder's
# Python requirements. The build context is the engine root:
#
#   docker build -t nds-linux-release:ubuntu22.04 -f packaging/linux/release.Dockerfile .
#
# The base is an already-built image of toolchain.Dockerfile, pinned by digest,
# so building this layer never pulls a newer compiler. install-ccache.sh
# refuses a base whose compiler differs from release-toolchain.sha256 and
# fails if adding ccache changed any installed package or toolchain file.
ARG BASE_IMAGE=mph-linux-release14-builder:ubuntu22.04@sha256:a1b72566cda16446328931505fcc596dcef6807837c95789c7fb8316ad0ccb1d
FROM ${BASE_IMAGE}

ARG CCACHE_VERSION=4.5.1-1
COPY packaging/linux/release-toolchain.sha256 packaging/linux/install-ccache.sh /usr/local/share/ndsrecomp/
RUN CCACHE_VERSION="${CCACHE_VERSION}" sh /usr/local/share/ndsrecomp/install-ccache.sh
COPY --chmod=0755 packaging/linux/ccache-run /usr/local/bin/nds-ccache-run
COPY requirements-dev.txt /usr/local/share/ndsrecomp/
RUN python3 -m pip install --no-cache-dir -r /usr/local/share/ndsrecomp/requirements-dev.txt

# tools/linux_container.py mounts the persistent host cache at /ccache.
# base_dir is deliberately unset: it makes ccache hand gcc relative paths,
# which changes __FILE__ strings and so the program bytes versus an uncached
# build. Sources are always mounted at the same /work paths, so entries do not
# depend on where the host checkout is.
ENV CCACHE_DIR=/ccache \
    CCACHE_NOHASHDIR=1 \
    CCACHE_MAXSIZE=40G

WORKDIR /work
