# Visual Remix

Visual Remix is an optional presentation adapter for
[recomp-remix-api](https://github.com/RetroPortingToolKit/recomp-remix-api).
A remix changes the finished picture only. It is off by default twice over: the
adapter is not compiled unless a build asks for it, and a build that has it does
nothing until a player enables a remix package on the Mods page.

## Building

```sh
cmake -S runner -B build/runner -DNDS_ENABLE_VISUAL_REMIX=ON ...
```

or, through the build entry, `tools/nds.py ... --visual-remix` (add
`--remix-core-dir <path>` to link a core). `nds.py` passes the option to the
runner and to the launcher. The launcher links no remix code; it only learns
the plugin name so its Mods page accepts a remix package.

The option needs the `external/recomp-remix-api` submodule. It is not needed
for any other build. If it is missing, configuring stops with the command to
run:

```sh
git submodule update --init external/recomp-remix-api
```

A build without the option contains none of the adapter and needs no extra
checkout. With the option, one of three implementations is linked at build time:

| Setting | Linked | Effect |
| --- | --- | --- |
| (default) | `recomp-remix-api::stub` | No core. An enabled remix package prints one notice and the game runs normally. |
| `NDS_REMIX_USE_SAMPLE_CORE=ON` | `recomp-remix-api::sample_core` | Small public CPU sample, for tests. |
| `RECOMP_REMIX_CORE_DIR=<path>` | the core at that path | A core built from that source tree. A wrong path stops configuring. |

License note: `nds_runner` links the vendored melonDS code, so it is a combined
work that can be distributed only under GPL-3.0-or-later (see `LICENSE`). Any
core linked into a build you distribute must therefore be under a
GPL-compatible license. The public stub and the sample core are MIT, which is.
Configuring with `RECOMP_REMIX_CORE_DIR` prints a warning that says the same.
The adapter itself (`runner/src/nds_remix*`) and its tests are MIT like the
rest of `runner/src`; the present hook in `runner/src/frontend.cpp` is a small
call into it and falls under that file's GPL-3.0-or-later terms.

Configuring prints which one was chosen, for example
`ndsrecomp: Visual Remix linked: recomp-remix-api::stub`. There is no runtime
library loading, no search path, no environment variable, no settings key and
no command-line switch of the runner.

## Packages

A remix is a data-only mod package (`.rmod`): a normal `manifest.toml` plus a
`remix.json` (and its data files) at the package root, as described in
recomp-remix-api's `docs/REMIX_PACKAGE_FORMAT.md`. The manifest names the
trusted plugin `ndsrecomp.visual_remix`:

```toml
[[target]]
game_id = "ABCD"
rom_sha256 = "..."

[[feature]]
id = "visual-remix"
name = "Visual Remix"
group = "Display"
default_enabled = false

[[plugin]]
feature = "visual-remix"
id = "ndsrecomp.visual_remix"
```

The usual package rules apply unchanged: the target must match the game ID and
the SHA-256 of the original image, the archive carries no code, and an
executable built without the adapter refuses the enabled package before boot
("The executable does not provide this trusted plugin") instead of ignoring it.
The same holds for a launcher built without the option. The mod runtime here
rejects manifest keys it does not know, so leave out the
`presentation_only` key that the recomp-remix-api sample manifest carries.

The `game_id` in `remix.json` is the one the mod catalog is bound to: the
four-character game code from the cartridge header, or the title id for a
firmware title. The remix core checks it again and fails closed on a malformed
file, an unsupported version or a path that leaves the package.

## What the adapter does

The DS shows two pictures. The presenter keeps them apart until the last step:
each LCD is one ARGB picture (256x192, or wider when that screen is widened),
and SDL places the two on the window. There is no composed picture in memory,
so the adapter remixes each LCD on its own:

- One remix context per screen, top and bottom. Both are created from the same
  package and the same `remix.json`. If either cannot be created, neither is.
- Mode `RECOMP_REMIX_MODE_2D` for both. Each LCD shows the output of one DS 2D
  engine; the 3D engine reaches a screen only as that engine's BG0.
- **Frame only.** Each context gets the finished picture of its screen and an
  empty sprite list and layer list every frame. No sprite, layer or 3D draw
  data is submitted. The renderers have no read-only seam that lists sprites or
  layers for a finished frame, and this adapter does not add one.
- With no remix package enabled: nothing is created, logged or observed. The
  present-time hook is one null check.
- With a package enabled: at present time, on the software presentation path,
  each LCD's picture is handed to its context and the core's picture is shown
  in its place, at whatever size the core returns. The runtime menu is drawn
  over the remixed picture. Screen layout, supersampling and the touch mapping
  are unchanged. With frame interpolation on, the blended in-between pictures
  pass through the remix too.

`gpu2d.cpp`, `gpu3d.cpp` and the vendored renderers are not changed, and the
adapter does not read them: it sees only the pixels the presenter was about to
upload.

## Limits and safety

- Presentation only. Nothing here reads or writes guest memory, advances a
  device, or is saved in a state. Game logic, battery saves, display capture
  and frame digests see the unmodified picture.
- **Software presentation only.** The OpenGL presenter (the direct top window,
  the GPU picture-in-picture view and the single-view presenter) draws a screen
  itself, so there is no finished CPU picture to remix. A session that starts
  with a remix package enabled therefore uses the SDL presenter, and one line
  says so. The renderer still draws at its internal resolution, but the picture
  the presenter gets and shows is the native 256x192 one. Turning the package
  off brings the chosen presenter back at the next start.
- A pack cannot tell the two screens apart. The interface has no screen field,
  so the same `remix.json` drives both contexts.
- Network sessions: the engine keeps mods on in network play and puts the mod
  identity into the build identity. A remix is different, so the adapter never
  activates when the session is started with networking, Wi-Fi Connection,
  local wireless or network replay. The enabled package is still accepted; one
  line says the remix is off.
- Like every package, an enabled remix package is part of the mod identity,
  which is part of the save-state build identity. Save states made with a
  different package selection are refused by that existing rule. Battery saves
  are not affected.
- If the core loses its GPU device, the adapter logs
  `[nds_remix] Visual Remix disabled after GPU device loss. Running normally.`
  once, drops the remix on both screens and keeps presenting the normal
  picture.
- If a build has a core linked, the game version reported to diagnostics gains
  the core's tag (`1.2.3+remix-core-1.0.2`). With no core the version text is
  unchanged.
- The remix contexts are destroyed before the window and its renderer.

## Tests

`runner/tests/visual_remix` builds with the option and runs under `ctest`:

- `visual_remix_capture_test`: a recording core. One context per screen, what
  each receives, empty lists every frame, other picture sizes, a core that
  returns a larger or translucent picture, device loss, a half-failed
  activation, and shutdown. It links the adapter with no renderer at all.
- `visual_remix_stub_test`: the default link. Notice path and untouched version
  text.
- `visual_remix_sample_test`: the public sample core, malformed and mismatched
  packages, and the whole route through the real mod runtime, including the
  network rule.
- `visual_remix_core_test`: the same adapter test against
  `RECOMP_REMIX_CORE_DIR` when one is given.
