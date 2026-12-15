/**
 * @file        tests/unit/ui/system_font_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <filesystem>
#include <fstream>

#include <imgui.h>

#include "ui/overlay/system_font.h"

REX_TEST_CASE("IsSfntFontFile accepts font signatures and rejects other files", "[ui][font]") {
  const auto dir = std::filesystem::temp_directory_path();
  auto write = [&](const char* name, const std::string& bytes) {
    const auto path = dir / name;
    std::ofstream(path, std::ios::binary) << bytes;
    return path;
  };
  const auto ttf = write("rex_font_test.ttf", std::string("\0\1\0\0rest", 8));
  const auto otf = write("rex_font_test.otf", "OTTOrest");
  const auto ttc = write("rex_font_test.ttc", "ttcfrest");
  const auto text = write("rex_font_test.txt", "hello");
  CHECK(rex::ui::IsSfntFontFile(ttf));
  CHECK(rex::ui::IsSfntFontFile(otf));
  CHECK(rex::ui::IsSfntFontFile(ttc));
  CHECK_FALSE(rex::ui::IsSfntFontFile(text));
  CHECK_FALSE(rex::ui::IsSfntFontFile(dir / "rex_font_test_missing.ttf"));
  for (const auto& p : {ttf, otf, ttc, text}) std::filesystem::remove(p);
}

#if defined(__APPLE__)
REX_TEST_CASE("CoreText finds a readable system font that ImGui loads", "[ui][font]") {
  for (const bool bold : {false, true}) {
    const std::string path = rex::ui::FindAppleSystemFontPath(bold);
    REQUIRE_FALSE(path.empty());
    REQUIRE(std::filesystem::file_size(path) > 0);
    REQUIRE(rex::ui::IsSfntFontFile(path));

    ImGuiContext* context = ImGui::CreateContext();
    ImFontConfig config;
    ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(path.c_str(), 30.0f, &config);
    CHECK(font != nullptr);
    ImGui::DestroyContext(context);
  }
}
#else
REX_TEST_CASE("No Apple system font is reported elsewhere", "[ui][font]") {
  CHECK(rex::ui::FindAppleSystemFontPath(false).empty());
}
#endif
