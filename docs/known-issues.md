# 🚧 Known issues

Palaven is a work in progress. What is known not to work, or not yet verified (as of 2026-12-20):

## Performance

- Some places stay well below 30 fps however far the console is overclocked (parts of the first Mars mission, the
  Citadel, the hospital): the game's own render thread runs ~97 % of one core there, so GPU and memory clocks do not
  help and the CPU clock only partly. Fast turns and vaults can drop to the high teens.
- Freezes of several seconds (0 fps) have been reported in interactive cutscenes, on the Normandy's elevator to
  Engineering and in Menae's landing zone. The cause (blocking loads or work on the render thread) is being
  investigated.

## Rendering

- Bushes in Shepard's dream sequence can draw as squares.
- `me3_occlusion_cpu = 2` (live CPU occlusion) is guarded and still being validated; the default is `0`.

## Audio

- The overall volume is low even at the maximum console and game volume.

## Game

- Online (multiplayer, Galaxy at War readiness from multiplayer, EA services) does not exist; the online menu entries
  are hidden.
- The ME2 import is confirmed on the PC build; console testing is ongoing ([me2-import.md](me2-import.md)).

## Build

- The build chain is documented from the maintainer's runs; a full run from a fresh clone has not been repeated yet
  ([building.md](building.md)).
- Much of `tools/` and `app/me2_src/` comes from the projects this port grew from (SA2, MGR, ME2). Some of it does not
  apply to Mass Effect 3; `config/profiles/` still holds ME2's profiles.
