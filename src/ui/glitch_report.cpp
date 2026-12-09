// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/glitch_report.cpp
 * @brief       "Report a Glitch" (fork b51a8008 + review fixes f525883b).
 */

#include "ui/glitch_report.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>
#include <sstream>

#include <rex/gpu/frame_grab.h>
#include <rex/hid/input_record.h>
#include <rex/logging/logger.h>
#include <rex/logging/log_category.h>
#include <rex/module.h>
#include <rex/path_settings.h>
#include <rex/settings_registry.h>
#include <rex/version.h>

namespace rex::ui {
namespace {

constexpr size_t kReportsKept = 5;  // each holds a screenshot and a trace (tens of MB)

u32 Crc32(u32 crc, const u8* p, size_t n) {
  static const auto table = [] {
    std::array<u32, 256> t{};
    for (u32 i = 0; i < 256; i++) {
      u32 c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  crc = ~crc;
  for (size_t i = 0; i < n; i++) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

void WriteText(const std::filesystem::path& path, const std::string& text) {
  std::ofstream(path, std::ios::binary) << text;
}

}  // namespace

// shortcut: stored (uncompressed) deflate blocks, so a 1080p capture is ~6 MB; use zlib if size matters.
bool WriteGlitchPng(const std::filesystem::path& path, const GlitchImage& img) {
  std::vector<u8> raw;
  raw.reserve((size_t(img.width) * 3 + 1) * img.height);
  for (u32 y = 0; y < img.height; y++) {
    raw.push_back(0);
    const u8* row = img.rgba.data() + size_t(y) * img.stride;
    for (u32 x = 0; x < img.width; x++) raw.insert(raw.end(), row + x * 4, row + x * 4 + 3);
  }
  std::vector<u8> z = {0x78, 0x01};
  u32 a = 1, b = 0;
  for (u8 v : raw) {
    a = (a + v) % 65521;
    b = (b + a) % 65521;
  }
  for (size_t pos = 0;;) {
    const size_t n = std::min<size_t>(65535, raw.size() - pos);
    const bool last = pos + n >= raw.size();
    z.push_back(last ? 1 : 0);
    z.insert(z.end(), {u8(n), u8(n >> 8), u8(~n), u8((~n) >> 8)});
    z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
    pos += n;
    if (last) break;
  }
  const u32 adler = (b << 16) | a;
  z.insert(z.end(), {u8(adler >> 24), u8(adler >> 16), u8(adler >> 8), u8(adler)});
  std::ofstream out(path, std::ios::binary);
  auto be32 = [&](u32 v) {
    const char c[4] = {char(v >> 24), char(v >> 16), char(v >> 8), char(v)};
    out.write(c, 4);
  };
  auto chunk = [&](const char* type, const std::vector<u8>& d) {
    be32(u32(d.size()));
    std::vector<u8> t(type, type + 4);
    t.insert(t.end(), d.begin(), d.end());
    out.write(reinterpret_cast<const char*>(t.data()), std::streamsize(t.size()));
    be32(Crc32(0, t.data(), t.size()));
  };
  out.write("\x89PNG\r\n\x1a\n", 8);
  std::vector<u8> ihdr;
  for (u32 v : {img.width, img.height}) ihdr.insert(ihdr.end(), {u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v)});
  ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
  chunk("IHDR", ihdr);
  chunk("IDAT", z);
  chunk("IEND", {});
  return bool(out);
}

std::string LastLines(const std::string& text, size_t max_lines) {
  size_t keep = text.size();
  // A trailing newline ends the last line rather than starting an empty one.
  if (keep > 0 && text[keep - 1] == '\n') keep--;
  for (size_t lines = 0; keep > 0; lines++) {
    const size_t nl = text.rfind('\n', keep - 1);
    if (nl == std::string::npos) return text;
    if (lines + 1 == max_lines) return text.substr(nl + 1);
    keep = nl;
  }
  return text;
}

std::filesystem::path NewGlitchFolder(const std::filesystem::path& root, const std::string& stamp,
                                      size_t keep) {
  std::error_code ec;
  std::filesystem::path dir = root / stamp;
  for (int n = 2; std::filesystem::exists(dir, ec); n++) dir = root / std::format("{}-{}", stamp, n);
  std::filesystem::create_directories(dir, ec);
  // Names sort by time (same-second reports get -2, -3 ...); dot folders are not reports.
  std::vector<std::filesystem::path> reports;
  for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
    if (e.is_directory(ec) && e.path().filename().string()[0] != '.') reports.push_back(e.path());
  }
  std::sort(reports.begin(), reports.end(), [](const auto& x, const auto& y) {
    const auto xs = x.filename().string(), ys = y.filename().string();
    // "<stamp>" before "<stamp>-2" before "<stamp>-10".
    return xs.substr(0, 15) != ys.substr(0, 15) ? xs < ys : xs.size() != ys.size() ? xs.size() < ys.size() : xs < ys;
  });
  for (size_t i = 0; i + keep < reports.size(); i++) std::filesystem::remove_all(reports[i], ec);
  return dir;
}

std::filesystem::path GlitchReporter::Root() {
  const std::filesystem::path log = CurrentLogFile();
  return (log.empty() ? REX_PATHS().user_root.Get() : log.parent_path()) / "glitches";
}

GlitchReporter::~GlitchReporter() {
  stop_ = true;
  if (worker_.joinable()) worker_.join();
  if (capture_.joinable()) capture_.join();
}

void GlitchReporter::StartCaptures() {
  const int every = guest_capture_every_s.Get();
  if (every <= 0 || capture_.joinable()) return;
  capture_ = std::thread([this, every] {
    const auto dir = Root().parent_path() / "captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    for (int n = 0, waited = 0; !stop_;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      if (++waited < every) continue;
      waited = 0;
      auto* grab = REX_INTERFACE(rex::gpu::IFrameGrab);
      GlitchImage img;
      if (grab && grab->GrabGuestFrame(img.width, img.height, img.stride, img.rgba) && img.width &&
          img.height) {
        WriteGlitchPng(dir / std::format("guest-{:04d}.png", n++), img);
      }
    }
  });
}

void GlitchReporter::Report(u64 frame) {
  if (busy_.exchange(true)) return;
  const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  char stamp[32];
  std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&t));
  const std::filesystem::path dir = NewGlitchFolder(Root(), stamp, kReportsKept);
  std::string notes = std::format("glitch report {}\nbuild: rexglue {} ({})\nframe_count: {}\n", stamp,
                                  REXGLUE_VERSION_STRING, REXGLUE_BUILD_IDENTITY, frame);

  // Input first: it is the cheapest and the part that must not move on.
  if (auto* record = REX_INTERFACE(rex::hid::IInputRecord)) {
    WriteText(dir / "input.txt", record->RecentInputText(60000));
    notes += "input: input.txt (last 60 s of pad input)\n";
  } else {
    notes += "input: none (no input module)\n";
  }
  if (auto saved = settings_.Save(dir / "settings.toml"); saved) {
    notes += "settings: settings.toml\n";
  } else {
    notes += std::format("settings: not saved ({})\n", saved.error().message);
  }
  // shortcut: no savepoint yet (v0.11 has no savepoint code); add it, off by default, with the port.

  // The rest waits on frames, so it runs off the UI thread. The previous worker has finished (busy).
  if (worker_.joinable()) worker_.join();
  worker_ = std::thread([this, dir, notes = std::move(notes)]() mutable {
    auto* grab = REX_INTERFACE(rex::gpu::IFrameGrab);
    GlitchImage img;
    if (grab && grab->GrabGuestFrame(img.width, img.height, img.stride, img.rgba) && img.width &&
        img.height && WriteGlitchPng(dir / "screenshot.png", img)) {
      notes += std::format("screenshot: screenshot.png {}x{}\n", img.width, img.height);
    } else {
      notes += "screenshot: not captured\n";
    }
    std::filesystem::path trace;
    if (grab && !stop_) trace = grab->TraceNextFrame(dir, 10000);
    notes += trace.empty()
                 ? "gpu trace: none (renderer without a recorder, REX_GPU_TRACE_* set by hand, or no frame in 10 s)\n"
                 : std::format("gpu trace: {}\n", trace.filename().string());
    REX_LOGGER().Flush();
    {
      std::ifstream in(CurrentLogFile(), std::ios::binary);
      std::stringstream ss;
      ss << in.rdbuf();
      WriteText(dir / "log-tail.txt", LastLines(ss.str(), 5000));
    }
    notes += "log: log-tail.txt (last 5000 lines)\n";
    WriteText(dir / "report.txt", notes);
    REXUI_INFO("[glitch] report written to {}", dir.string());
    busy_ = false;
  });
}

}  // namespace rex::ui
