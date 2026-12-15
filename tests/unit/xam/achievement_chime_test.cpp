// SPDX-License-Identifier: 0BSD
// The synthesized achievement chime: audible, bounded, click free, and silent when muted.
#include "rex_test.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

#include <rex/xam/achievement_callback.h>
#include "xam/achievement_manager.h"

namespace {
struct MuteEnv {
  explicit MuteEnv(const char* value) {
    unsetenv("REX_APU_MUTE");
    if (value) {
      setenv("REX_AUDIO_MUTE", value, 1);
    } else {
      unsetenv("REX_AUDIO_MUTE");
    }
  }
  ~MuteEnv() { unsetenv("REX_AUDIO_MUTE"); }
};
}  // namespace

REX_TEST_CASE("The chime is about 0.45 seconds and audible", "[xam][achievement][chime]") {
  const auto chime = rex::xam::SynthesizeAchievementChime(48000);
  CHECK(chime.size() == 21600);
  const float peak = *std::max_element(chime.begin(), chime.end(), [](float a, float b) {
    return std::abs(a) < std::abs(b);
  });
  CHECK(std::abs(peak) > 0.3f);
  double energy = 0;
  for (float s : chime) energy += double(s) * s;
  CHECK(energy > 10.0);
}

REX_TEST_CASE("The chime stays within -1 to 1 with no NaN or Inf", "[xam][achievement][chime]") {
  for (rex::u32 rate : {8000u, 22050u, 44100u, 48000u, 192000u}) {
    const auto chime = rex::xam::SynthesizeAchievementChime(rate);
    REQUIRE(!chime.empty());
    for (float s : chime) {
      REQUIRE(std::isfinite(s));
      REQUIRE(std::abs(s) <= 1.0f);
    }
  }
}

REX_TEST_CASE("The chime starts and ends at silence without a click", "[xam][achievement][chime]") {
  const auto chime = rex::xam::SynthesizeAchievementChime(48000);
  CHECK(chime.front() == 0.0f);
  CHECK(chime.back() == 0.0f);
  // No step between neighbouring samples is larger than a 2 kHz-ish tone could make.
  float max_step = 0;
  for (size_t i = 1; i < chime.size(); ++i) {
    max_step = std::max(max_step, std::abs(chime[i] - chime[i - 1]));
  }
  CHECK(max_step < 0.3f);
  // The attack ramps up from 0 and the last 3 ms are already faded.
  for (size_t i = 0; i < 10; ++i) {
    CHECK(std::abs(chime[i]) < 0.05f);
  }
  for (size_t i = 0; i < 144; ++i) {
    CHECK(std::abs(chime[chime.size() - 1 - i]) < 0.05f);
  }
}

REX_TEST_CASE("A sample rate out of range gives no chime", "[xam][achievement][chime]") {
  CHECK(rex::xam::SynthesizeAchievementChime(100).empty());
  CHECK(rex::xam::SynthesizeAchievementChime(1000000).empty());
}

REX_TEST_CASE("The C export renders the chime and respects mute", "[xam][achievement][chime]") {
  std::vector<float> buffer(48000);
  {
    MuteEnv env(nullptr);
    CHECK(rex_achievement_chime_render(buffer.data(), 100, 48000) == 0);  // too small
    CHECK(rex_achievement_chime_render(nullptr, 48000, 48000) == 0);
    CHECK(rex_achievement_chime_render(buffer.data(), 48000, 48000) == 21600);
  }
  {
    MuteEnv env("1");
    CHECK(rex_achievement_chime_render(buffer.data(), 48000, 48000) == 0);
  }
}
