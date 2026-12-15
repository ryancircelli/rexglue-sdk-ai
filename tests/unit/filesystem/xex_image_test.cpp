/**
 * @file        tests/unit/filesystem/xex_image_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstring>
#include <vector>

#include <rex/filesystem/xex.h>
#include <rex/kernel/types/xex.h>

#include "base/xex_builder.h"
#include "filesystem/xex_image.h"

namespace rex {

namespace {

using filesystem::XEXImage;
using test::BuildXEX;
using test::PutBE32;
using test::TestImage;
using test::XEXSpec;

constexpr size_t kTableOffset = 0x18;

u32 GetBE32(const std::vector<u8>& data, size_t offset) {
  return *filesystem::ReadBE32(data, offset);
}

// Offset in the file of the value word of an optional header table entry.
size_t ValueWordOf(const std::vector<u8>& file, u32 key) {
  const u32 count = GetBE32(file, 0x14);
  for (u32 i = 0; i < count; ++i) {
    if (GetBE32(file, kTableOffset + i * 8) == key) {
      return kTableOffset + i * 8 + 4;
    }
  }
  FAIL("optional header key not present");
  return 0;
}

std::vector<u8> BasicFile(XEXSpec spec = {}) {
  spec.image = TestImage(0x1000);
  return BuildXEX(spec);
}

// Builds a base and a patch whose descriptor `edit` may change before the patch is assembled.
struct PatchPair {
  std::vector<u8> base_file;
  std::vector<u8> patch_file;
};

template <typename Edit>
PatchPair BuildPair(Edit&& edit) {
  XEXSpec base_spec;
  base_spec.image = TestImage(0x1000);
  PatchPair pair;
  pair.base_file = BuildXEX(base_spec);
  auto base = XEXImage::Parse(pair.base_file);
  REQUIRE(base);
  XEXSpec patch_spec;
  patch_spec.module_flags = kernel::kXEXModulePatchDelta;
  patch_spec.compression = kernel::kXEXCompressionDelta;
  patch_spec.patch_descriptor = test::BuildPatchDescriptor(*base);
  edit(patch_spec.patch_descriptor);
  patch_spec.patch_body = test::BuildPatchBody();
  pair.patch_file = BuildXEX(patch_spec);
  return pair;
}

}  // namespace

REX_TEST_CASE("XEX byte readers stop at the end of the data", "[filesystem][xex]") {
  const std::vector<u8> bytes = {0x01, 0x02, 0x03, 0x04, 0x05};
  CHECK(filesystem::ReadBE32(bytes, 0) == 0x01020304u);
  CHECK(filesystem::ReadBE32(bytes, 1) == 0x02030405u);
  CHECK_FALSE(filesystem::ReadBE32(bytes, 2));
  CHECK_FALSE(filesystem::ReadBE32(bytes, 5));
  CHECK_FALSE(filesystem::ReadBE32(bytes, 0xFFFFFFFFu));
  CHECK_FALSE(filesystem::ReadBE32(std::span<const u8>{}, 0));
}

REX_TEST_CASE("XEX optional header count rejects tables past the header", "[filesystem][xex]") {
  auto file = BasicFile();
  const u32 header_size = GetBE32(file, 0x8);
  const auto header = std::span<const u8>(file).first(header_size);
  CHECK(filesystem::OptHeaderCount(header).has_value());

  PutBE32(file, 0x14, 0xFFFFFFFF);
  CHECK_FALSE(filesystem::OptHeaderCount(std::span<const u8>(file).first(header_size)));
  CHECK_FALSE(filesystem::FindOptHeaderEntry(std::span<const u8>(file).first(header_size),
                                             kernel::kXEXHeaderEntryPoint));
  // A header that ends inside the fixed prefix has no count at all.
  for (size_t length = 0; length < kTableOffset; ++length) {
    CHECK_FALSE(filesystem::OptHeaderCount(std::span<const u8>(file).first(length)));
  }
}

REX_TEST_CASE("XEX parse survives every truncation of the header", "[filesystem][xex]") {
  const auto file = BasicFile();
  const u32 header_size = GetBE32(file, 0x8);
  for (size_t length = 0; length < header_size; ++length) {
    CHECK_FALSE(XEXImage::Parse(std::span<const u8>(file).first(length)));
  }
  CHECK(XEXImage::Parse(std::span<const u8>(file).first(header_size)));
}

REX_TEST_CASE("XEX parse rejects a corrupt header size, table and security offset",
              "[filesystem][xex]") {
  const auto file = BasicFile();

  auto small_header = file;
  PutBE32(small_header, 0x8, 0x10);
  CHECK_FALSE(XEXImage::Parse(small_header));

  auto huge_header = file;
  PutBE32(huge_header, 0x8, 0xFFFFFFFF);
  CHECK_FALSE(XEXImage::Parse(huge_header));

  auto huge_table = file;
  PutBE32(huge_table, 0x14, 0x20000000);
  CHECK_FALSE(XEXImage::Parse(huge_table));

  for (const u32 offset : {0xFFFFFFFFu, 0xFFFFFFF0u, GetBE32(file, 0x8), GetBE32(file, 0x8) - 4}) {
    auto bad_security = file;
    PutBE32(bad_security, 0x10, offset);
    CHECK_FALSE(XEXImage::Parse(bad_security));
  }
}

REX_TEST_CASE("XEX parse rejects page descriptors that overflow the image size", "[filesystem][xex]") {
  auto file = BasicFile();
  const u32 security = GetBE32(file, 0x10);
  const size_t count_offset = security + 0x180;
  REQUIRE(GetBE32(file, count_offset) == 1u);
  // One run of 0x0FFFFFFF pages of 64 KB wraps a 32 bit image size.
  PutBE32(file, count_offset + 4, (0x0FFFFFFFu << 4) | kernel::kXEXSectionCode);
  auto flags = file;
  PutBE32(flags, security + 0x10C, GetBE32(file, security + 0x10C) & ~kernel::kXEXImagePageSize4KB);
  CHECK_FALSE(XEXImage::Parse(flags));
}

REX_TEST_CASE("XEX optional headers with corrupt offsets are never read out of range",
              "[filesystem][xex]") {
  XEXSpec spec;
  spec.alternate_title_ids = {0x11111111, 0x22222222};
  const auto file = BasicFile(spec);
  const u32 header_size = GetBE32(file, 0x8);
  const u32 count = GetBE32(file, 0x14);

  const std::array<u32, 8> offsets = {0xFFFFFFFFu, 0xFFFFFFFCu, 0x80000000u, header_size,
                                      header_size - 1, header_size - 4,       header_size - 8, 0};
  for (u32 i = 0; i < count; ++i) {
    const u32 key = GetBE32(file, kTableOffset + i * 8);
    for (const u32 offset : offsets) {
      auto corrupt = file;
      PutBE32(corrupt, kTableOffset + i * 8 + 4, offset);
      auto image = XEXImage::Parse(corrupt);
      if (!image) {
        continue;
      }
      const auto type = static_cast<kernel::XEXHeaderKey>(key);
      // None of these may touch bytes past the header; the result is allowed to be absent.
      (void)image->GetOptHeader<kernel::XEXOptU32Words>(type);
      (void)image->GetOptHeaderValue(type);
      (void)image->GetAlternateTitleIDs();
      std::vector<u8> out(image->GetImageSize());
      (void)image->Decode(corrupt, out);
    }
  }
}

REX_TEST_CASE("XEX decode rejects a file format header that is too small", "[filesystem][xex]") {
  XEXSpec spec;
  spec.compression = kernel::kXEXCompressionNormal;
  const auto file = BasicFile(spec);

  for (const u32 declared : {4u, 8u, 0x20u}) {
    auto corrupt = file;
    const u32 at = GetBE32(corrupt, ValueWordOf(corrupt, kernel::kXEXHeaderFileFormatInfo));
    PutBE32(corrupt, at, declared);
    auto image = XEXImage::Parse(corrupt);
    REQUIRE(image);
    std::vector<u8> out(image->GetImageSize());
    CHECK_FALSE(image->Decode(corrupt, out));
  }
}

REX_TEST_CASE("XEX patch source digest is the SHA1 of the base signature", "[filesystem][xex]") {
  auto base = XEXImage::Parse(BasicFile());
  REQUIRE(base);
  const auto& signature = base->GetSecurity().rsa_signature;
  auto digest = test::SHA1Of(signature);

  CHECK(filesystem::PatchSourceDigestMatches(signature, digest));
  auto flipped = digest;
  flipped[19] ^= 1;
  CHECK_FALSE(filesystem::PatchSourceDigestMatches(signature, flipped));
  CHECK_FALSE(filesystem::PatchSourceDigestMatches(signature, std::span<const u8>(digest).first(19)));
  CHECK_FALSE(filesystem::PatchSourceDigestMatches(std::span<const u8>(signature).first(0x80), digest));
}

REX_TEST_CASE("XEX patch applies with a matching digest", "[filesystem][xex]") {
  const auto pair = BuildPair([](std::vector<u8>&) {});
  auto base = XEXImage::Parse(pair.base_file);
  auto patch = XEXImage::Parse(pair.patch_file);
  REQUIRE(base);
  REQUIRE(patch);
  const auto* descriptor = patch->GetOptHeader<kernel::XEXOptDeltaPatchDescriptor>(
      kernel::kXEXHeaderDeltaPatchDescriptor);
  REQUIRE(descriptor);
  CHECK(filesystem::PatchSourceDigestMatches(base->GetSecurity().rsa_signature,
                                             descriptor->digest_source));
  CHECK(base->ApplyHeaderDelta(*patch));
}

REX_TEST_CASE("XEX patch with a different source digest still applies when the image key binds",
              "[filesystem][xex]") {
  const auto pair = BuildPair([](std::vector<u8>& descriptor) { descriptor[0xC] ^= 0xFF; });
  auto base = XEXImage::Parse(pair.base_file);
  auto patch = XEXImage::Parse(pair.patch_file);
  REQUIRE(base);
  REQUIRE(patch);
  const auto* descriptor = patch->GetOptHeader<kernel::XEXOptDeltaPatchDescriptor>(
      kernel::kXEXHeaderDeltaPatchDescriptor);
  REQUIRE(descriptor);
  CHECK_FALSE(filesystem::PatchSourceDigestMatches(base->GetSecurity().rsa_signature,
                                                   descriptor->digest_source));
  CHECK(base->ApplyHeaderDelta(*patch));
}

REX_TEST_CASE("XEX patch rejects a bad image key", "[filesystem][xex]") {
  const auto pair = BuildPair([](std::vector<u8>& descriptor) { descriptor[0x20] ^= 0xFF; });
  auto base = XEXImage::Parse(pair.base_file);
  auto patch = XEXImage::Parse(pair.patch_file);
  REQUIRE(base);
  REQUIRE(patch);
  std::vector<u8> decoded(base->GetImageSize());
  REQUIRE(base->Decode(pair.base_file, decoded));
  auto patched = base->ApplyHeaderDelta(*patch);
  REQUIRE(patched);
  CHECK_FALSE((*patched)->ApplyImageDelta(*patch, decoded));
}

REX_TEST_CASE("XEX patch rejects target header sizes that cannot hold a header",
              "[filesystem][xex]") {
  for (const u32 target : {0u, 4u, 0x17u}) {
    const auto pair = BuildPair([&](std::vector<u8>& descriptor) { PutBE32(descriptor, 0x30, target); });
    auto base = XEXImage::Parse(pair.base_file);
    auto patch = XEXImage::Parse(pair.patch_file);
    REQUIRE(base);
    REQUIRE(patch);
    CHECK_FALSE(base->ApplyHeaderDelta(*patch));
  }
}

REX_TEST_CASE("XEX patch rejects a descriptor that declares too few bytes", "[filesystem][xex]") {
  const auto pair = BuildPair([](std::vector<u8>&) {});
  auto base = XEXImage::Parse(pair.base_file);
  REQUIRE(base);
  for (const u32 declared : {4u, 0x10u, 0x4Cu}) {
    auto corrupt = pair.patch_file;
    const u32 at = GetBE32(corrupt, ValueWordOf(corrupt, kernel::kXEXHeaderDeltaPatchDescriptor));
    PutBE32(corrupt, at, declared);
    auto patch = XEXImage::Parse(corrupt);
    REQUIRE(patch);
    CHECK_FALSE(base->ApplyHeaderDelta(*patch));
  }
}

}  // namespace rex
