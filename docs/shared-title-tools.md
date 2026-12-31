# Shared title tools

`tools/nds_tools` owns the common cartridge preparation, TCP transport and
release-archive contracts. Titles retain original-image identity, coverage,
CPU/bank names, executable-address policy, payload and license requirements.
Set `NDSRECOMP_ROOT` for an explicit framework checkout; otherwise title tools
use their pinned `ndsrecomp` submodule.

Firmware-menu titles declare `game.kind = "firmware"` and `build.banks = []`.
The same `tools/nds.py` build, launcher and package commands consume their
manifest; `--rom` names the original firmware image. Optimized compiler
training also takes `--bios-dir` for the supported original BIOS pair. Those
files are copied into the isolated training input directory and used only at
runtime, never generated into retail BIOS banks or staged in the package.
The player selects a 128 or 256 KiB firmware dump; missing BIOS files get their
own remembered pickers. The host firmware bootstrap loads the original menu
programs; the normal native CPU providers and counted fallback execute them.
This is distinct from cartridge direct boot with built-in FreeBIOS/generated
firmware, which remains unchanged. Firmware input paths and an existing
mutable firmware settings file may be declared as legacy data in the title.
Firmware settings vary between consoles: the manifest's image hashes identify
the reference input, not a player allowlist. Preparation and isolated training
accept original supported-size firmware, bind caches to its actual hash, and
the launcher/runtime bind mod plans to the selected original before loading a
mutable console profile. Cartridge edition checks remain exact.

Firmware mods change the live flash view only. Guest SPI writes and explicit
flash replacement own the persistent console copy; a guest writing back a
mod's own byte keeps the previous persistent byte. Reset restores that copy
before guarded mods activate again. This also applies to cartridge firmware
mods. Build identity uses the title's reference image identity; the actual
console input hash stays in the private compiler-training receipt.

`NDS_ENABLE_VISUAL_REMIX` (default off) builds an adapter for data-only remix
packages that name the trusted plugin `ndsrecomp.visual_remix`. See
[VISUAL_REMIX.md](VISUAL_REMIX.md).

The pinned recomp-ui queries features/options into owned fixed-size value
structures (RecompLauncherCModFeature/Option/Choice); the launcher copies all
catalog strings into those arrays. Its single UI thread does not retain
rmod-owned pointers across a firmware catalog swap. Wrong-size or unreadable
firmware selections are rejected before the remembered path is assigned.

`cartridge.arm_images` decompresses ARM9 without shortening raw input.
`extract_overlay` validates size and address overflow before writing its image
and returns the common manifest row. Config writers accept title coverage and
provenance. Exact functions and TWL policies remain in each title.

`debug.DebugClient` retains the oracle host-first API; `CaptureClient` provides
the title port-first API. Both support `cmd`, `command`, fragmented responses
and buffered newline framing. Readiness waits for a listening owned process
or an observed exit. `finish_owned` closes completed owned sessions; transport
timeouts retain running work for inspection.

`cmake/NdsGeneratedBanks.cmake` provides `ndsrecomp_generate_bank` for an output
stamp, directory, byproducts, compiler arguments and dependencies. The companion
`ndsrecomp_target_generated_banks` attaches the pinned ARM C ABI include
contract, C language standard and generated-compile job limits to a library.
Titles retain source CPU definitions, registration order and copied-code
assertions. The standalone fixture in `cmake/tests/generated-bank-consumer`
compiles this facade without a retail image.

`tools/package_release.py stage-runtime` stages the selected SDL/MinGW DLL
closure before title inventories are produced. Missing input DLLs reject the
operation before any copy.

`tools/package_release.py archive --stage <directory> --out <archive.zip>` validates
relative payload names, excludes private images/saves/generated material, and
checks archived content hashes. Supply `--objdump <path>` to check Windows
DLL dependency closure. Title-specific bank, license, dependency and overlay
cache checks run before it. On Linux `tools/nds.py package` writes an AppImage
instead: `nds_tools/appimage` checks and lays out the stage, and
`tools/package_appimage.sh` is its final write primitive. See
[linux-release-build.md](linux-release-build.md).

Run `python tools/test_shared_title_tools.py` and
`python tools/test_linux_packaging.py` for the image-free contract tests.
