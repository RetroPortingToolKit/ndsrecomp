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

The DS shows two pictures. The presenter keeps them apart until the last step,
so the adapter remixes each LCD on its own:

- One remix context per screen, top and bottom. Both are created from the same
  package and the same `remix.json`. If either cannot be created, neither is.
- With no remix package enabled: nothing is created, logged or observed, and
  the renderers record nothing. The present-time hook is one null check.
- With a package enabled: at present time each LCD's finished picture is handed
  to its context and the core's picture is shown in its place, at whatever size
  the core returns. The runtime menu, the stylus and notices are drawn over the
  remixed picture at their usual size. Screen layout, supersampling and the touch mapping are
  unchanged. With frame interpolation on, the blended in-between pictures pass
  through the remix too.

### The picture keeps its resolution

A remix does not change the renderer or the presenter. A session that draws in
high definition with OpenGL keeps doing so:

- On the OpenGL paths each screen is first drawn into an offscreen target at
  the internal resolution (256 x scale by 192 x scale, or the wide width),
  without the menu, stylus and notices. That picture is read back, remixed, and
  drawn into the same place on the window. This covers separate windows, the
  picture-in-picture view and the single-view presenter.
- On the SDL path the picture is the one SDL would have uploaded.
- The picture shown is always the current one, never the previous frame, and
  both screens belong to the same frame. The game therefore waits for the GPU
  and the core before it presents. That is the price of a remix. It grows with
  the internal resolution, the wide width and the size the package asks for; a
  lower internal resolution or a package with a smaller `hd_scale` helps when
  the machine is not fast enough.

### Speed

- When only one screen needs the GPU readback, the other one is remixed while
  the GPU finishes. The two contexts are never used at the same time: the
  interface does not say that this is allowed.
- The copy, depth and mask of a picture are made in one pass, in small blocks
  shared with a few helper threads (`runner/src/remix_workers.h`). They exist
  only while a remix is active.
- A result is shown again without asking the core when the picture, its layers
  and its distance scale are all identical to the last ones **and** the package
  only has settings that draw still. A map or menu on one screen then costs a
  comparison. The adapter reads the setting names in `remix.json` for this
  (`draws_still()` in `runner/src/nds_remix.cpp`). Only names that the package
  format documents without motion count. Mist, haze, weather, particles, moving
  clouds, and any name the list does not know keep the core running on every
  frame, whatever their value is. The test runs the linked core on such a
  package and requires the same picture each time.

### Depth and HUD mask

Mode `RECOMP_REMIX_MODE_3D` for both contexts, because the 3D engine can feed
either screen and a game may switch it at any time. Every picture comes with
its own depth, and a mask when it has a 3D scene. Both are facts from the
renderers, never guessed from colors:

- The 2D compositor (CPU or shader) knows for each pixel whether the 3D layer,
  a background or a sprite won. While a remix is active it records that next to
  the picture (`runner/src/remix_layers.h`).
- **3D layer shown:** the depth the 3D renderer stored for that pixel (software,
  NativeGL or compute renderer), turned into distance. The projection is
  recovered from the polygons the game submitted, for both ways the DS can
  store depth.
- **2D in front of the 3D layer:** depth 0, and marked in `hud_mask_argb`.
  This is the HUD, text and menus.
- **A box darkened behind text:** also depth 0 and marked, as far as the window
  reaches. The registers have to say so without doubt: see the limits below.
- **2D seen through an empty 3D layer:** depth 1, not marked. This is a
  background image behind the scene.
- **A captured 3D picture:** games that show 3D on both screens draw one screen
  per frame and show a capture of the previous one on the other. The depth and
  mask are kept beside the captured pixels in VRAM banks A to D and used where
  the capture is shown again, as a bitmap background, as bitmap sprites or
  directly. They count only while VRAM still holds the captured color, so a
  pixel the game has written over since is never given old depth.
- **No 3D in the picture:** depth 0 everywhere and no mask, so a flat screen is
  never treated as something far away.

Depth 1 is the far plane, or twice the distance of the farthest scenery when
that is nearer. Many games place the far plane far behind everything they draw
or have none, which would leave the whole scene at almost 0. A sky dome that
stands several times farther away than the rest is left out of that distance
and lands at 1. The distance follows the scene in small steps, so the depth
does not pump when the camera turns. Each screen has its own scale, so two
different scenes on the two screens do not disturb each other.

No sprite, layer or 3D draw list is submitted, and no camera matrices.

## Limits and safety

- Presentation only. Nothing here writes guest memory, advances a device, or is
  saved in a state. Game logic, battery saves, display capture and frame
  digests see the unmodified picture.
- A HUD that a game draws with 3D polygons is part of the 3D layer. It gets the
  depth of those polygons and is not in the mask.
- The depth of a captured picture is kept at the DS resolution, like the
  captured picture itself. It is not part of a save state: after loading one, a
  captured picture is flat until the game captures again. A capture that the
  game copies to another place in VRAM is flat too.
- Darkening or brightening the 3D layer inside a window is an effect on the 3D pixel and not a
  layer. It is taken as a text box only when a rectangular window switches the effect on
  and the area outside all windows has it off. A game that darkens or fades the
  whole 3D picture is not affected, and that picture stays part of the scene.
- Where a translucent 2D layer is blended with the 3D layer, the pixel belongs
  to the layer in front.
- The world view of the single-screen layout is one picture made of both
  screens and is submitted flat.
- The in-between pictures of frame interpolation use the depth of the current
  frame.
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
  each receives, depth and mask from the layer words, depth that belongs to the
  picture it came with, flat pictures, the distance scale for both depth
  formats, other picture sizes, a core that returns a larger or translucent
  picture, device loss, a half-failed activation, and shutdown. Also when a
  result may be reused and when not, the order of the two screens, and the
  helper threads. It links the adapter with no renderer at all.
- `visual_remix_layers_test`: the real 2D engines, VRAM and software 3D
  renderer. 3D on both screens through display capture, overwritten captures,
  the text box rule, and an unchanged picture and VRAM with recording on.
- `visual_remix_stub_test`: the default link. Notice path and untouched version
  text.
- `visual_remix_sample_test`: the public sample core, malformed and mismatched
  packages, and the whole route through the real mod runtime, including the
  network rule.
- `visual_remix_core_test`: the same adapter test against
  `RECOMP_REMIX_CORE_DIR` when one is given.
