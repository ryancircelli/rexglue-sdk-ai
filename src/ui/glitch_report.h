// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/glitch_report.h
 * @brief       "Report a Glitch" (fork b51a8008 + review fixes f525883b): one action writes a folder
 *              with the screenshot, the next GPU frame, the log tail, the settings and the last 60 s of
 *              pad input, so a bug can be reproduced.
 */

#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <rex/setting.h>
#include <rex/types.h>

namespace rex {
class ISettingsRegistry;
}

namespace rex::ui {

struct GlitchImage {
  u32 width = 0, height = 0, stride = 0;
  std::vector<u8> rgba;
};

/** Writes an RGB PNG of an RGBA image (stored deflate blocks, no zlib). */
bool WriteGlitchPng(const std::filesystem::path& path, const GlitchImage& image);

/** The last `max_lines` lines of `text`. */
std::string LastLines(const std::string& text, size_t max_lines);

/** Makes `root/<stamp>` (or `<stamp>-2`, `-3` ... when taken) and keeps the newest `keep` reports. */
std::filesystem::path NewGlitchFolder(const std::filesystem::path& root, const std::string& stamp,
                                      size_t keep);

class GlitchReporter : public SettingOwner {
 public:
  REX_SETTING(i32, guest_capture_every_s, 0,
              "Write the guest output as captures/guest-NNNN.png next to the log every N seconds "
              "(0 = off); for hidden test runs",
              Range{0, 3600}, kStartupOnly);

  explicit GlitchReporter(ISettingsRegistry& settings)
      : SettingOwner("glitch"), settings_(settings) {}
  ~GlitchReporter();

  /** Starts a report; ignored while the previous one is still being written. */
  void Report(u64 frame);

  /** ~/Library/Logs/<app>/glitches next to the log, else <user data>/glitches. */
  static std::filesystem::path Root();

  /** Starts the guest_capture_every_s worker when it is set. */
  void StartCaptures();

 private:
  ISettingsRegistry& settings_;
  std::atomic<bool> busy_{false};
  std::atomic<bool> stop_{false};
  std::thread worker_;
  std::thread capture_;
};

}  // namespace rex::ui
