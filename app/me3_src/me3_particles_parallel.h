// ME3 (2026-12-23): particle work shared between the game thread and one helper (me3_particles_parallel.cpp).
#pragma once

#include <rex/ppc.h>

#include <cstddef>
#include <cstdint>

namespace me3 {

using ParticleJob = void (*)(PPCContext& ctx, uint8_t* base, uint32_t a, uint32_t b, double step);
struct ParallelJob {
  ParticleJob run;
  uint32_t a, b, cost;
};
struct ParallelTimes {
  uint64_t runs, jobs, helper_jobs, game_ns, wait_ns, helper_ns;
  uint64_t woken, second, small;  // batches a helper was woken for; the second one; too small to wake anyone
};

// Runs every job once on the game thread and the helper; returns when all are done. Game thread only.
void RunParticleJobs(PPCContext& ctx, uint8_t* base, const ParallelJob* jobs, size_t count, ParallelTimes& times);

// sub_82A6E980, an effect's update.
void ParticleTick(PPCContext& ctx, uint8_t* base);

}  // namespace me3
