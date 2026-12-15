/**
 * @file        ui/overlay/system_font.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include "ui/overlay/system_font.h"

#include <array>
#include <cstring>
#include <fstream>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>
#endif

namespace rex::ui {

bool IsSfntFontFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::array<char, 4> magic{};
  if (!file.read(magic.data(), magic.size())) return false;
  static constexpr std::array<char, 4> kTrueType1{0, 1, 0, 0};
  return magic == kTrueType1 || std::memcmp(magic.data(), "OTTO", 4) == 0 ||
         std::memcmp(magic.data(), "true", 4) == 0 || std::memcmp(magic.data(), "ttcf", 4) == 0;
}

std::string FindAppleSystemFontPath(bool bold) {
#if defined(__APPLE__)
  CTFontRef font = CTFontCreateUIFontForLanguage(
      bold ? kCTFontUIFontEmphasizedSystem : kCTFontUIFontSystem, 0.0, nullptr);
  if (!font) return {};
  std::string result;
  CFURLRef url = static_cast<CFURLRef>(CTFontCopyAttribute(font, kCTFontURLAttribute));
  if (url) {
    char buffer[1024];
    if (CFURLGetFileSystemRepresentation(url, true, reinterpret_cast<UInt8*>(buffer),
                                         sizeof(buffer)) &&
        IsSfntFontFile(buffer)) {
      result = buffer;
    }
    CFRelease(url);
  }
  CFRelease(font);
  return result;
#else
  (void)bold;
  return {};
#endif
}

}  // namespace rex::ui
