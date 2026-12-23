// ME3 (2026-12-23): the CPU time of the game's two busiest threads, for the A/B sweep 254 (banjo_renut_tuning.cpp).
#pragma once
enum class Me3AbThread { kRender, kGame };
void Me3AbNoteThread(Me3AbThread which);   // called on that thread, every frame
double Me3AbCpuMs(Me3AbThread which);      // CPU time so far, from any thread; negative: not known
