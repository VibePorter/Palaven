/**
 * @file        audio/downmix.cpp
 * @brief       Output-stage mix parameters: 5.1 fold, 5.1 matrix and master gain
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <mutex>

#include <rex/audio/downmix.h>
#include <rex/audio/output_limit.h>
#include <rex/cvar.h>

// ME3 (2026-12-24, ultimate base port 933): "not loud enough" from the tester. ME3's fight is -27.4 LUFS after the
// stereo fold (its 0.586 alone is -4.6 dB) and its peaks are far from full scale (work/sound_1224).
REXCVAR_DEFINE_DOUBLE(audio_output_gain, 1.0, "Audio",
                      "Gain on the stereo output mix (1 = none; 2 = +6 dB; at most 8), soft-limited near full scale");
REXCVAR_DEFINE_DOUBLE(audio_output_knee, 0.75, "Audio",
                      "Where audio_output_gain's soft limit starts (0.5 to 1 of full scale)");

namespace rex::audio {
namespace {

// One output device exists, so the mix parameters are process state. The
// reader is the SDL device callback, which runs every 5.33 ms, so a plain
// mutex costs nothing and avoids a torn read across the four weights.
std::mutex g_mutex;
StereoFold g_fold = {};
SurroundMix g_mix = {};
float g_gain = 1.0f;

}  // namespace

void SetStereoFold(const StereoFold& fold) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_fold = fold;
}

StereoFold GetStereoFold() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_fold;
}

void SetSurroundMix(const SurroundMix& mix) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_mix = mix;
}

SurroundMix GetSurroundMix() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_mix;
}

void SetOutputGain(float linear) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_gain = linear;
}

float GetOutputGain() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_gain;
}

StereoGain GetStereoGain() {
  return {OutputGain(REXCVAR_GET(audio_output_gain)), OutputKnee(REXCVAR_GET(audio_output_knee))};
}

void ApplyStereoGain(float* samples, size_t count, const StereoGain& g) {
  if (g.gain == 1.0f) return;
  for (size_t i = 0; i < count; ++i) samples[i] = SoftLimit(samples[i] * g.gain, g.gain, g.knee);
}

}  // namespace rex::audio
