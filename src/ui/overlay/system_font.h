/**
 * @file        ui/overlay/system_font.h
 * @brief       Finds the system UI font file on Apple platforms
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once
#include <filesystem>
#include <string>

namespace rex::ui {

/**
 * True when the file starts with a TrueType, OpenType or font collection signature, so it is
 * something stb_truetype can open.
 */
bool IsSfntFontFile(const std::filesystem::path& path);

/**
 * Asks CoreText for the system UI font (San Francisco) and returns the font file behind it.
 * Works on macOS and iOS, so nothing is bundled.
 *
 * @param bold Ask for the emphasized (bold) system font instead of the regular one.
 * @return The path of a readable sfnt file, or an empty string on other platforms or when
 *         CoreText has no readable file for the font.
 */
std::string FindAppleSystemFontPath(bool bold);

}  // namespace rex::ui
