/**
 * @file        tests/unit/gpu/texture_cache_test.cpp
 * @brief       Tests of texture binding invalidation and selective outdated rechecks.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"

namespace {

using rex::test::FakeTitleContext;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

/** A tiled 2D 8_8_8_8 texture with one level. */
rex::xenos::TextureFetch MakeTextureFetch2D(rex::u32 address, rex::u32 width, rex::u32 height) {
  rex::xenos::TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.endianness = rex::xenos::Endian::k8in32;
  fetch.tiled = 1;
  fetch.pitch = width >> 5;
  fetch.base_address = address >> 12;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  return fetch;
}

void SetTextureFetch(rex::xenos::RegisterFile& registers, rex::u32 index,
                     const rex::xenos::TextureFetch& fetch) {
  std::memcpy(
      &registers.values[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0) +
                        (sizeof(fetch) / sizeof(rex::u32)) * index],
      &fetch, sizeof(fetch));
}

class TestSharedMemory final : public rex::gpu::SharedMemory {
 public:
  explicit TestSharedMemory(FakeTitleContext& title) : SharedMemory(title, title) {
    InitializeCommon();
  }

  rex::u32 uploads = 0;

 protected:
  bool UploadRanges(const std::vector<std::pair<rex::u32, rex::u32>>& ranges) override {
    ++uploads;
    for (const auto& [start, count] : ranges) {
      MarkRangeValid(start << GetPageSizeLog2(), count << GetPageSizeLog2(), false);
    }
    return true;
  }
};

class TestTextureCache final : public rex::gpu::TextureCache {
 public:
  TestTextureCache(const rex::xenos::RegisterFile& registers,
                   const rex::gpu::XenosSettings& settings, rex::gpu::SharedMemory& shared_memory,
                   rex::u32 draw_resolution_scale_x = 1, rex::u32 draw_resolution_scale_y = 1)
      : TextureCache(registers, settings, shared_memory, draw_resolution_scale_x,
                     draw_resolution_scale_y) {}

  using TextureCache::GetTextureKeyFromFetchConstant;
  using TextureCache::Texture;
  using TextureCache::TextureKey;

  rex::u32 loads = 0;
  rex::u64 load_bytes = 0;
  std::vector<rex::u32> binding_masks;
  /** Fetch constant slots passed to UpdateHostTextureBindings, summed over all calls. */
  rex::u64 binding_slots = 0;
  bool scaled_resolve_supported = false;
  /** Calls of CreateTexture, failed ones included. */
  rex::u32 creates = 0;
  /** True makes CreateTexture fail. */
  bool fail_creation = false;

  /** The texture bound to the fetch constant by the latest request, or null. */
  const Texture* BoundTexture(rex::u32 index) const {
    const TextureBinding* binding = GetValidTextureBinding(index);
    return binding ? binding->texture : nullptr;
  }

  bool CommitScaledResolveMemory(rex::u32, rex::u32, rex::u32) override { return true; }

 protected:
  class TestTexture final : public Texture {
   public:
    TestTexture(TextureCache& cache, const TextureKey& key) : Texture(cache, key) {}
  };

  bool IsScaledResolveSupportedForFormat(TextureKey) const override {
    return scaled_resolve_supported;
  }
  rex::u32 GetHostFormatSwizzle(TextureKey) const override { return rex::xenos::REXGPU_SWIZZLE_RGBA; }
  rex::u32 GetMaxHostTextureWidthHeight(rex::xenos::DataDimension) const override {
    return rex::xenos::kTexture2DCubeMaxWidthHeight;
  }
  rex::u32 GetMaxHostTextureDepthOrArraySize(rex::xenos::DataDimension) const override {
    return rex::xenos::kTexture3DMaxDepth;
  }
  std::unique_ptr<Texture> CreateTexture(TextureKey key) override {
    ++creates;
    if (fail_creation) {
      return nullptr;
    }
    return std::make_unique<TestTexture>(*this, key);
  }
  bool LoadHostTextureDataFromResidentMemory(Texture& texture, bool load_base,
                                             bool load_mips) override {
    ++loads;
    if (load_base) {
      load_bytes += texture.GetGuestBaseSize();
    }
    if (load_mips) {
      load_bytes += texture.GetGuestMipsSize();
    }
    return true;
  }
  void UpdateHostTextureBindings(rex::u32 fetch_constant_mask) override {
    binding_slots += static_cast<rex::u64>(std::popcount(fetch_constant_mask));
    binding_masks.push_back(fetch_constant_mask);
  }
};

constexpr rex::u32 kFirstAddress = 0x01000000;
constexpr rex::u32 kAddressStride = 0x10000;

rex::u32 TextureAddress(rex::u32 index) {
  return kFirstAddress + index * kAddressStride;
}

/** Sets fetch constants 0 to count - 1 to 64x64 textures kAddressStride apart. */
void SetTextureFetches(rex::xenos::RegisterFile& registers, rex::u32 count) {
  for (rex::u32 i = 0; i < count; ++i) {
    SetTextureFetch(registers, i, MakeTextureFetch2D(TextureAddress(i), 64, 64));
  }
}

rex::u32 TextureBytes(TestTextureCache& cache, const rex::xenos::RegisterFile& registers) {
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(registers.GetTextureFetch(0), key, nullptr);
  REQUIRE(key.is_valid);
  return key.GetGuestLayout().base.level_data_extent_bytes;
}

/** A CPU write of exactly the range, as from a write fault. */
void WriteFromCpu(TestSharedMemory& shared, rex::u32 address, rex::u32 length) {
  auto lock = shared.AcquireLock();
  shared.OnPhysicalWrite({address, length}, true);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A bound texture loads once and a second request loads nothing",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  const rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  SetTextureFetch(registers, 0, fetch);
  TestTextureCache cache(registers, settings, shared);

  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  REQUIRE(key.is_valid);
  const rex::u32 expected_bytes = key.GetGuestLayout().base.level_data_extent_bytes;

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(cache.load_bytes == expected_bytes);
  REQUIRE(cache.binding_masks.size() == 1);
  CHECK(cache.binding_masks[0] == 1);
  CHECK(shared.uploads == 1);

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(cache.binding_masks.size() == 1);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A write to one of 8 bound textures reloads only it",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 8);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0xFF);
  REQUIRE(cache.loads == 8);
  const TestTextureCache::Texture* bound[8];
  for (rex::u32 i = 0; i < 8; ++i) {
    bound[i] = cache.BoundTexture(i);
    REQUIRE(bound[i] != nullptr);
  }

  WriteFromCpu(shared, TextureAddress(3), TextureBytes(cache, registers));
  cache.RequestTextures(0xFF);
  CHECK(cache.loads == 9);
  for (rex::u32 i = 0; i < 8; ++i) {
    CHECK(cache.BoundTexture(i) == bound[i]);
  }
}

REX_TEST_CASE_METHOD(Fixture,
                     "A write to a bound texture reloads it after its fetch constant is rewritten",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 8);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0xFF);
  REQUIRE(cache.loads == 8);
  const TestTextureCache::Texture* bound[8];
  for (rex::u32 i = 0; i < 8; ++i) {
    bound[i] = cache.BoundTexture(i);
    REQUIRE(bound[i] != nullptr);
  }
  const rex::u64 binding_slots = cache.binding_slots;

  WriteFromCpu(shared, TextureAddress(3), TextureBytes(cache, registers));
  cache.TextureFetchConstantsWritten(0, 7);
  cache.RequestTextures(0xFF);
  CHECK(cache.loads == 9);
  CHECK(cache.binding_slots == binding_slots);
  for (rex::u32 i = 0; i < 8; ++i) {
    CHECK(cache.BoundTexture(i) == bound[i]);
  }
}

REX_TEST_CASE_METHOD(Fixture, "An outdated unused binding reloads at its next use",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 2);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0b11);
  REQUIRE(cache.loads == 2);
  const TestTextureCache::Texture* texture_1 = cache.BoundTexture(1);

  WriteFromCpu(shared, TextureAddress(1), TextureBytes(cache, registers));
  cache.RequestTextures(0b01);
  CHECK(cache.loads == 2);
  cache.RequestTextures(0b11);
  CHECK(cache.loads == 3);
  CHECK(cache.BoundTexture(1) == texture_1);
  cache.RequestTextures(0b11);
  CHECK(cache.loads == 3);
}

REX_TEST_CASE_METHOD(
    Fixture,
    "A scaled resolve over a bound texture toggles it scaled and a CPU write toggles it back",
    "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  const rex::u32 texture_bytes = TextureBytes(cache, registers);

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  const TestTextureCache::Texture* unscaled = cache.BoundTexture(0);
  REQUIRE(unscaled != nullptr);
  CHECK(unscaled->GetKey().scaled_resolve == 0);

  const size_t masks_before_toggle = cache.binding_masks.size();
  cache.MarkRangeAsResolved(TextureAddress(0), texture_bytes);
  cache.RequestTextures(1);
  const TestTextureCache::Texture* scaled = cache.BoundTexture(0);
  REQUIRE(scaled != nullptr);
  CHECK(scaled != unscaled);
  CHECK(scaled->GetKey().scaled_resolve == 1);
  CHECK(cache.loads == 2);
  REQUIRE(cache.binding_masks.size() > masks_before_toggle);
  CHECK((cache.binding_masks.back() & 1) != 0);

  const size_t masks_before_write = cache.binding_masks.size();
  WriteFromCpu(shared, TextureAddress(0), texture_bytes);
  cache.RequestTextures(1);
  CHECK(cache.BoundTexture(0) == unscaled);
  CHECK(cache.loads == 3);
  REQUIRE(cache.binding_masks.size() > masks_before_write);
  CHECK((cache.binding_masks.back() & 1) != 0);
}

REX_TEST_CASE_METHOD(Fixture, "Two bindings of one texture load it once", "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 1);
  SetTextureFetch(registers, 1, MakeTextureFetch2D(TextureAddress(0), 64, 64));
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0b11);
  CHECK(cache.loads == 1);
  CHECK(cache.creates == 1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundTexture(1) == cache.BoundTexture(0));

  WriteFromCpu(shared, TextureAddress(0), TextureBytes(cache, registers));
  cache.RequestTextures(0b11);
  CHECK(cache.loads == 2);
  CHECK(cache.creates == 1);
  CHECK(cache.BoundTexture(1) == cache.BoundTexture(0));
}

REX_TEST_CASE_METHOD(Fixture,
                     "A texture that failed to be created is retried at the next outdated texture",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 2);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0b01);
  REQUIRE(cache.loads == 1);
  cache.fail_creation = true;
  cache.RequestTextures(0b11);
  CHECK(cache.creates == 2);
  CHECK(cache.BoundTexture(1) == nullptr);
  cache.fail_creation = false;

  // Failed creation is retried only once some texture becomes outdated.
  cache.RequestTextures(0b11);
  CHECK(cache.creates == 2);
  CHECK(cache.BoundTexture(1) == nullptr);

  WriteFromCpu(shared, TextureAddress(0), TextureBytes(cache, registers));
  cache.RequestTextures(0b11);
  CHECK(cache.creates == 3);
  CHECK(cache.BoundTexture(1) != nullptr);
  CHECK(cache.loads == 3);
}

REX_TEST_CASE_METHOD(Fixture, "A write to one of 8 bound textures updates no host texture bindings",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetches(registers, 8);
  TestTextureCache cache(registers, settings, shared);

  cache.RequestTextures(0xFF);
  REQUIRE(cache.loads == 8);
  const rex::u64 binding_slots = cache.binding_slots;

  WriteFromCpu(shared, TextureAddress(3), TextureBytes(cache, registers));
  cache.RequestTextures(0xFF);
  CHECK(cache.binding_slots == binding_slots);
  CHECK(cache.loads == 9);
}

REX_TEST_CASE_METHOD(Fixture, "A texture fetch constant of the invalid type still binds by default",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  CHECK(settings.allow_invalid_fetch_constants.Get());
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  rex::xenos::TextureFetch fetch = MakeTextureFetch2D(0x00100000, 64, 64);
  fetch.type = rex::xenos::FetchConstantType::kInvalidTexture;
  TestTextureCache cache(registers, settings, shared);

  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  CHECK(key.is_valid);

  REQUIRE(settings.allow_invalid_fetch_constants.Set(false));
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  CHECK_FALSE(key.is_valid);
}
