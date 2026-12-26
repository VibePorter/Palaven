# 🚧 Known issues

Palaven is a work in progress. What is known not to work, or not yet verified (as of 2026-12-26):

## Performance

- Without the [experimental performance settings](configuration.md#experimental-performance), busy places stay well below
  30 fps however far the console is overclocked: the game's own render thread fills one core there.
- With them, the Earth prologue, a big fight there and the Menae mission stay above 30 fps in every measured ten seconds at
  360p. At 480p Menae falls to 26 in its slowest. The first
  Mars mission, the Citadel, the hospital and London have not been measured with the newest builds.
- Single long frames: about ten of 80-200 ms in eight minutes on Menae. Interface screens being built for the first time caused
  four of them. Garbage collections take 30-35 ms each, more when an area changes.
- After a fast turn or a camera cut, Umbra shows hidden rooms for some seconds and the frame rate falls.
  `me3_own_visibility` fixes this on the PC; not confirmed on the console yet.
- On older builds, freezes of several seconds (0 fps) have been reported in interactive cutscenes, on the Normandy's elevator to
  Engineering and in Menae's landing zone. The cause is not known yet; `switch_profile_freeze_ms` records what every
  thread was doing ([measuring.md](measuring.md)).

## Rendering

- Black squares on the bushes in Shepard's dream sequence: fixed in the shader translator and seen fixed on the PC. An older
  Switch build needs its shaders converted again and a new pipeline cache ([building.md](building.md#5-switch-shaders-windows)).
  580 pixel shaders changed with it (stored gradients, `setGradients`, too), so other surfaces may look different.
- Black planets on the galaxy map: fixed and seen fixed on the PC, not confirmed on the console yet.
- Objects vanishing on slow turns in Shepard's cabin, and a hang while the cabin loads: a reflection was taken for the
  player's camera. Fixed (`me3_main_view_only`, on by default) and seen fixed on the PC, not confirmed on the console yet.
- Objects flickering when aim is pressed or released, with `me3_own_visibility` on: fixed on the PC
  (`me3_own_visibility_zoom`, on by default), not confirmed on the console yet.
- `me3_occlusion_cpu = 2` (live CPU occlusion) is guarded and still being validated; the default is `0`.

- With `me3_umbra_latent`, `me3_umbra_shapes`, `me3_own_visibility` or `me3_occlusion_no_wait` on, an object can be
  missing for a moment when it comes into view. All are off by default. `me3_own_visibility_doors`, `_quick`, `_lead` and
  `_retest_moving` make that much rarer on the PC, for more draws on fast turns; not measured on the console yet.
- Builds made before 2026-12-24 lack 630 shaders of eleven base packages: collect and convert the shaders again
  ([building.md](building.md#5-switch-shaders-windows)). No recorded console run has met a missing shader.

## Audio

- Crackling and short dropouts in big firefights (a tester: Mars, Sur'Kesh, Rannoch).
- The overall volume was too low; it is 6 dB louder now (`audio_output_gain = 2.0`).

## Game

- A rare crash in play with `me3_script_native` on: the native script interpreter left out arguments of one call. Fixed
  (`me3_script_function_arg`, on by default); the crash itself could not be reproduced, so please report it if it comes back.
- Saves converted from the PC version can carry door and story flag ids in the wrong byte order: doors open too early and
  triggers fire twice (seen on Eden Prime, as a black sky). The fault is in the save, not in the port.

Reported by a tester from saves across the campaign (build not stated), not reproduced yet:

- **London, the run to the beam:** the beam is invisible and cannot be reached, and Harbinger does not move. This may
  block the ending.
- **Tuchanka:** the Reaper stands still but keeps firing.

Also:

- Online (multiplayer, Galaxy at War readiness from multiplayer, EA services) does not exist; the online menu entries
  are hidden.
- The ME2 import is confirmed on the PC build; console testing is ongoing ([me2-import.md](me2-import.md)).

## Build

- The build chain is documented from the maintainer's runs; a full run from a fresh clone has not been repeated yet
  ([building.md](building.md)).
- Much of `tools/` and `app/me2_src/` comes from the projects this port grew from (SA2, MGR, ME2). Some of it does not
  apply to Mass Effect 3; `config/profiles/` still holds ME2's profiles.
