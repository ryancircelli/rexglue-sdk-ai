// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/ui/glitch_report_test.cpp
 * @brief       Report a Glitch folder naming, retention, log tail and PNG (fork b51a8008, f525883b).
 */

#include "rex_test.h"

#include <fstream>

#include "ui/glitch_report.h"

namespace fs = std::filesystem;

REX_TEST_CASE("glitch log tail keeps the last lines", "[ui][glitch]") {
  REQUIRE(rex::ui::LastLines("a\nb\nc\n", 2) == "b\nc\n");
  REQUIRE(rex::ui::LastLines("a\nb\nc", 5) == "a\nb\nc");
  REQUIRE(rex::ui::LastLines("", 3).empty());
}

REX_TEST_CASE("glitch folders get -2 suffixes and only the newest are kept", "[ui][glitch]") {
  const fs::path root = fs::temp_directory_path() / "rex-glitch-test";
  fs::remove_all(root);
  const fs::path a = rex::ui::NewGlitchFolder(root, "2026-01-01_00-00-00", 2);
  const fs::path b = rex::ui::NewGlitchFolder(root, "2026-01-01_00-00-00", 2);
  REQUIRE(a.filename() == "2026-01-01_00-00-00");
  REQUIRE(b.filename() == "2026-01-01_00-00-00-2");
  rex::ui::NewGlitchFolder(root, "2026-01-01_00-00-01", 2);
  rex::ui::NewGlitchFolder(root, "2026-01-01_00-00-02", 2);
  size_t count = 0;
  for (const auto& entry : fs::directory_iterator(root)) count += entry.is_directory();
  REQUIRE(count == 2);
  REQUIRE(fs::exists(root / "2026-01-01_00-00-02"));
  REQUIRE_FALSE(fs::exists(a));
  fs::remove_all(root);
}

REX_TEST_CASE("glitch screenshot is a PNG", "[ui][glitch]") {
  rex::ui::GlitchImage image{2, 2, 8, std::vector<rex::u8>(16, 0x80)};
  const fs::path path = fs::temp_directory_path() / "rex-glitch-test.png";
  REQUIRE(rex::ui::WriteGlitchPng(path, image));
  std::ifstream in(path, std::ios::binary);
  char sig[8] = {};
  in.read(sig, 8);
  REQUIRE(std::string(sig + 1, 3) == "PNG");
  fs::remove(path);
}
