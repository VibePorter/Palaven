# 🚧 Known issues

Palaven is a work in progress. What is known not to work, or not yet verified (as of 2026-12-24):

## Performance

- Without the [experimental performance settings](configuration.md#experimental-performance), busy places stay well below
  30 fps however far the console is overclocked: the game's own render thread fills one core there.
- With them, big fights can still drop to about 25 fps: the game thread and the sound engine need more CPU than there is.
  The first Mars mission, the Citadel, the hospital and London have not been measured with the newest builds.
- After a fast turn or a camera cut, Umbra shows hidden rooms for some seconds and the frame rate falls.
  `me3_own_visibility` fixes this on the PC; not confirmed on the console yet.
- Freezes of several seconds (0 fps) have been reported in interactive cutscenes, on the Normandy's elevator to
  Engineering and in Menae's landing zone. The cause is not known yet; `switch_profile_freeze_ms` records what every
  thread was doing ([measuring.md](measuring.md)).
- The game writes its profile settings during play and waits for the console to commit them, on its own thread: a short hitch.

## Rendering

- Black squares on the bushes in Shepard's dream sequence: fixed in the shader translator and seen fixed on the PC. An older
  Switch build needs its shaders converted again and a new pipeline cache ([building.md](building.md#5-switch-shaders-windows)).
  577 pixel shaders changed with it, so other surfaces may look different too.
- Three shaders use explicit texture gradients (`setGradients`), which are not translated yet.
- `me3_occlusion_cpu = 2` (live CPU occlusion) is guarded and still being validated; the default is `0`.

- With `me3_umbra_latent`, `me3_umbra_shapes`, `me3_own_visibility` or `me3_occlusion_no_wait` on, an object can be
  missing for a moment when it comes into view. All are off by default. `me3_own_visibility_doors`, `_quick`, `_lead` and
  `_retest_moving` make that much rarer on the PC, for more draws on fast turns; not measured on the console yet.
- A few shaders are in no game file that the scanner reads, so a scene can still meet one that was not converted ahead
  of time. Where they come from is not known yet.

## Audio

- Crackling and short dropouts in big firefights (a tester: Mars, Sur'Kesh, Rannoch).
- The overall volume is low even at the maximum console and game volume.

## Game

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
