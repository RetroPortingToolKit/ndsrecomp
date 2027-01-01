# Linux builds and AppImage releases

`tools/nds.py` builds, stages and packages a title on Linux with the same
commands as on Windows. A release is one AppImage. It is built in a container,
because the oldest supported system, Ubuntu 22.04 (glibc 2.35), sets the
compiler and C library that a build may use.

## Release steps

Docker and Python are the only host requirements, on Windows or Linux. Use a
normal clone of the title with its submodules (not a git worktree) and a work
directory with room for about 15 GB.

```sh
C="python ndsrecomp/tools/linux_container.py --title . --work /big/linux --ccache /big/ccache --rom original.nds"
$C -- --profile release --jobs 8 --lto-jobs 4 build
$C --input route.txt -- --profile release --input-script /input/route.txt --frames 6600 shards
$C -- --profile release --archive /work/out/Title-linux-v0.8.5-x86_64.AppImage package
```

Everything after `--` goes to `tools/nds.py`; `--shell` runs another command
in the same environment. All output is under `--work`; the build tree is its
`build` directory. The compiler cache may be shared by titles and checkouts.

- `build` with `--profile release` runs the same steps as on Windows: an
  instrumented build, one finite Play session through the launcher, and the
  optimized build with link-time optimization.
- `shards` is needed for titles that declare `package.prebuilt_native_shards`.
  It plays an input script in the built game, records code that ran without a
  static bank, and compiles it with `tools/compile_live_shards.py` into
  `build/native-shards`. `--coverage-manifest FILE` (repeatable) takes the
  manifest of an earlier session instead of, or in addition to, that run. The
  command is the same on Windows.
- `package` builds, stages, checks and writes the AppImage.

Hidden runs use SDL's `offscreen` video and `dummy` audio drivers, with Mesa's
software renderer in the container. They need no display server and cannot
open a window.

## Without the container

A development build works on any x86-64 Linux with GCC, CMake, Ninja, SDL3
development files and `requirements-dev.txt`. `--toolchain-bin` defaults to
the directory of the `gcc` on PATH. `package` refuses programs that need
symbols newer than the supported floor, so releases come from the container.
TinyCC (`tcc`) is needed only for `shards --shard-backend tcc`.

## Contents of the AppImage

`usr/bin` is the player folder, the same one that a Windows package holds:
`nds-recomp`, `nds_runner`, `game.toml`, `assets`, `licenses`,
`live-shard-cache`, and `lib` with SDL3. There are no developer tools.

- Programs find `lib` through the relative run path `$ORIGIN/lib`, set at link
  time. `AppRun` never exports `LD_LIBRARY_PATH`: the packaged libraries
  must not reach the shell and helpers of the player's system (the SteamOS
  start failure, MetroidPrimeHuntersRecomp issue 43).
- `libstdc++` and `libgcc_s` come from the system. A graphics driver loaded
  into the game may need newer ones than the build container has.
- Without arguments the AppImage opens the launcher; with arguments it starts
  the runner with the packaged `game.toml`.
- Save states, console identity and logs go beside the AppImage, or to
  `$XDG_DATA_HOME/<profile>` when that directory is read-only.
  `NDS_DATA_DIR` overrides both.
- Play replaces the launcher process with the game. With
  `--appimage-extract-and-run` the runtime deletes the extracted files when
  its child exits, which is therefore after the game.

`package` checks every ELF file: needed libraries are staged or belong to a
short list of system libraries (`tools/nds_tools/elf.py`), run paths stay
inside the package, and symbol versions do not pass the floor. It then
extracts the finished file and compares every byte with the stage. The
AppImage runtime and appimagetool are fixed releases with known digests
in `tools/nds_tools/appimage/__init__.py` and the pinned platform core's
`linux/appimage.py` respectively.

Notices follow the actual owner of each file. Files installed by the
distribution are looked up with `dpkg`; SDL3, built from source, must have its
licence text in its installation prefix. `licenses/SOURCES.json` lists the
packages with their source package versions as `linux_packages`.

## Container images

| file in `packaging/linux` | role |
|---|---|
| `toolchain.Dockerfile` | Recipe of the toolchain image. Release builds do not run it. |
| `release.Dockerfile` | Build image: the finished toolchain image, pinned by digest, plus ccache and `requirements-dev.txt`. |
| `release-toolchain.sha256` | Pinned bytes of gcc, g++, cpp, cc1, cc1plus, collect2, lto1, as and ld. |
| `install-ccache.sh`, `ccache-run` | Verified ccache installation, and per-run statistics. |

The pinned toolchain image is `mph-linux-release14-builder:ubuntu22.04`
(`sha256:a1b72566cda16446328931505fcc596dcef6807837c95789c7fb8316ad0ccb1d`, gcc
11.4.0-1ubuntu1~22.04.3, binutils 2.38-4ubuntu2.12). `tools/linux_container.py`
builds the release image from it when it is missing. That fails if the base's
compiler bytes differ from `release-toolchain.sha256`, or if installing ccache
changes any installed package version or toolchain file.

Building `toolchain.Dockerfile` resolves `ubuntu:22.04` and its packages
afresh, so it yields a new compiler. Treat that as a deliberate toolchain
change: build and tag the new image, then update `BASE_IMAGE` in
`release.Dockerfile` and `release-toolchain.sha256` in the same change. On a
machine without the pinned image, `--base-image` selects another one; its
compiler must still match the pinned bytes.

`CCACHE_BASEDIR` is deliberately not set. Sources are always mounted at the
same `/work` paths, so cache entries do not depend on the checkout. A base
directory makes ccache pass relative paths to gcc, which changes `__FILE__`
strings and therefore the program's bytes compared with an uncached build.
