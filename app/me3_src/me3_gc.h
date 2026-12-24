// Between me3_gc_mark.cpp and me3_gc_delete.cpp. Included after sa2_pch.h.
#pragma once
#include <cstdint>

void Me3GcMarkBegins();                                            // what Me3GcScan found is old
void Me3GcScan(uint8_t* base, uint32_t part);                      // a marking task out of work: list the unreached of its quarter (0-3)
void Me3GcCollect(PPCContext& __restrict ctx, uint8_t* base);      // sub_824CFE88, ours or the game's
void Me3GcCollected();                                             // me3_gc_delay.cpp: a collection is over
bool Me3GcPutOff(uint8_t* base, bool full);                       // me3_gc_delay.cpp: before one; true = not now
