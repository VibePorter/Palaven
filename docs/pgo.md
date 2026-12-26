# 📈 Profile-guided builds (PGO)

The release NRO can be compiled with GCC's profile-guided optimisation: the compiler learns which translated game
functions and branches are hot from real play sessions. Three steps:

1. **Record.** `PGO=generate bash tools/nx/build_switch.sh sync build` makes an instrumented NRO (no LTO, slower).
   Play it on the console; each session writes `pgo/*.stream` next to the NRO. Cover different places: the prologue,
   the Normandy, the Citadel, combat.
2. **Merge.** Copy the `pgo` folder to the PC, then
   `PROFILE=~/me3-pgo/profile bash tools/nx/pgo_merge.sh <folder>`. Pass `PROFILE`: the script's own default is
   ME2's folder (`~/lazarus-pgo/profile`), while the ME3 build reads `~/me3-pgo/profile` (`PGO_DIR`).
3. **Build.** `PGO=use bash tools/nx/build_switch.sh build`.

To rebuild everything with a new profile, delete the `.obj` files under `~/me3-build/out/nx/CMakeFiles`. Do not use
`ninja clean`: it also deletes the generated `shader_cache_switch.cpp`, and the build then stops.

A profile fits only the code it was recorded with: after a codegen change record again. `tools/pgo_fit.py` and
`tools/pgo_summary.py` report how well a profile still matches.
