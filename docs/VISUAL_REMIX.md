# Visual Remix (optional)

Visual Remix is an optional presentation adapter. It hands the finished
picture, and a read-only description of what the picture is made of, to a
remix core through the shared `recomp-remix-api` interface
(`external/recomp-remix-api`, pinned at `api-v1.0.1`). The core returns the
picture to show.

It is off twice over:

1. The build option `SMSGG_ENABLE_VISUAL_REMIX` is `OFF` by default. A build
   without it contains none of the adapter and does not need the
   `recomp-remix-api` submodule.
2. A build that has it does nothing until a player installs and enables a
   data-only `.smsmod` package that names the trusted callback
   `smsggrecomp.visual_remix`.

There is no runtime library loading, no search path, no environment variable,
no settings key and no command-line switch.

## Building

```
git submodule update --init external/recomp-remix-api
cmake -S <game> -B build -DSMSGG_ENABLE_VISUAL_REMIX=ON
```

Configure prints which implementation was linked:

| Option | Linked | Use |
| --- | --- | --- |
| (none) | `recomp-remix-api::stub` | Default. No core: an enabled package gets one notice and the game runs normally. |
| `-DSMSGG_REMIX_USE_SAMPLE_CORE=ON` | `recomp-remix-api::sample_core` | The small public sample core, for tests. |
| `-DRECOMP_REMIX_CORE_DIR=<path>` | `recomp-remix-core::core` | A separately distributed core. A path without `CMakeLists.txt` stops configure. |

If the option is on and the submodule is missing, configure stops and names
the `git submodule update --init external/recomp-remix-api` command.

The present-time hook lives in the SDL host (`runner/host_sdl.c`). A build
without SDL accepts the option and stays inert.

## Packages

A remix travels in the engine's existing `.smsmod` package (see
[SHARED_CORE_ADAPTERS.md](SHARED_CORE_ADAPTERS.md)). Its `overlay.toml` names
the callback in a `[[hook]]` entry; the remix data follows the shared
`REMIX_PACKAGE_FORMAT.md` of `recomp-remix-api`:

```text
overlay.toml       # the engine's descriptor
remix.json         # remix configuration (schema_version = 1)
assets/example.vox # optional data files
```

```toml
format_version = 1
id = "example.visual-remix"
name = "Example Visual Remix"
description = "Data-only presentation package."
game_id = "the_generated_output_prefix"
target_sha256 = "<sha256 of the supported original target image>"

[[hook]]
id = "smsggrecomp.visual_remix"
```

`game_id` in `remix.json` must equal the same `game_id`.

Rules the content-mod runtime applies:

- Packages start disabled. The player enables one in the launcher's Mods tab.
- Only a package that names the callback may carry files beside
  `overlay.toml`, and only `.json`, `.vox` and `.rmdn` files with plain
  relative names. No native code, no scripts, no cartridge images.
- `smsggrecomp.visual_remix` is a presentation callback, not a simulation
  hook. It runs after the mod transaction and is left out of the content-plan
  identity, so enabling or disabling a remix package does not change which
  save states load or which players can meet in netplay. A package that also
  has an `[overlay]` or a simulation hook keeps its identity as before.
- Two enabled packages may not both name the callback.
- An executable built without the adapter does not know the callback. It
  refuses to install a package with data files, and it refuses to launch with
  an enabled package that names the callback (the ordinary unknown-hook
  rule). It is never silently ignored.
- A package the remix core refuses (bad JSON, unknown `schema_version`, a path
  that leaves the package, another game's `game_id`, missing `remix.json`)
  logs one `[smsgg_remix] package disabled: ...` line and the game runs
  normally.

## What the adapter does

`runner/sms_remix.c`, called from `host_present` for each finished picture:

- Copies the shown window of the native framebuffer (256x192 on Master
  System, the 160x144 window on Game Gear) and gives the copy to the core.
  The engine's own picture is never modified. If the core returns a picture,
  that one is shown, at whatever size the core produced.
- For the native picture it also describes the scene, in
  `RECOMP_REMIX_MODE_2D`:
  - Three planes, decoded from the VDP's own immutable frame jobs
    (`vdp_frame_jobs`), the same data the picture was drawn from, so raster
    effects are included. Layer 0 is the background plane behind sprites
    (`z_plane` 0). Layer 1 is the non-zero pixels of priority tiles, which the
    VDP draws in front of sprites (`z_plane` 2). Layer 4 is the sprite plane
    alone (`z_plane` 3). Layers 0 and 1 never overlap, and the three together
    rebuild the picture exactly. Depth comes from hardware priority only.
  - The sprite list, read from the sprite table with the renderer's own rules
    (8x8 or 8x16, early clock, pattern bank, `$D0` terminator), with the
    pixel-only `hash64` from the package format. Games write the next
    picture's table before this one is presented, so while a remix is active
    `runner/glue.c` has the adapter copy video RAM and registers after the last
    visible line. The copy is checked line by line against the frame jobs. If a
    game changed its sprites while the picture was drawn, no sprite list is
    sent for that picture.
  - `is_hud` is always false. HUD rules belong in the package data.
- Any other picture (another size or window) is a plain frame, and empty lists
  are sent so nothing stale remains.
- With no package enabled: no log line, no allocation, no VDP observer, one
  null check per present.

`runner/video/sms_vdp.c` is not changed.

## Limits and safety

- Presentation only. Nothing writes guest memory, advances a device or enters
  a save state.
- Netplay: a remix is never active in a network match. `main.c` ends any
  active remix before the match starts and logs one line.
- GPU internal resolution (`--internal-scale`) draws the picture on the GPU
  and has no finished CPU picture. A remix is ended with one log line and the
  game is shown unremixed.
- GPU device loss in the core: one line,
  `[smsgg_remix] Visual Remix disabled after GPU device loss. Running normally.`,
  the remix is dropped and play continues.
- `z_plane` cannot say that layer 1 covers sprites. The base frame always
  carries the correct picture.
- Layer scroll values are the scroll registers after the last visible line.
- The renderer does not draw zoomed sprites, so none are listed as zoomed.
- `--capture-out` frames and the developer review capture show the picture
  without the remix.
- The launcher shows no build version, so the core's version tag is not shown
  anywhere. `sms_remix_version_text` exists for a host that wants it; with no
  core it returns the caller's own pointer.
- Notices go to stderr only. There is no Mods tab notice yet.
- Licensing: the engine is PolyForm Noncommercial. The stub and the sample
  core are MIT. A core linked through `RECOMP_REMIX_CORE_DIR` comes with its
  own terms, which then also apply to that build.

## Tests

`tests/visual_remix` is a standalone CMake project. It needs no ROM, no
generated code, no SDL and no window.

```
cmake -S tests/visual_remix -B <build dir>
cmake --build <build dir>
ctest --test-dir <build dir>
```

- `visual_remix_capture`: a recording core defined in the test, with the real
  VDP renderer. Inactive does nothing; planes rebuild the real picture; sprite
  list, hash and positions on Master System and Game Gear; stale sprite table;
  other picture sizes; read-only input; device loss; netplay and GPU notices.
- `visual_remix_stub`: the public stub. Notice path, version pointer identity.
- `visual_remix_sample`: the public sample core. Sample pack, three malformed
  packs, missing pack and game mismatch.
- `visual_remix_runtime`: the real content-mod runtime end to end. Package on
  disk, install, disabled, enabled, disabled again, plan identity unchanged,
  and the refusal by an executable without the adapter.
- `visual_remix_core`: the adapter test against `RECOMP_REMIX_CORE_DIR`, when
  given.
