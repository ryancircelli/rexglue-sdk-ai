/**
 * @file        base/library_name.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <string_view>
#include <vector>

#include <rex/platform.h>

namespace rex::detail {

/**
 * Returns the platform file name of a shared library.
 *
 * @param name The library target name.
 */
REX_API std::filesystem::path LibraryFileName(std::string_view name);

/**
 * Returns the file name of a module, including the build configuration postfix.
 *
 * @param name The module name without postfix or extension.
 */
REX_API std::filesystem::path ModuleFileName(std::string_view name);

/**
 * Finds a library file in one folder. A missing `lib<stem>.dylib` falls back to
 * `<stem>.framework/<stem>`, the layout the App Store requires inside an iOS app's Frameworks/.
 *
 * @param folder The folder to look in.
 * @param file_name The file name from LibraryFileName or ModuleFileName.
 * @return The path of the file that exists, or empty when neither does.
 */
REX_API std::filesystem::path FindLibraryInFolder(const std::filesystem::path& folder,
                                                  const std::filesystem::path& file_name);

/**
 * Finds a library or module file in the folder rexbase was loaded from, then in the executable
 * folder. When the two are the same folder it looks once.
 *
 * @param file_name The file name from LibraryFileName or ModuleFileName.
 * @param folders Receives every folder that was looked in, in order.
 * @return The path of the first file that exists, or empty when none does.
 */
REX_API std::filesystem::path FindLibraryFile(const std::filesystem::path& file_name,
                                              std::vector<std::filesystem::path>& folders);

}  // namespace rex::detail
