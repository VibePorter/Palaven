// Between me3_gc_mark.cpp and me3_gc_delete.cpp. Included after sa2_pch.h.
#pragma once
#include <cstdint>
#include <vector>

void Me3GcMarkBegins();                                            // what Me3GcScan found is old
void Me3GcScan(uint8_t* base, uint32_t part);                      // a marking task out of work: list the unreached of its quarter (0-3)
void Me3GcCollect(PPCContext& __restrict ctx, uint8_t* base);      // sub_824CFE88, ours or the game's
void Me3GcCollected();                                             // me3_gc_delay.cpp: a collection is over
bool Me3GcPutOff(uint8_t* base, bool full);                       // me3_gc_delay.cpp: before one; true = not now
void Me3GcUnhashBegin(uint8_t* base, const std::vector<uint32_t>& unreached);  // me3_gc_unhash.cpp: before the objects are told to go
void Me3GcUnhashEnd(uint8_t* base);
void Me3GcChill();                                                 // me3_gc_mark.cpp, diagnostic: empties the PC's cache
