# Shared Nintendo DS application

A title supplies `game.toml`, original-image identity, artwork, coverage addresses,
and its own hook bodies. The engine owns generation, CPU coverage fallback,
startup, recomp-ui, settings, controls, Mods and packaging.

From a recursive source checkout with Python and the declared toolchain (MinGW
on Windows; on Linux GCC, where `--toolchain-bin` may be left out, see
[linux-release-build.md](linux-release-build.md)):

```sh
python -m pip install -r ndsrecomp/requirements-dev.txt
python ndsrecomp/tools/nds.py --title game.toml --rom original.nds --build-dir build --toolchain-bin /path/to/mingw/bin build
python ndsrecomp/tools/nds.py --title game.toml --build-dir build --toolchain-bin /path/to/mingw/bin stage
```

Build output includes the shared `nds-recomp` application and `nds_runner`.
Original images are opened for reading only. The player chooses the cartridge
once in the launcher; extraction and caches are automatic. Normal cartridge
startup uses the engine's FreeBIOS and generated console identity.

Accelerated ARM9/ARM7 execution, control and observation services are shared
defaults. The ARM9 runs on guest functions; `arm9 = "jit"` under `[execution]`
keeps a title on the JIT ([other ways and automatic fallbacks](function-native.md)).
A title declares the existing image-specific native services under
`[services]` (`offline_arm7` and `whole_assets`); unsupported services stay out
of that title's build. These declarations do not switch the CPU back to LLE.
The direct accelerated presenters do not offer frame interpolation.

Use `--cache-dir` or `NDS_CACHE_DIR` for one non-system engine cache across
titles. Explicit non-system `CCACHE_DIR` and `SCCACHE_DIR` settings are honored.
An optional launcher `legacy_settings` path imports old beside-application
preferences only when the shared settings file is absent; `save_path` retains
an existing title's battery-save destination. Both are repository-relative
data, and existing settings and save contents are never overwritten on import.

`launcher.settings_aliases` maps older saved keys to the shared names. A title
with an existing connectivity toggle declares `online_choice = true` and its
`online_default`; online selection never changes the CPU engine. Titles with
always-on connectivity retain that policy. The shared Controller page saves
and forwards the generic virtual-stylus enable choice and key/pad bindings.
HD defaults come from title data; explicit saved on/off and resolution choices
remain authoritative.

ROM-backed reconstruction recipes may declare `source_sha256` on a source
segment and `expected_sha256` on its output bank. These are build-input checks
against the original image; they do not restrict runtime mod writes.

`quick` is the default development profile. `release` selects optimization and
compiles diagnostic rings and the listener out. `lle` is a deliberate reference
build; `qa-stop-on-miss` is a development coverage stop. A player build always
links the counted ARM9/ARM7 interpreter floor. Uncovered mapped code continues
there without a player setting. Exit lines report native versus interpreted
guest instruction counts separately for each processor, across resets and
current-build state loads. Whole services that replace execution do not invent
guest instruction counts from host calls or approximate cycle charges.
The `review` profile uses optimized Release code with sampling and trace rings
off, retaining only a private development connection for prepared scenes and
pause/resume. The release profile compiles this review connection out too.
It cannot be packaged as a release. Presentation choices are limited by each
title's declared `display.adaptive_width` capability.
Set `launcher.frame_interpolation = "stacked"` to offer optional frame
blending on displays of at least 100 Hz. The stacked presenter blends the two
finished images between game frames when audio has enough buffered samples.
Separate windows and picture-in-picture retain the saved choice and launch
without blending. This setting does not change the simulation rate.
Release also disables host, emulation, dispatch and PC sampling, plus card,
DMA and network trace writes. Environment variables cannot re-enable them.
Development builds keep those diagnostic surfaces available. The existing
Prime native OpenGL renderer and immutable capture-view reuse are shared HLE
defaults; this does not introduce a new optimization.

Executable inputs come from cartridge headers, decompressed overlays and
autoload-table copies. Coverage supplies addresses and modes, never runtime
snapshot bytes. Missing capture recipes are reported and use the counted floor
in quick builds; a release refuses a declared capture without a recipe.
Native-code guards own immutable expected bytes derived from the original
executable input, independently of writable guest RAM and the loaded cartridge.

The shared Mods page combines built-in capabilities with the pinned mod core's
installed catalog. That core owns import containment, target identity, saved
selection, expected-byte checking, conflicts, plan identity and rollback.
Mods are committed for online launches too. Recording is a visible, saved mod
and defaults on. Unsupported presentation features are absent from title data.

An `.ndsmod` uses the shared format-version-1 manifest. Its enabled feature can
select the statically trusted `nds.memory-plan` plugin, with `patches.toml` as a
package asset. The NDS adapter understands:

```toml
[[write]]
space = "ram9"
address = 0x02000000
expected = "00000000"
value = "01000000"
```

`ram9` and `ram7` use guest virtual addresses; they normalize to physical
regions before conflict checking. Physical spaces include `mainram`, `wram7`,
`wramshared`, `itcm`, `dtcm` and the video regions. `cartridge` addresses offsets
in the loaded image. Both code and data are writable. Writes publish existing
code/texture invalidation; no mod operation writes the original file. Trusted
title hooks can also participate in the same transaction. Hook failure must
leave no private mutation, and rollback must restore hook-owned state.
Activation runs after boot preparation and before the first guest instruction.

The shared UI's existing `LNG_SCRIPT=wait-ready;play` and
`LNG_TEST_HIDDEN=1` use the normal Play handler without desktop automation.
Unattended game windows also use `NDS_FRONTEND_HIDDEN=1` and
`NDS_FRONTEND_AUDIO_MUTE=1`. Owner review uses normal windows and audio.
For an offline review through that same Play handler, combine
`NDS_OWNER_REVIEW=1` with `NDS_OWNER_REVIEW_OFFLINE=1`; the shared launcher then
disables network/WFC startup without changing its normal connected default.
`NDS_OWNER_REVIEW_PORT` forwards the existing runner port selection during
owner review, allowing isolated background checks beside a live playtest.

The engine's `package` command accepts only release-profile output and clean
source on default-branch history. It stages compiled player code, licenses
and source identities, and uses the shared archive/import-closure checks. A
quick application cannot be labelled as a release.
It refuses retail BIOS build inputs. Native shards are built by the existing
`tools/compile_live_shards.py` provider from execution of the player's original
image. `tools/nds.py shards` produces that cache from a hidden scripted run or
from coverage manifests of earlier sessions. Select it with `--shard-cache-dir`, or keep it under the build's
`native-shards` directory. The stager selects only matching provider identities
and emits compiled libraries and a relative index, excluding snapshots, logs
and intermediate source. Titles declaring `package.prebuilt_native_shards`
cannot package a release without those precompiled libraries.

Player packages contain no Python, TCC, recompiler, compiler scripts or SDK
headers. The normal launcher selects a validated packaged compiled-shard cache
independently of developer tools and never enables source compilation through
environment variables. Player runners reject external compilation requests;
explicit private review/source workflows retain their developer interfaces.
Tool archives needed to validate developer-produced cache identities live only
under the build's developer-toolchain directory. A stage left over from the
old toolchain layout is refused; choose a fresh --stage-dir rather than mixing
that developer payload into the player package.

Windows staging attributes each shipped binary to its build, installed MSYS2 package or pinned tool archive. Font and image identities require their full upstream notices; the static MinGW-w64 runtime and companion texts are mandatory. The package records exact file/notice hashes in `licenses/SOURCES.json` and refuses missing or unattributed files. A title with cover artwork declares `[package.asset_notices]` entries keyed by staged image path, with `source` and `notice` paths relative to its manifest. The source image hash must match the staged image; cover ownership notices are separate from the source-code licence.

Linux staging attributes each shipped ELF file to its build, its installed distribution package or its source-built installation prefix, under `linux_packages` in `licenses/SOURCES.json`; the same completeness rules apply.

Code statically inside the shipped PEs is attributed by its bytes (`tools/nds_tools/static_notices.py`). Every MinGW program carries the MinGW-w64 startup objects and libgcc/libgcc_eh; winpthreads, libstdc++, libgomp, libquadmath and libatomic are attributed to their MSYS2 package when a PE carries their marker bytes or defines their COFF symbols (import thunks do not count). Third-party code is matched against `tools/notices/static/SOURCES.json`: a known library family needs a reviewed component whose version evidence and source pins hold, and the release programs must still show the components listed there. Developer tool-archive notice catalogs remain pinned and available to source workflows; those archives, embedded Python modules and Unicode tables are not player payloads. Notice attribution and dependency closure still apply to every binary actually shipped. No Python import exemption is used for player archives.

Packaging tools may be newer than the engine that built the artifacts. `tools/nds.py package` always builds first, so its build identity names the checkout running it. `python -m tools.nds_tools.repackage` (from a separate engine checkout; the title's submodule stays at its pin) packages an existing release build tree instead. The checkout may differ from the build identity's engine only when that engine is an ancestor of the checkout and every changed path is under `tools/nds_tools/`, `tools/notices/`, `packaging/linux/` or `docs/`, or is `tools/package_release.py`, `tools/linux_container.py` or a `tools/test_*.py` file; anything else, including `tools/compile_live_shards.py`, `tools/title-build/` and the runtime headers used to compile the payload, refuses and lists the paths. The title must still pin the build identity's engine, and every other release check applies. The package then records the tools commit: `SOURCE.txt` gains a `Packaging engine commit:` line after `Engine commit:`, and `licenses/SOURCES.json` gains `engine` (the built engine) and `packaging_engine` (the tools commit that attributed the notices). When the checkout is the built engine, neither appears and the output is unchanged.
