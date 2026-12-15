/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "rex/graphics/pipeline/texture/cache.h"

#include "rex/chrono/clock.h"
#include "rex/cvar.h"
#include "rex/logging.h"
#include "rex/math.h"
#include "rex/profiling.h"
#include "rex/graphics/flags.h"
#include "rex/graphics/shared_memory.h"

DEFINE_int32(
    draw_resolution_scale_x, 1,
    "Integer pixel width scale used for scaling the rendering resolution "
    "opaquely to the game.\n"
    "Values from 1 to 7 may be supported, depending on device capabilities. "
    "Requires sparse binding (Vulkan) or tiled resources (D3D12) for scales "
    "above 1x1. The emulator will automatically clamp to the maximum supported "
    "scale if the requested value exceeds device limits.\n"
    "Various effects and parts of game rendering pipelines may work "
    "incorrectly as pixels become ambiguous from the game's perspective and "
    "because half-pixel offset (which normally doesn't affect coverage when "
    "MSAA isn't used) becomes full-pixel.",
    "GPU");
DEFINE_int32(
    draw_resolution_scale_y, 1,
    "Integer pixel width scale used for scaling the rendering resolution "
    "opaquely to the game.\n"
    "See draw_resolution_scale_x for more information.",
    "GPU");
DEFINE_int32(
    texture_cache_memory_limit_soft, 1536,
    "Maximum host texture memory usage (in megabytes) above which old textures "
    "will be destroyed.",
    "GPU");
DEFINE_int32(
    texture_cache_memory_limit_soft_lifetime, 30,
    "Seconds a texture should be unused to be considered old enough to be "
    "deleted if texture memory usage exceeds texture_cache_memory_limit_soft.",
    "GPU");
DEFINE_int32(
    texture_cache_memory_limit_hard, 3072,
    "Maximum host texture memory usage (in megabytes) above which textures "
    "will be destroyed as soon as possible.",
    "GPU");
DEFINE_int32(
    texture_cache_memory_limit_render_to_texture, 24,
    "Part of the host texture memory budget (in megabytes) that will be scaled "
    "by the current drawing resolution scale.\n"
    "If texture_cache_memory_limit_soft, for instance, is 384, and this is 24, "
    "it will be assumed that the game will be using roughly 24 MB of "
    "render-to-texture (resolve) targets and 384 - 24 = 360 MB of regular "
    "textures - so with 2x2 resolution scaling, the soft limit will be 360 + "
    "96 MB, and with 3x3, it will be 360 + 216 MB.",
    "GPU");
DEFINE_bool(tiled_shared_memory, true,
            "Enable tiled/sparse resources for efficient large address space "
            "support. Disable for graphics debugger compatibility.",
            "GPU");

namespace rex {
namespace gpu::v10 {

const TextureCache::LoadShaderInfo
    TextureCache::load_shader_info_[kLoadShaderCount] = {
        {1, 4},   // k8bpb
        {2, 4},   // k16bpb
        {4, 3},   // k32bpb
        {8, 2},   // k64bpb
        {16, 1},  // k128bpb
        {2, 4},   // kR5G5B5A1ToB5G5R5A1
        {2, 4},   // kR5G6B5ToB5G6R5
        {2, 4},   // kR5G5B6ToB5G6R5WithRBGASwizzle
        {2, 4},   // kRGBA4ToBGRA4
        {2, 4},   // kRGBA4ToARGB4
        {4, 3},   // kGBGR8ToGRGB8
        {8, 3},   // kGBGR8ToRGB8
        {4, 3},   // kBGRG8ToRGBG8
        {8, 3},   // kBGRG8ToRGB8
        {8, 3},   // kR10G11B11ToRGBA16
        {8, 3},   // kR10G11B11ToRGBA16SNorm
        {8, 3},   // kR11G11B10ToRGBA16
        {8, 3},   // kR11G11B10ToRGBA16SNorm
        {2, 4},   // kR16UNormToFloat
        {2, 4},   // kR16SNormToFloat
        {4, 3},   // kRG16UNormToFloat
        {4, 3},   // kRG16SNormToFloat
        {8, 2},   // kRGBA16UNormToFloat
        {8, 2},   // kRGBA16SNormToFloat
        {4, 2},   // kDXT1ToRGBA8
        {4, 1},   // kDXT3ToRGBA8
        {4, 1},   // kDXT5ToRGBA8
        {2, 1},   // kDXNToRG8
        {1, 2},   // kDXT3A
        {2, 2},   // kDXT3AAs1111ToBGRA4
        {2, 2},   // kDXT3AAs1111ToARGB4
        {1, 2},   // kDXT5AToR8
        {2, 2},   // kCTX1
        {4, 3},   // kDepthUnorm
        {4, 3},   // kDepthFloat
};

TextureCache::TextureCache(const RegisterFile& register_file,
                           SharedMemory& shared_memory,
                           uint32_t draw_resolution_scale_x,
                           uint32_t draw_resolution_scale_y)
    : register_file_(register_file),
      shared_memory_(shared_memory),
      draw_resolution_scale_x_(draw_resolution_scale_x),
      draw_resolution_scale_y_(draw_resolution_scale_y),
      draw_resolution_scale_x_divisor_(draw_resolution_scale_x),
      draw_resolution_scale_y_divisor_(draw_resolution_scale_y) {
  assert_true(draw_resolution_scale_x >= 1);
  assert_true(draw_resolution_scale_x <= kMaxDrawResolutionScaleAlongAxis);
  assert_true(draw_resolution_scale_y >= 1);
  assert_true(draw_resolution_scale_y <= kMaxDrawResolutionScaleAlongAxis);

  tex_key_memo_enabled_ = TexKeyMemoEnabled();
  tex_key_memo_verify_enabled_ = [] {
    const char* v = MetalDebugEnv("TEX_KEY_MEMO_VERIFY");
    return v && v[0] == '1';
  }();
  texture_find_memo_enabled_ = TextureFindMemoEnabled();
  if (texture_find_memo_enabled_) {
    texture_find_memo_.reset(
        new TextureFindMemoEntry[size_t(1) << kTextureFindMemoSizeLog2]);
  }
  if (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) {
    if (tex_key_memo_enabled_) {
      host_key_memo_.reset(
          new HostKeyMemoEntry[size_t(1) << kHostKeyMemoSizeLog2]);
    }
    constexpr uint32_t kScaledResolvePageDwordCount =
        SharedMemory::kBufferSize / 4096 / 32;
    scaled_resolve_pages_ =
        std::unique_ptr<uint32_t[]>(new uint32_t[kScaledResolvePageDwordCount]);
    std::memset(scaled_resolve_pages_.get(), 0,
                kScaledResolvePageDwordCount * sizeof(uint32_t));
    std::memset(scaled_resolve_pages_l2_, 0, sizeof(scaled_resolve_pages_l2_));
    scaled_resolve_global_watch_handle_ = shared_memory.RegisterGlobalWatch(
        ScaledResolveGlobalWatchCallbackThunk, this);
  }
}

TextureCache::~TextureCache() {
  DestroyAllTextures(true);

  if (scaled_resolve_global_watch_handle_) {
    shared_memory().UnregisterGlobalWatch(scaled_resolve_global_watch_handle_);
  }
}

bool TextureCache::GetConfigDrawResolutionScale(uint32_t& x_out,
                                                uint32_t& y_out) {
  uint32_t config_x =
      uint32_t(std::max(INT32_C(1), REXCVAR_GET(draw_resolution_scale_x)));
  uint32_t config_y =
      uint32_t(std::max(INT32_C(1), REXCVAR_GET(draw_resolution_scale_y)));

  uint32_t clamped_x = std::min(kMaxDrawResolutionScaleAlongAxis, config_x);
  uint32_t clamped_y = std::min(kMaxDrawResolutionScaleAlongAxis, config_y);
  x_out = clamped_x;
  y_out = clamped_y;
  return clamped_x == config_x && clamped_y == config_y;
}

bool TextureCache::ClampDrawResolutionScaleToMaxSupported(
    uint32_t& scale_x, uint32_t& scale_y, bool sparse_bind_supported,
    uint32_t virtual_address_bits_per_resource) {
  // Without sparse/tiled resource support, resolution scaling is not possible
  // because the scaled address space exceeds what simple buffers can handle.
  if (!sparse_bind_supported) {
    bool was_clamped = scale_x > 1 || scale_y > 1;
    scale_x = 1;
    scale_y = 1;
    return !was_clamped;
  }

  // With sparse binding, limit based on virtual address space if specified.
  bool was_clamped = false;
  if (virtual_address_bits_per_resource > 0) {
    while (scale_x > 1 || scale_y > 1) {
      uint64_t highest_scaled_address =
          uint64_t(SharedMemory::kBufferSize) * (scale_x * scale_y) - 1;
      if (uint32_t(64) - rex::lzcnt(highest_scaled_address) <=
          virtual_address_bits_per_resource) {
        break;
      }
      // When reducing from a square size, prefer decreasing the horizontal
      // resolution as vertical resolution difference is visible more clearly in
      // perspective.
      was_clamped = true;
      if (scale_x >= scale_y) {
        --scale_x;
      } else {
        --scale_y;
      }
    }
  }

  return !was_clamped;
}

void TextureCache::ClearCache() {
  for (uint64_t& gen : fetch_slot_generation_) {
    ++gen;
  }
  DestroyAllTextures();
}

void TextureCache::CompletedSubmissionUpdated(
    uint64_t completed_submission_index) {
  // If memory usage is too high, destroy unused textures.
  uint64_t current_time = rex::chrono::Clock::QueryHostUptimeMillis();
  // texture_cache_memory_limit_render_to_texture is assumed to be included in
  // texture_cache_memory_limit_soft and texture_cache_memory_limit_hard, at 1x,
  // so subtracting 1 from the scale.
  uint32_t limit_scaled_resolve_add_mb =
      REXCVAR_GET(texture_cache_memory_limit_render_to_texture) *
      (draw_resolution_scale_x() * draw_resolution_scale_y() - 1);
  uint32_t limit_soft_mb =
      REXCVAR_GET(texture_cache_memory_limit_soft) + limit_scaled_resolve_add_mb;
  uint32_t limit_hard_mb =
      REXCVAR_GET(texture_cache_memory_limit_hard) + limit_scaled_resolve_add_mb;
  uint32_t limit_soft_lifetime =
      REXCVAR_GET(texture_cache_memory_limit_soft_lifetime) * 1000;
  bool destroyed_any = false;
  while (texture_used_first_ != nullptr) {
    uint64_t total_host_memory_usage_mb =
        (textures_total_host_memory_usage_ + ((UINT32_C(1) << 20) - 1)) >> 20;
    bool limit_hard_exceeded = total_host_memory_usage_mb > limit_hard_mb;
    if (total_host_memory_usage_mb <= limit_soft_mb && !limit_hard_exceeded) {
      break;
    }
    Texture* texture = texture_used_first_;
    if (texture->last_usage_submission_index() > completed_submission_index) {
      break;
    }
    if (!limit_hard_exceeded &&
        (texture->last_usage_time() + limit_soft_lifetime) > current_time) {
      break;
    }
    if (!destroyed_any) {
      destroyed_any = true;
      // The texture being destroyed might have been bound in the previous
      // submissions, and nothing has overwritten the binding yet, so completion
      // of the submission where the texture was last actually used on the GPU
      // doesn't imply that it's not bound currently. Reset bindings if
      // any texture has been destroyed.
      ResetTextureBindings();
    }
    // Remove the texture from the map and destroy it via its unique_ptr.
    auto found_texture_it = textures_.find(texture->key());
    assert_true(found_texture_it != textures_.end());
    if (found_texture_it != textures_.end()) {
      assert_true(found_texture_it->second.get() == texture);
      textures_.erase(found_texture_it);
      ++textures_generation_;
      BumpLoadCheckEpoch();  // [draw-prep-lite2] find memo invalid
      // `texture` is invalid now.
    }
  }
  if (destroyed_any) {
    COUNT_profile_set("gpu/texture_cache/textures", textures_.size());
  }
}

void TextureCache::BeginSubmission(uint64_t new_submission_index) {
  assert_true(new_submission_index > current_submission_index_);
  current_submission_index_ = new_submission_index;
  current_submission_time_ = rex::chrono::Clock::QueryHostUptimeMillis();
}

void TextureCache::BeginFrame() {
  // In case there was a failure to create something in the previous frame, make
  // sure bindings are reset so a new attempt will surely be made if the texture
  // is requested again.
  ResetTextureBindings();
}

void TextureCache::MarkRangeAsResolved(uint32_t start_unscaled,
                                       uint32_t length_unscaled) {
  if (length_unscaled == 0) {
    return;
  }
  start_unscaled &= 0x1FFFFFFF;
  length_unscaled = std::min(length_unscaled, 0x20000000 - start_unscaled);

  if (IsDrawResolutionScaled()) {
    uint32_t page_first = start_unscaled >> 12;
    uint32_t page_last = (start_unscaled + length_unscaled - 1) >> 12;
    uint32_t block_first = page_first >> 5;
    uint32_t block_last = page_last >> 5;
    auto global_lock = global_critical_region_.Acquire();
    bool changed = false;
    for (uint32_t i = block_first; i <= block_last; ++i) {
      uint32_t add_bits = UINT32_MAX;
      if (i == block_first) {
        add_bits &= ~((UINT32_C(1) << (page_first & 31)) - 1);
      }
      if (i == block_last && (page_last & 31) != 31) {
        add_bits &= (UINT32_C(1) << ((page_last & 31) + 1)) - 1;
      }
      changed |= (scaled_resolve_pages_[i] & add_bits) != add_bits;
      scaled_resolve_pages_[i] |= add_bits;
      scaled_resolve_pages_l2_[i >> 6] |= UINT64_C(1) << (i & 63);
    }
    if (changed) {
      // [tex-key-memo] after the bits, under the lock.
      scaled_resolve_generation_.fetch_add(1, std::memory_order_release);
    }
  }

  // Invalidate textures. Toggling individual textures between scaled and
  // unscaled also relies on invalidation through shared memory.
  shared_memory().RangeWrittenByGpu(start_unscaled, length_unscaled);
}

void TextureCache::MarkRangeAsResolvedUnscaled(uint32_t start_unscaled,
                                               uint32_t length_unscaled) {
  if (length_unscaled == 0) {
    return;
  }
  start_unscaled &= 0x1FFFFFFF;
  length_unscaled = std::min(length_unscaled, 0x20000000 - start_unscaled);
  if (IsDrawResolutionScaled()) {
    uint32_t page_first = start_unscaled >> 12;
    uint32_t page_last = (start_unscaled + length_unscaled - 1) >> 12;
    auto global_lock = global_critical_region_.Acquire();
    bool changed = false;
    for (uint32_t page = page_first; page <= page_last; ++page) {
      uint32_t block = page >> 5;
      changed |= (scaled_resolve_pages_[block] >> (page & 31)) & 1;
      scaled_resolve_pages_[block] &= ~(UINT32_C(1) << (page & 31));
      if (!scaled_resolve_pages_[block]) {
        scaled_resolve_pages_l2_[block >> 6] &= ~(UINT64_C(1) << (block & 63));
      }
    }
    if (changed) {
      // [tex-key-memo] after the bits, under the lock.
      scaled_resolve_generation_.fetch_add(1, std::memory_order_release);
    }
  }
  // Invalidate textures (scaled ones over this range are re-created
  // unscaled, since the range is no longer marked as scaled).
  shared_memory().RangeWrittenByGpu(start_unscaled, length_unscaled);
}

uint32_t TextureCache::GuestToHostSwizzle(uint32_t guest_swizzle,
                                          uint32_t host_format_swizzle) {
  uint32_t host_swizzle = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    uint32_t guest_swizzle_component = (guest_swizzle >> (3 * i)) & 0b111;
    uint32_t host_swizzle_component;
    if (guest_swizzle_component >= xenos::XE_GPU_TEXTURE_SWIZZLE_0) {
      // Get rid of 6 and 7 values (to prevent host GPU errors if the game has
      // something broken) the simple way - by changing them to 4 (0) and 5 (1).
      host_swizzle_component = guest_swizzle_component & 0b101;
    } else {
      host_swizzle_component =
          (host_format_swizzle >> (3 * guest_swizzle_component)) & 0b111;
    }
    host_swizzle |= host_swizzle_component << (3 * i);
  }
  return host_swizzle;
}

void TextureCache::RequestTextures(uint32_t used_texture_mask) {
  RequestTextures(used_texture_mask, true);
}

void TextureCache::RequestTextures(uint32_t used_texture_mask, bool load_data) {
  const auto& regs = register_file();

  // Only scan used bindings when a texture actually became outdated (or was
  // left pending from a prior load-deferred / load_data=false request).
  if (texture_became_outdated_.load(std::memory_order_relaxed) &&
      texture_became_outdated_.exchange(false, std::memory_order_acquire)) {
    texture_bindings_outdated_check_ = UINT32_MAX;
  }
  const uint32_t outdated_check =
      used_texture_mask & texture_bindings_outdated_check_;
  texture_bindings_outdated_check_ &= ~used_texture_mask;
  if (outdated_check) {
    InvalidateUsedOutdatedBindings(outdated_check);
  }

  // Update the texture keys and the textures.
  uint32_t bindings_changed = 0;
  uint32_t pending_load_slots = 0;
  uint32_t textures_remaining = used_texture_mask & ~texture_bindings_in_sync_;
  const uint64_t scaled_resolve_gen =
      IsDrawResolutionScaled()
          ? scaled_resolve_generation_.load(std::memory_order_acquire)
          : 0;

  Texture* textures_to_load[64];  // max bits = 32, can be unsigned + signed
                                  // means max array size = 64
  uint32_t num_textures_to_load = 0;
  while (textures_remaining) {
    const uint32_t index = uint32_t(__builtin_ctz(textures_remaining));
    uint32_t index_bit = UINT32_C(1) << index;
    textures_remaining &= textures_remaining - 1;
    TextureBinding& binding = texture_bindings_[index];
    xenos::xe_gpu_texture_fetch_t fetch = regs.GetTextureFetch(index);
    TextureKey old_key = binding.key;
    uint8_t old_swizzled_signs = binding.swizzled_signs;
    Texture* old_texture = binding.texture;
    Texture* old_texture_signed = binding.texture_signed;
    const bool binding_was_outdated =
        (outdated_check & index_bit) && IsBindingOutdatedForUse(binding);
    const PreResolvedSlot& pre = pre_resolved_slots_[index];
    const bool pre_hit =
        pre.slot_gen == fetch_slot_generation_[index] &&
        pre.textures_gen == textures_generation_ &&
        (!IsDrawResolutionScaled() ||
         pre.scaled_resolve_gen == scaled_resolve_gen);
    if (pre_hit) {
      binding.key = pre.key;
      binding.swizzled_signs = pre.swizzled_signs;
    } else {
      BindingInfoFromFetchConstantMemo(index, fetch, binding.key,
                                       &binding.swizzled_signs);
    }
    texture_bindings_in_sync_ |= index_bit;
    if (!binding.key.is_valid) {
      if (old_key.is_valid) {
        bindings_changed |= index_bit;
      }
      binding.Reset();
      continue;
    }
    uint32_t old_host_swizzle = binding.host_swizzle;
    binding.host_swizzle =
        GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(binding.key));

    // Check if need to load the unsigned and the signed versions of the texture
    // (if the format is emulated with different host bit representations for
    // signed and unsigned - otherwise only the unsigned one is loaded).
    bool key_changed = binding.key != old_key;
    bool any_sign_was_not_signed =
        texture_util::IsAnySignNotSigned(old_swizzled_signs);
    bool any_sign_was_signed =
        texture_util::IsAnySignSigned(old_swizzled_signs);
    bool any_sign_is_not_signed =
        texture_util::IsAnySignNotSigned(binding.swizzled_signs);
    bool any_sign_is_signed =
        texture_util::IsAnySignSigned(binding.swizzled_signs);
    if (key_changed || binding.host_swizzle != old_host_swizzle ||
        any_sign_is_not_signed != any_sign_was_not_signed ||
        any_sign_is_signed != any_sign_was_signed) {
      bindings_changed |= index_bit;
    }
    const bool find_textures = key_changed || binding_was_outdated;
    bool load_unsigned_data = false, load_signed_data = false;
    const bool separate_signed =
        pre_hit ? pre.separate_signed
                : IsSignedVersionSeparateForFormatFast(binding.key);
    if (separate_signed) {
      // Can reuse previously loaded unsigned/signed versions if the key is the
      // same and the texture was previously bound as unsigned/signed
      // respectively (checking the previous values of signedness rather than
      // binding.texture != nullptr and binding.texture_signed != nullptr also
      // prevents repeated attempts to load the texture if it has failed to
      // load).
      if (any_sign_is_not_signed) {
        if (find_textures || !any_sign_was_not_signed) {
          binding.texture = (pre_hit && pre.texture)
                                ? pre.texture
                                : FindOrCreateTexture(binding.key);
          load_unsigned_data = true;
        }
      } else {
        binding.texture = nullptr;
      }
      if (any_sign_is_signed) {
        if (find_textures || !any_sign_was_signed) {
          if (pre_hit && pre.texture_signed) {
            binding.texture_signed = pre.texture_signed;
          } else {
            TextureKey signed_key = binding.key;
            signed_key.signed_separate = 1;
            binding.texture_signed = FindOrCreateTexture(signed_key);
          }
          load_signed_data = true;
        }
      } else {
        binding.texture_signed = nullptr;
      }
    } else {
      // Same resource for both unsigned and signed, but descriptor formats may
      // be different.
      if (find_textures) {
        binding.texture = (pre_hit && pre.texture)
                              ? pre.texture
                              : FindOrCreateTexture(binding.key);
        load_unsigned_data = true;
      }
      binding.texture_signed = nullptr;
    }
    if (binding.texture != old_texture ||
        binding.texture_signed != old_texture_signed) {
      bindings_changed |= index_bit;
    }
    if (load_unsigned_data && binding.texture != nullptr) {
      textures_to_load[num_textures_to_load++] = binding.texture;
      pending_load_slots |= index_bit;
    }
    if (load_signed_data && binding.texture_signed != nullptr) {
      textures_to_load[num_textures_to_load++] = binding.texture_signed;
      pending_load_slots |= index_bit;
    }
  }

  if (load_data && request_defer_after_epoch_ && num_textures_to_load) {
    // [load-check-exact] keep only loads the "no load" check should have seen.
    bool any_outdated = false;
    for (uint32_t i = 0; i < num_textures_to_load; ++i) {
      any_outdated = any_outdated ||
                     textures_to_load[i]->base_outdated_lockless() ||
                     textures_to_load[i]->mips_outdated_lockless();
    }
    uint32_t kept = 0;
    request_deferred_count_ = 0;
    if (any_outdated) {
      // Under the lock: the watch callback sets the flag and the epoch together.
      auto global_lock = global_critical_region_.Acquire();
      for (uint32_t i = 0; i < num_textures_to_load; ++i) {
        Texture* texture = textures_to_load[i];
        if (!texture->base_outdated(global_lock) &&
            !texture->mips_outdated(global_lock)) {
          continue;  // LoadTexturesData would skip it too.
        }
        if (texture->cpu_invalidated_epoch(global_lock) >
            request_defer_after_epoch_) {
          ++request_deferred_loads_;
          request_deferred_textures_[request_deferred_count_++] = texture;
          continue;
        }
        ++request_gap_loads_;
        textures_to_load[kept++] = texture;
      }
    }
    num_textures_to_load = kept;
  }
  if (load_data) {
    LoadTexturesData(textures_to_load, num_textures_to_load);
  }
  if (pending_load_slots) {
    if (!load_data) {
      // Queued draws materialize later; keep these slots checked until loaded.
      texture_bindings_outdated_check_ |= pending_load_slots;
    } else {
      uint32_t check_remaining = pending_load_slots;
      uint32_t slot = 0;
      while (rex::bit_scan_forward(check_remaining, &slot)) {
        const uint32_t slot_bit = UINT32_C(1) << slot;
        check_remaining = rex::clear_lowest_bit(check_remaining);
        if (IsBindingOutdatedForUse(texture_bindings_[slot])) {
          texture_bindings_outdated_check_ |= slot_bit;
        }
      }
    }
  }

  if (bindings_changed) {
    UpdateTextureBindingsImpl(bindings_changed);
  }
}

bool TextureCache::AnyUsedTextureRequestWorkPending(
    uint32_t used_texture_mask) const {
  return GetUsedTextureRequestWorkMask(used_texture_mask) != 0;
}

bool TextureCache::MayRequestTexturesLoadData(
    uint32_t used_texture_mask) const {
  uint32_t work_mask = GetUsedTextureRequestWorkMask(used_texture_mask);
  if (!work_mask) {
    return false;
  }

  const auto& regs = register_file();
  const uint64_t scaled_resolve_gen =
      IsDrawResolutionScaled()
          ? scaled_resolve_generation_.load(std::memory_order_acquire)
          : 0;
  auto is_texture_outdated = [](const Texture* texture) {
    return texture && (texture->base_outdated_lockless() ||
                       texture->mips_outdated_lockless());
  };
  auto find_host_texture = [this](TextureKey key) -> Texture* {
    key = GetHostTextureKey(key);
    if (texture_find_memo_enabled_) {
      // [draw-prep-lite2]
      return FindTextureMemo(key);
    }
    auto texture_it = textures_.find(key);
    return texture_it != textures_.end() ? texture_it->second.get() : nullptr;
  };

  uint32_t remaining_bits = work_mask;
  while (remaining_bits) {
    const uint32_t index = uint32_t(__builtin_ctz(remaining_bits));
    const uint32_t index_bit = UINT32_C(1) << index;
    remaining_bits &= remaining_bits - 1;

    const TextureBinding& binding = texture_bindings_[index];
    const TextureKey old_key = binding.key;
    const uint8_t old_swizzled_signs = binding.swizzled_signs;

    TextureKey new_key;
    uint8_t new_swizzled_signs = kSwizzledSignsUnsigned;
    const bool was_in_sync = (texture_bindings_in_sync_ & index_bit) != 0;
    if (was_in_sync) {
      new_key = old_key;
      new_swizzled_signs = old_swizzled_signs;
    } else {
      BindingInfoFromFetchConstantMemo(index, regs.GetTextureFetch(index),
                                       new_key, &new_swizzled_signs);
    }
    if (!new_key.is_valid) {
      continue;
    }

    const bool key_changed = new_key != old_key;
    const bool any_sign_was_not_signed =
        texture_util::IsAnySignNotSigned(old_swizzled_signs);
    const bool any_sign_was_signed =
        texture_util::IsAnySignSigned(old_swizzled_signs);
    const bool any_sign_is_not_signed =
        texture_util::IsAnySignNotSigned(new_swizzled_signs);
    const bool any_sign_is_signed =
        texture_util::IsAnySignSigned(new_swizzled_signs);

    const bool separate_signed = IsSignedVersionSeparateForFormatFast(new_key);
    if (separate_signed) {
      Texture* resolved_unsigned = nullptr;
      Texture* resolved_signed = nullptr;
      if (any_sign_is_not_signed) {
        if (key_changed || !any_sign_was_not_signed) {
          resolved_unsigned = find_host_texture(new_key);
          if (!resolved_unsigned || is_texture_outdated(resolved_unsigned)) {
            return true;
          }
        } else {
          resolved_unsigned = binding.texture;
          if (is_texture_outdated(resolved_unsigned)) {
            return true;
          }
        }
      }
      if (any_sign_is_signed) {
        if (key_changed || !any_sign_was_signed) {
          TextureKey signed_key = new_key;
          signed_key.signed_separate = 1;
          resolved_signed = find_host_texture(signed_key);
          if (!resolved_signed || is_texture_outdated(resolved_signed)) {
            return true;
          }
        } else {
          resolved_signed = binding.texture_signed;
          if (is_texture_outdated(resolved_signed)) {
            return true;
          }
        }
      }
      if (!was_in_sync) {
        pre_resolved_slots_[index] = {
            fetch_slot_generation_[index],
            textures_generation_,
            scaled_resolve_gen,
            new_key,
            resolved_unsigned,
            resolved_signed,
            new_swizzled_signs,
            true};
      }
    } else {
      Texture* resolved =
          key_changed ? find_host_texture(new_key) : binding.texture;
      if (key_changed ? (!resolved || is_texture_outdated(resolved))
                      : is_texture_outdated(resolved)) {
        return true;
      }
      if (!was_in_sync && resolved) {
        pre_resolved_slots_[index] = {
            fetch_slot_generation_[index],
            textures_generation_,
            scaled_resolve_gen,
            new_key,
            resolved,
            nullptr,
            new_swizzled_signs,
            false};
      }
    }
  }

  return false;
}

uint32_t TextureCache::GetUsedTextureRequestWorkMask(
    uint32_t used_texture_mask) const {
  if (!used_texture_mask) {
    return 0;
  }
  // Any used slot that is out of sync needs work.
  uint32_t work_mask = used_texture_mask & ~texture_bindings_in_sync_;
  // Only scan in-sync slots if a texture became outdated or was flagged to
  // recheck, avoiding per-draw pointer chases into Texture* on clean draws.
  const uint32_t outdated_check =
      texture_became_outdated_.load(std::memory_order_acquire)
          ? used_texture_mask
          : (used_texture_mask & texture_bindings_outdated_check_);
  uint32_t used_in_sync = outdated_check & texture_bindings_in_sync_;
  uint32_t index = 0;
  while (rex::bit_scan_forward(used_in_sync, &index)) {
    uint32_t index_bit = UINT32_C(1) << index;
    used_in_sync = rex::clear_lowest_bit(used_in_sync);
    const TextureBinding& binding = texture_bindings_[index];
    if (IsBindingOutdatedForUse(binding)) {
      work_mask |= index_bit;
    }
  }
  return work_mask;
}

uint32_t TextureCache::GetUsedTextureRangeOverlapMask(
    uint32_t used_texture_mask, uint32_t start, uint32_t length) const {
  if (!used_texture_mask || !length) {
    return 0;
  }
  start &= 0x1FFFFFFF;
  length = std::min(length, 0x20000000 - start);
  if (!length) {
    return 0;
  }
  const uint64_t range_start = start;
  const uint64_t range_end = range_start + length;
  auto overlaps = [&](uint32_t texture_start, uint32_t texture_length) {
    if (!texture_length) {
      return false;
    }
    const uint64_t texture_end = uint64_t(texture_start) + texture_length;
    return uint64_t(texture_start) < range_end && texture_end > range_start;
  };
  const auto& regs = register_file();
  uint32_t overlap_mask = 0;
  uint32_t remaining_bits = used_texture_mask;
  uint32_t index = 0;
  while (rex::bit_scan_forward(remaining_bits, &index)) {
    const uint32_t index_bit = UINT32_C(1) << index;
    remaining_bits = rex::clear_lowest_bit(remaining_bits);
    TextureKey key;
    texture_util::TextureGuestLayout computed_layout;
    const texture_util::TextureGuestLayout* layout = nullptr;
    const TextureBinding& binding = texture_bindings_[index];
    if ((texture_bindings_in_sync_ & index_bit) && binding.key.is_valid) {
      key = binding.key;
      const Texture* texture =
          binding.texture ? binding.texture : binding.texture_signed;
      if (texture) {
        layout = &texture->guest_layout();
      }
    } else {
      uint8_t swizzled_signs = 0;
      BindingInfoFromFetchConstant(regs.GetTextureFetch(index), key,
                                   &swizzled_signs);
    }
    if (!key.is_valid) {
      continue;
    }
    if (!layout) {
      computed_layout = key.GetGuestLayout();
      layout = &computed_layout;
    }
    if (key.base_page &&
        overlaps(
            key.base_page << 12,
            rex::align(layout->base.level_data_extent_bytes, UINT32_C(16)))) {
      overlap_mask |= index_bit;
      continue;
    }
    if (key.mip_page &&
        overlaps(key.mip_page << 12,
                 rex::align(layout->mips_total_extent_bytes, UINT32_C(16)))) {
      overlap_mask |= index_bit;
    }
  }
  return overlap_mask;
}

bool TextureCache::IsBindingOutdatedForUse(
    const TextureBinding& binding) const {
  if (!binding.key.is_valid) {
    return false;
  }
  bool needs_texture = true;
  bool needs_texture_signed = false;
  if (IsSignedVersionSeparateForFormatFast(binding.key)) {
    needs_texture = texture_util::IsAnySignNotSigned(binding.swizzled_signs);
    needs_texture_signed = texture_util::IsAnySignSigned(binding.swizzled_signs);
  }
  auto is_texture_outdated = [](const Texture* texture) {
    return texture == nullptr || texture->base_outdated_lockless() ||
           texture->mips_outdated_lockless();
  };
  return (needs_texture && is_texture_outdated(binding.texture)) ||
         (needs_texture_signed && is_texture_outdated(binding.texture_signed));
}

// Clears the in-sync bit for used slots whose backing texture data is stale so
// the main RequestTextures loop reprocesses them (re-binding the same Texture*
// with fresh data uploaded via LoadTexturesData). Only used-and-outdated slots
// are touched; non-used and clean slots keep their cached state.
void TextureCache::InvalidateUsedOutdatedBindings(uint32_t used_texture_mask) {
  uint32_t used_in_sync = used_texture_mask & texture_bindings_in_sync_;
  uint32_t index = 0;
  while (rex::bit_scan_forward(used_in_sync, &index)) {
    uint32_t index_bit = UINT32_C(1) << index;
    used_in_sync = rex::clear_lowest_bit(used_in_sync);
    const TextureBinding& binding = texture_bindings_[index];
    if (IsBindingOutdatedForUse(binding)) {
      texture_bindings_in_sync_ &= ~index_bit;
    }
  }
}

const char* TextureCache::TextureKey::GetLogDimensionName(
    xenos::DataDimension dimension) {
  switch (dimension) {
    case xenos::DataDimension::k1D:
      return "1D";
    case xenos::DataDimension::k2DOrStacked:
      return "2D";
    case xenos::DataDimension::k3D:
      return "3D";
    case xenos::DataDimension::kCube:
      return "cube";
    default:
      assert_unhandled_case(dimension);
      return "unknown";
  }
}

void TextureCache::TextureKey::LogAction(const char* action) const {
  XELOGGPU(
      "{} {} {}{}x{}x{} {} {} texture with {} {}packed mip level{}, "
      "base at 0x{:08X} (pitch {}), mips at 0x{:08X}",
      action, tiled ? "tiled" : "linear", scaled_resolve ? "scaled " : "",
      GetWidth(), GetHeight(), GetDepthOrArraySize(), GetLogDimensionName(),
      FormatInfo::Get(format)->name, mip_max_level + 1, packed_mips ? "" : "un",
      mip_max_level != 0 ? "s" : "", base_page << 12, pitch << 5,
      mip_page << 12);
}

void TextureCache::Texture::LogAction(const char* action) const {
  XELOGGPU(
      "{} {} {}{}x{}x{} {} {} texture with {} {}packed mip level{}, "
      "base at 0x{:08X} (pitch {}, size 0x{:08X}), mips at 0x{:08X} (size "
      "0x{:08X})",
      action, key_.tiled ? "tiled" : "linear",
      key_.scaled_resolve ? "scaled " : "", key_.GetWidth(), key_.GetHeight(),
      key_.GetDepthOrArraySize(), key_.GetLogDimensionName(),
      FormatInfo::Get(key_.format)->name, key_.mip_max_level + 1,
      key_.packed_mips ? "" : "un", key_.mip_max_level != 0 ? "s" : "",
      key_.base_page << 12, key_.pitch << 5, GetGuestBaseSize(),
      key_.mip_page << 12, GetGuestMipsSize());
}

// The texture must be in the recent usage list. Place it in front now because
// after creation, the texture will likely be used immediately, and it should
// not be destroyed immediately after creation if dropping of old textures is
// performed somehow. The list is maintained by the Texture, not the
// TextureCache itself (unlike the `textures_` container).
TextureCache::Texture::Texture(TextureCache& texture_cache,
                               const TextureKey& key, bool track_usage)
    : texture_cache_(texture_cache),
      key_(key),
      guest_layout_(key.GetGuestLayout()),
      last_usage_submission_index_(texture_cache.current_submission_index_),
      last_usage_time_(texture_cache.current_submission_time_),
      used_previous_(track_usage ? texture_cache.texture_used_last_ : nullptr),
      used_next_(nullptr),
      in_usage_list_(track_usage) {
  if (track_usage) {
    if (texture_cache.texture_used_last_) {
      texture_cache.texture_used_last_->used_next_ = this;
    } else {
      texture_cache.texture_used_first_ = this;
    }
    texture_cache.texture_used_last_ = this;
  }

  // Never try to upload data that doesn't exist.
  base_outdated_ = guest_layout().base.level_data_extent_bytes != 0;
  mips_outdated_ = guest_layout().mips_total_extent_bytes != 0;
}

TextureCache::Texture::~Texture() {
  if (mips_watch_handle_) {
    texture_cache().shared_memory().UnwatchMemoryRange(mips_watch_handle_);
  }
  if (base_watch_handle_) {
    texture_cache().shared_memory().UnwatchMemoryRange(base_watch_handle_);
  }

  // Only remove from usage list if we were added to it (track_usage=true).
  if (in_usage_list_) {
    if (used_previous_) {
      used_previous_->used_next_ = used_next_;
    } else {
      texture_cache_.texture_used_first_ = used_next_;
    }
    if (used_next_) {
      used_next_->used_previous_ = used_previous_;
    } else {
      texture_cache_.texture_used_last_ = used_previous_;
    }
  }

  texture_cache_.UpdateTexturesTotalHostMemoryUsage(0, host_memory_usage_);
}

void TextureCache::Texture::MakeUpToDateAndWatch(
    const global_unique_lock_type& global_lock) {
  MakeLoadedDataUpToDateAndWatch(global_lock, true, true);
}

void TextureCache::Texture::MakeLoadedDataUpToDateAndWatch(
    const global_unique_lock_type& global_lock, bool loaded_base,
    bool loaded_mips) {
  SharedMemory& shared_memory = texture_cache().shared_memory();
  if (loaded_base && base_outdated_ &&
      texture_cache().LoadedRangeStillCurrent(*this, false)) {
    assert_not_zero(GetGuestBaseSize());
    base_outdated_ = false;
    base_watch_handle_ = shared_memory.WatchMemoryRange(
        key().base_page << 12, GetGuestBaseSize(), TextureCache::WatchCallback,
        this, nullptr, 0);
    shared_memory.WatchRangeForCpuWrites(key().base_page << 12,
                                         GetGuestBaseSize());
  }
  if (loaded_mips && mips_outdated_ &&
      texture_cache().LoadedRangeStillCurrent(*this, true)) {
    assert_not_zero(GetGuestMipsSize());
    mips_outdated_ = false;
    mips_watch_handle_ = shared_memory.WatchMemoryRange(
        key().mip_page << 12, GetGuestMipsSize(), TextureCache::WatchCallback,
        this, nullptr, 1);
    shared_memory.WatchRangeForCpuWrites(key().mip_page << 12,
                                         GetGuestMipsSize());
  }
}

void TextureCache::Texture::MarkAsUsed() {
  // Textures not in usage tracking (track_usage=false) should not be linked.
  if (!in_usage_list_) {
    return;
  }
  assert_true(last_usage_submission_index_ <=
              texture_cache_.current_submission_index_);
  // This is called very frequently, don't relink unless needed for caching.
  if (last_usage_submission_index_ >=
      texture_cache_.current_submission_index_) {
    return;
  }
  last_usage_submission_index_ = texture_cache_.current_submission_index_;
  last_usage_time_ = texture_cache_.current_submission_time_;
  if (used_next_ == nullptr) {
    // Already the most recently used.
    return;
  }
  if (used_previous_ != nullptr) {
    used_previous_->used_next_ = used_next_;
  } else {
    texture_cache_.texture_used_first_ = used_next_;
  }
  used_next_->used_previous_ = used_previous_;
  used_previous_ = texture_cache_.texture_used_last_;
  used_next_ = nullptr;
  texture_cache_.texture_used_last_->used_next_ = this;
  texture_cache_.texture_used_last_ = this;
}

void TextureCache::Texture::WatchCallback(
    [[maybe_unused]] const global_unique_lock_type& global_lock, bool is_mip) {
  if (is_mip) {
    assert_not_zero(GetGuestMipsSize());
    mips_outdated_ = true;
    mips_watch_handle_ = nullptr;
  } else {
    assert_not_zero(GetGuestBaseSize());
    base_outdated_ = true;
    base_watch_handle_ = nullptr;
  }
}

void TextureCache::WatchCallback(const global_unique_lock_type& global_lock,
                                 void* context, void* data, uint64_t argument,
                                 bool invalidated_by_gpu) {
  Texture& texture = *static_cast<Texture*>(context);
  texture.WatchCallback(global_lock, argument != 0);
  texture.texture_cache().texture_became_outdated_.store(
      true, std::memory_order_release);
  // [draw-prep-lite2] epoch bump; [load-check-exact] remember it for CPU writes.
  const uint64_t epoch =
      texture.texture_cache().load_check_epoch_.fetch_add(
          1, std::memory_order_release) +
      1;
  texture.set_cpu_invalidated_epoch(global_lock, invalidated_by_gpu ? 0 : epoch);
}

void TextureCache::DestroyAllTextures(bool from_destructor) {
  ResetTextureBindings(from_destructor);
  textures_.clear();
  ++textures_generation_;
  BumpLoadCheckEpoch();  // [draw-prep-lite2] find memo invalid
  COUNT_profile_set("gpu/texture_cache/textures", 0);
}

bool TextureCache::DestroyOldestTextureIfUnused(
    uint64_t completed_submission_index) {
  Texture* texture = texture_used_first_;
  if (!texture ||
      texture->last_usage_submission_index() > completed_submission_index) {
    return false;
  }
  ResetTextureBindings();
  auto found_texture_it = textures_.find(texture->key());
  assert_true(found_texture_it != textures_.end());
  if (found_texture_it == textures_.end()) {
    return false;
  }
  assert_true(found_texture_it->second.get() == texture);
  textures_.erase(found_texture_it);
  ++textures_generation_;
  BumpLoadCheckEpoch();  // [draw-prep-lite2] find memo invalid
  COUNT_profile_set("gpu/texture_cache/textures", textures_.size());
  return true;
}

size_t TextureCache::DestroyUnusedTexturesOlderThan(
    uint64_t completed_submission_index, uint64_t min_idle_ms) {
  const uint64_t current_time = rex::chrono::Clock::QueryHostUptimeMillis();
  size_t reclaimed_bytes = 0;
  bool destroyed_any = false;
  while (texture_used_first_ != nullptr) {
    Texture* texture = texture_used_first_;
    if (texture->last_usage_submission_index() > completed_submission_index) {
      break;
    }
    if (min_idle_ms > 0 &&
        (texture->last_usage_time() + min_idle_ms) > current_time) {
      break;
    }
    if (!destroyed_any) {
      destroyed_any = true;
      ResetTextureBindings();
    }
    const size_t texture_bytes = static_cast<size_t>(texture->GetHostMemoryUsage());
    auto found_texture_it = textures_.find(texture->key());
    assert_true(found_texture_it != textures_.end());
    if (found_texture_it == textures_.end()) {
      break;
    }
    assert_true(found_texture_it->second.get() == texture);
    textures_.erase(found_texture_it);
    ++textures_generation_;
    BumpLoadCheckEpoch();
    reclaimed_bytes += texture_bytes;
  }
  if (destroyed_any) {
    COUNT_profile_set("gpu/texture_cache/textures", textures_.size());
  }
  return reclaimed_bytes;
}

namespace {
bool TexKeyMemoVerifyEnabled() {
  // getenv-ok: read once.
  static const bool enabled = [] {
    const char* v = MetalDebugEnv("TEX_KEY_MEMO_VERIFY");
    return v && v[0] == '1';
  }();
  return enabled;
}
}  // namespace

namespace {
// [tex-key-memo] one log line every 2^20 memo lookups (hit rates, verify).
[[gnu::noinline]] void TexKeyMemoLog(const TextureCache::TexKeyMemoStats& st) {
  REXLOG_INFO(
      "[tex-key-memo] host {} hits / {} misses, fetch {} hits / {} misses, "
      "find {} hits / {} misses, verify mismatches host {} fetch {} find {}",
      st.host_hits, st.host_misses, st.fetch_hits, st.fetch_misses,
      st.find_hits, st.find_misses, st.host_verify_mismatches,
      st.fetch_verify_mismatches, st.find_verify_mismatches);
}
}  // namespace

bool TextureCache::TexKeyMemoEnabled() {
  // getenv-ok: read once.
  static const bool enabled = [] {
    const char* v = MetalDebugEnv("TEX_KEY_MEMO");
    const bool on = !(v && v[0] == '0');
    REXLOG_INFO("[tex-key-memo] {} (REX_METAL_TEX_KEY_MEMO={}){}",
                on ? "on" : "off", v ? v : "unset",
                TexKeyMemoVerifyEnabled() ? ", verify on" : "");
    return on;
  }();
  return enabled;
}

void TextureCache::BindingInfoFromFetchConstantMemo(
    uint32_t fetch_constant_index, const xenos::xe_gpu_texture_fetch_t& fetch,
    TextureKey& key_out, uint8_t* swizzled_signs_out) const {
  static_assert(sizeof(fetch) == sizeof(uint64_t) * 3);
  if (!tex_key_memo_enabled_) {
    BindingInfoFromFetchConstant(fetch, key_out, swizzled_signs_out);
    return;
  }

  // L1-hot per-slot fast path: when fetch_slot_generation_ matches, the
  // register slot has not been written since we decoded it (1 integer compare,
  // avoiding 24-byte load/compare and hashing).
  FetchDecodeMemoEntry* slot_entry =
      fetch_constant_index < slot_fetch_decode_cache_.size()
          ? &slot_fetch_decode_cache_[fetch_constant_index]
          : nullptr;
  const uint64_t slot_gen =
      slot_entry ? fetch_slot_generation_[fetch_constant_index] : 0;
  if (slot_entry && slot_entry->valid && slot_entry->slot_gen == slot_gen) {
    ++tex_key_memo_stats_.fetch_hits;
    if (tex_key_memo_verify_enabled_) [[unlikely]] {
      TextureKey ref_key;
      uint8_t ref_signs = kSwizzledSignsUnsigned;
      BindingInfoFromFetchConstant(fetch, ref_key, &ref_signs);
      if (ref_key != slot_entry->key ||
          ref_signs != slot_entry->swizzled_signs) {
        if (++tex_key_memo_stats_.fetch_verify_mismatches <= 16) {
          REXLOG_WARN("[tex-key-memo] verify: fetch decode mismatch, slot {}",
                      fetch_constant_index);
        }
      }
    }
    key_out = slot_entry->key;
    if (swizzled_signs_out) {
      *swizzled_signs_out = slot_entry->swizzled_signs;
    }
    return;
  }

  uint64_t words[3];
  std::memcpy(words, &fetch, sizeof(words));
  uint64_t h = words[0] * UINT64_C(0x9E3779B97F4A7C15);
  h = (h ^ words[1]) * UINT64_C(0xBF58476D1CE4E5B9);
  h = (h ^ words[2]) * UINT64_C(0x94D049BB133111EB);
  FetchDecodeMemoEntry& entry =
      fetch_decode_memo_[h >> (64 - kFetchDecodeMemoSizeLog2)];
  if (entry.valid &&
      ((entry.words[0] ^ words[0]) | (entry.words[1] ^ words[1]) |
       (entry.words[2] ^ words[2])) == 0) {
    ++tex_key_memo_stats_.fetch_hits;
    if (tex_key_memo_verify_enabled_) [[unlikely]] {
      TextureKey ref_key;
      uint8_t ref_signs = kSwizzledSignsUnsigned;
      BindingInfoFromFetchConstant(fetch, ref_key, &ref_signs);
      if (ref_key != entry.key || ref_signs != entry.swizzled_signs) {
        if (++tex_key_memo_stats_.fetch_verify_mismatches <= 16) {
          REXLOG_WARN("[tex-key-memo] verify: fetch decode mismatch, slot {}",
                      fetch_constant_index);
        }
      }
    }
    if (slot_entry) {
      slot_entry->words[0] = entry.words[0];
      slot_entry->words[1] = entry.words[1];
      slot_entry->words[2] = entry.words[2];
      slot_entry->slot_gen = slot_gen;
      slot_entry->key = entry.key;
      slot_entry->swizzled_signs = entry.swizzled_signs;
      slot_entry->valid = true;
    }
    key_out = entry.key;
    if (swizzled_signs_out) {
      *swizzled_signs_out = entry.swizzled_signs;
    }
    return;
  }
  ++tex_key_memo_stats_.fetch_misses;
  if ((++tex_key_memo_log_counter_ & ((UINT32_C(1) << 16) - 1)) == 0)
      [[unlikely]] {
    TexKeyMemoLog(tex_key_memo_stats_);
  }
  uint8_t signs = kSwizzledSignsUnsigned;
  BindingInfoFromFetchConstant(fetch, key_out, &signs);
  if (swizzled_signs_out) {
    *swizzled_signs_out = signs;
  }
  // Only valid results: the invalid paths log, and must keep doing so.
  entry.valid = key_out.is_valid != 0;
  if (entry.valid) {
    entry.words[0] = words[0];
    entry.words[1] = words[1];
    entry.words[2] = words[2];
    entry.slot_gen = 0;
    entry.key = key_out;
    entry.swizzled_signs = signs;
    if (slot_entry) {
      *slot_entry = entry;
      slot_entry->slot_gen = slot_gen;
    }
  }
}


bool TextureCache::TextureFindMemoEnabled() {
  // getenv-ok: read once.
  static const bool enabled = [] {
    const char* v = MetalDebugEnv("DRAW_PREP_LITE2");
    return !(v && v[0] == '0');
  }();
  return enabled;
}

TextureCache::Texture* TextureCache::FindTextureMemo(
    const TextureKey& key) const {
  static_assert(sizeof(TextureKey) == 16);
  uint64_t words[2];
  std::memcpy(words, &key, sizeof(words));
  const uint64_t h =
      (words[0] ^ (words[1] * UINT64_C(0x9E3779B97F4A7C15))) *
      UINT64_C(0xBF58476D1CE4E5B9);
  TextureFindMemoEntry& entry =
      texture_find_memo_[h >> (64 - kTextureFindMemoSizeLog2)];
  if (entry.generation == textures_generation_ && entry.key == key) {
    ++tex_key_memo_stats_.find_hits;
    if (tex_key_memo_verify_enabled_) [[unlikely]] {
      auto it = textures_.find(key);
      Texture* ref = it != textures_.end() ? it->second.get() : nullptr;
      if (ref != entry.texture &&
          ++tex_key_memo_stats_.find_verify_mismatches <= 16) {
        REXLOG_WARN("[draw-prep-lite2] verify: texture find mismatch, base page {:05X}",
                    uint32_t(key.base_page));
      }
    }
    return entry.texture;
  }
  ++tex_key_memo_stats_.find_misses;
  auto it = textures_.find(key);
  if (it == textures_.end()) {
    return nullptr;
  }
  entry.key = key;
  entry.texture = it->second.get();
  entry.generation = textures_generation_;
  return entry.texture;
}

TextureCache::TextureKey TextureCache::GetHostTextureKeyScaled(
    TextureKey key) const {
  if (!tex_key_memo_enabled_) {
    return GetHostTextureKeyUncached(key);
  }
  // Read before the lookup: a hit is exact as of this moment (writers bump it
  // after changing the bits, under the global lock).
  const uint64_t generation =
      scaled_resolve_generation_.load(std::memory_order_acquire);
  static_assert(sizeof(TextureKey) == 16);
  uint64_t words[2];
  std::memcpy(words, &key, sizeof(words));
  const uint64_t h =
      (words[0] ^ (words[1] * UINT64_C(0x9E3779B97F4A7C15))) *
      UINT64_C(0xBF58476D1CE4E5B9);
  HostKeyMemoEntry& entry = host_key_memo_[h >> (64 - kHostKeyMemoSizeLog2)];
  if (entry.generation == generation && entry.guest_key == key) {
    ++tex_key_memo_stats_.host_hits;
    if ((++tex_key_memo_log_counter_ & ((UINT32_C(1) << 20) - 1)) == 0)
        [[unlikely]] {
      TexKeyMemoLog(tex_key_memo_stats_);
    }
    if (tex_key_memo_verify_enabled_) [[unlikely]] {
      const TextureKey ref = GetHostTextureKeyUncached(key);
      // A writer between the generation read and the reference check is a
      // legitimate difference; only count it when the generation is unchanged.
      if (ref != entry.host_key &&
          scaled_resolve_generation_.load(std::memory_order_acquire) ==
              generation) {
        if (++tex_key_memo_stats_.host_verify_mismatches <= 16) {
          REXLOG_WARN(
              "[tex-key-memo] verify: host key mismatch, base page {:05X}",
              uint32_t(key.base_page));
        }
      }
    }
    return entry.host_key;
  }
  // Entries exist only for supported formats (a pure function of the key), so a
  // hit above implies support; check it on a miss, before memoizing.
  if (!IsScaledResolveSupportedForFormat(key)) {
    return GetHostTextureKeyUncached(key);
  }
  ++tex_key_memo_stats_.host_misses;
  if ((++tex_key_memo_log_counter_ & ((UINT32_C(1) << 20) - 1)) == 0)
      [[unlikely]] {
    TexKeyMemoLog(tex_key_memo_stats_);
  }
  const TextureKey host_key = GetHostTextureKeyUncached(key);
  entry.guest_key = key;
  entry.host_key = host_key;
  entry.generation = generation;
  return host_key;
}

TextureCache::TextureKey TextureCache::GetHostTextureKeyUncached(
    TextureKey key) const {
  // Check if the texture is a scaled resolve texture.
  if (IsDrawResolutionScaled() && key.tiled &&
      IsScaledResolveSupportedForFormat(key)) {
    texture_util::TextureGuestLayout scaled_resolve_guest_layout =
        key.GetGuestLayout();
    if ((scaled_resolve_guest_layout.base.level_data_extent_bytes &&
         IsRangeScaledResolved(
             key.base_page << 12,
             scaled_resolve_guest_layout.base.level_data_extent_bytes)) ||
        (scaled_resolve_guest_layout.mips_total_extent_bytes &&
         IsRangeScaledResolved(
             key.mip_page << 12,
             scaled_resolve_guest_layout.mips_total_extent_bytes))) {
      key.scaled_resolve = 1;
    }
  }
  return key;
}

TextureCache::Texture* TextureCache::FindOrCreateTexture(TextureKey key) {
  key = GetHostTextureKey(key);

  // Fast path: an existing texture in textures_ has already passed host
  // dimension limits, so probe the cache before making virtual limit queries.
  if (texture_find_memo_enabled_) {
    // [draw-prep-lite2]
    if (Texture* found = FindTextureMemo(key)) {
      return found;
    }
  } else {
    auto found_texture_it = textures_.find(key);
    if (found_texture_it != textures_.end()) {
      return found_texture_it->second.get();
    }
  }

  uint32_t host_width = key.GetWidth();
  uint32_t host_height = key.GetHeight();
  if (key.scaled_resolve) {
    host_width *= draw_resolution_scale_x();
    host_height *= draw_resolution_scale_y();
  }
  // With 3x resolution scaling, a 2D texture may become bigger than the
  // Direct3D 11 limit, and with 2x, a 3D one as well.
  // TODO(Triang3l): Skip mips on Vulkan in this case - the minimum requirement
  // there is 4096, which is below the Xenos maximum texture size of 8192.
  uint32_t max_host_width_height = GetMaxHostTextureWidthHeight(key.dimension);
  uint32_t max_host_depth_or_array_size =
      GetMaxHostTextureDepthOrArraySize(key.dimension);
  if (host_width > max_host_width_height ||
      host_height > max_host_width_height ||
      key.GetDepthOrArraySize() > max_host_depth_or_array_size) {
    return nullptr;
  }

  // Create the texture and add it to the map.
  Texture* texture;
  {
    std::unique_ptr<Texture> new_texture = CreateTexture(key);
    if (!new_texture) {
      key.LogAction("Failed to create");
      return nullptr;
    }
    assert_true(new_texture->key() == key);
    texture =
        textures_.emplace(key, std::move(new_texture)).first->second.get();
    BumpLoadCheckEpoch();  // [draw-prep-lite2]
  }
  COUNT_profile_set("gpu/texture_cache/textures", textures_.size());
  texture->LogAction("Created");
  return texture;
}
void TextureCache::LoadTexturesData(Texture** textures, uint32_t n_textures) {
  assert_true(n_textures <= 64);
  if (n_textures < 2) {
    if (!n_textures) {
      return;
    } else {
      LoadTextureData(*textures[0]);
      return;
    }
  }

  // Lockless pre-check: count how many textures appear outdated.
  // If none appear outdated, skip the lock entirely.
  uint32_t likely_outdated = 0;
  for (uint32_t i = 0; i < n_textures; ++i) {
    Texture* current = textures[i];
    if (current->base_outdated_lockless() ||
        current->mips_outdated_lockless()) {
      ++likely_outdated;
    }
  }
  if (likely_outdated == 0) {
    // All textures appear up-to-date, skip lock acquisition
    return;
  }

  uint64_t index_base_outdated = 0;
  uint64_t index_mips_outdated = 0;
  uint32_t nkept = 0;
  {
    auto global_lock = global_critical_region_.Acquire();
    for (uint32_t i = 0; i < n_textures; ++i) {
      Texture* current = textures[i];

      auto base_outdated = current->base_outdated(global_lock);
      auto mips_outdated = current->mips_outdated(global_lock);

      index_base_outdated |= static_cast<uint64_t>(base_outdated) << i;
      index_mips_outdated |= static_cast<uint64_t>(mips_outdated) << i;
      if (!base_outdated && !mips_outdated) {
        textures[i] = nullptr;

      } else {
        nkept++;
      }
    }
  }

  if (nkept == 0) {
    return;
  }
  if (!PrepareTextureDataLoadRanges(textures, n_textures, index_base_outdated,
                                    index_mips_outdated)) {
    return;
  }

  for (uint32_t i = 0; i < n_textures; ++i) {
    Texture* p_texture = textures[i];
    if (!p_texture) {
      continue;
    }
    textures[i] = nullptr;
    Texture& texture = *p_texture;

    TextureKey texture_key = texture.key();
    // Implementation may load multiple blocks at once via accesses of up to 128
    // bits (R32G32B32A32_UINT), so aligning the size to this value to make sure
    // if the texture is small (especially if it's linear), the last blocks
    // won't be cut off (hosts may return 0, 0, 0, 0 for the whole
    // R32G32B32A32_UINT access for the non-16-aligned tail even if 1...15 bytes
    // are actually provided for it).

    // Request uploading of the texture data to the shared memory.
    // This is also necessary when resolution scaling is used - the texture
    // cache relies on shared memory for invalidation of both unscaled and
    // scaled textures. Plus a texture may be unscaled partially, when only a
    // portion of its pages is invalidated, in this case we'll need the texture
    // from the shared memory to load the unscaled parts.
    // TODO(Triang3l): Load unscaled parts.
    if (index_base_outdated & (1ULL << i)) {
      if (!RequestTextureDataRange(
              texture, TextureDataRangeSource::kBase,
              texture_key.base_page << 12,
              rex::align(texture.GetGuestBaseSize(), UINT32_C(16)))) {
        continue;
      }
    }
    if (index_mips_outdated & (1ULL << i)) {
      if (!RequestTextureDataRange(
              texture, TextureDataRangeSource::kMips,
              texture_key.mip_page << 12,
              rex::align(texture.GetGuestMipsSize(), UINT32_C(16)))) {
        continue;
      }
    }
    if (texture_key.scaled_resolve) {
      // Make sure all the scaled resolve memory is resident and accessible from
      // the shader, including any possible padding that hasn't yet been touched
      // by an actual resolve, but is still included in the texture size, so the
      // GPU won't be trying to access unmapped memory.
      if (!EnsureScaledResolveMemoryCommitted(texture_key.base_page << 12,
                                              texture.GetGuestBaseSize(), 4)) {
        continue;
      }
      if (!EnsureScaledResolveMemoryCommitted(texture_key.mip_page << 12,
                                              texture.GetGuestMipsSize(), 4)) {
        continue;
      }
    }

    // Actually load the texture data.
    if (!LoadTextureDataFromResidentMemoryImpl(
            texture, (index_base_outdated & (1ULL << i)) != 0,
            (index_mips_outdated & (1ULL << i)) != 0)) {
      continue;
    }

    // reque for makeuptodatandwatch
    textures[i] = &texture;
  }
  {
    auto crit = global_critical_region_.Acquire();

    for (uint32_t i = 0; i < n_textures; ++i) {
      auto texture = textures[i];
      if (!texture) {
        continue;
      }
      // Mark the ranges as uploaded and watch them. This is needed for scaled
      // resolves as well to detect when the CPU wants to reuse the memory for a
      // regular texture or a vertex buffer, and thus the scaled resolve version
      // is not up to date anymore.
      texture->MakeUpToDateAndWatch(crit);

      texture->LogAction("Loaded");
    }
  }
}
bool TextureCache::LoadTextureData(Texture& texture) {
  // Lockless pre-check: if texture appears up-to-date, skip the lock.
  // This is safe because worst case is a false positive (we acquire lock
  // unnecessarily), never a false negative.
  if (!texture.base_outdated_lockless() && !texture.mips_outdated_lockless()) {
    return true;
  }

  // Check what needs to be uploaded.
  bool base_outdated, mips_outdated;
  {
    auto global_lock = global_critical_region_.Acquire();
    base_outdated = texture.base_outdated(global_lock);
    mips_outdated = texture.mips_outdated(global_lock);
  }
  if (!base_outdated && !mips_outdated) {
    return true;
  }

  TextureKey texture_key = texture.key();
  Texture* texture_to_load = &texture;
  if (!PrepareTextureDataLoadRanges(&texture_to_load, 1,
                                    base_outdated ? UINT64_C(1) : 0,
                                    mips_outdated ? UINT64_C(1) : 0)) {
    return false;
  }

  // Implementation may load multiple blocks at once via accesses of up to 128
  // bits (R32G32B32A32_UINT), so aligning the size to this value to make sure
  // if the texture is small (especially if it's linear), the last blocks won't
  // be cut off (hosts may return 0, 0, 0, 0 for the whole R32G32B32A32_UINT
  // access for the non-16-aligned tail even if 1...15 bytes are actually
  // provided for it).

  // Request uploading of the texture data to the shared memory.
  // This is also necessary when resolution scaling is used - the texture cache
  // relies on shared memory for invalidation of both unscaled and scaled
  // textures. Plus a texture may be unscaled partially, when only a portion of
  // its pages is invalidated, in this case we'll need the texture from the
  // shared memory to load the unscaled parts.
  // TODO(Triang3l): Load unscaled parts.
  if (base_outdated) {
    if (!RequestTextureDataRange(
            texture, TextureDataRangeSource::kBase, texture_key.base_page << 12,
            rex::align(texture.GetGuestBaseSize(), UINT32_C(16)))) {
      return false;
    }
  }
  if (mips_outdated) {
    if (!RequestTextureDataRange(
            texture, TextureDataRangeSource::kMips, texture_key.mip_page << 12,
            rex::align(texture.GetGuestMipsSize(), UINT32_C(16)))) {
      return false;
    }
  }
  if (texture_key.scaled_resolve) {
    // Make sure all the scaled resolve memory is resident and accessible from
    // the shader, including any possible padding that hasn't yet been touched
    // by an actual resolve, but is still included in the texture size, so the
    // GPU won't be trying to access unmapped memory.
    if (!EnsureScaledResolveMemoryCommitted(texture_key.base_page << 12,
                                            texture.GetGuestBaseSize(), 4)) {
      return false;
    }
    if (!EnsureScaledResolveMemoryCommitted(texture_key.mip_page << 12,
                                            texture.GetGuestMipsSize(), 4)) {
      return false;
    }
  }

  // Actually load the texture data.
  if (!LoadTextureDataFromResidentMemoryImpl(texture, base_outdated,
                                             mips_outdated)) {
    return false;
  }

  // Mark the ranges as uploaded and watch them. This is needed for scaled
  // resolves as well to detect when the CPU wants to reuse the memory for a
  // regular texture or a vertex buffer, and thus the scaled resolve version is
  // not up to date anymore.
  texture.MakeUpToDateAndWatch(global_critical_region_.Acquire());

  texture.LogAction("Loaded");

  return true;
}

void TextureCache::BindingInfoFromFetchConstant(
    const xenos::xe_gpu_texture_fetch_t& fetch, TextureKey& key_out,
    uint8_t* swizzled_signs_out) {
  // Reset the key and the signedness.
  key_out.MakeInvalid();
  if (swizzled_signs_out != nullptr) {
    *swizzled_signs_out =
        uint8_t(xenos::TextureSign::kUnsigned) * uint8_t(0b01010101);
  }

  switch (fetch.type) {
    case xenos::FetchConstantType::kTexture:
      break;
    case xenos::FetchConstantType::kInvalidTexture:
      if (REXCVAR_GET(gpu_allow_invalid_fetch_constants)) {
        break;
      }
      REXLOG_WARN(
          "Texture fetch constant ({:08X} {:08X} {:08X} {:08X} {:08X} {:08X}) "
          "has \"invalid\" type! This is incorrect behavior, but you can try "
          "bypassing this by launching Xenia with "
          "--gpu_allow_invalid_fetch_constants=true.",
          fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3,
          fetch.dword_4, fetch.dword_5);
      return;
    default:
      REXLOG_WARN(
          "Texture fetch constant ({:08X} {:08X} {:08X} {:08X} {:08X} {:08X}) "
          "is completely invalid!",
          fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3,
          fetch.dword_4, fetch.dword_5);
      return;
  }

  uint32_t width_minus_1, height_minus_1, depth_or_array_size_minus_1;
  uint32_t base_page, mip_page, mip_max_level;
  texture_util::GetSubresourcesFromFetchConstant(
      fetch, &width_minus_1, &height_minus_1, &depth_or_array_size_minus_1,
      &base_page, &mip_page, nullptr, &mip_max_level);
  if (base_page == 0 && mip_page == 0) {
    // No texture data at all.
    return;
  }
  if (fetch.dimension == xenos::DataDimension::k1D) {
    bool is_invalid_1d = false;
    // Handle wide 1D textures (> 8192 wide) by mapping them to a 2D grid.
    // The shader will convert 1D coordinates to 2D using the original width
    // from the fetch constant.
    if (width_minus_1 >= xenos::kTexture2DCubeMaxWidthHeight) {
      uint32_t total_width = width_minus_1 + 1;
      uint32_t row_width = xenos::kTexture2DCubeMaxWidthHeight;
      uint32_t num_rows = (total_width + row_width - 1) / row_width;
      width_minus_1 = row_width - 1;
      height_minus_1 = num_rows - 1;
      // Disable mipmaps for wide 1D textures. The shader's coordinate remapping
      // assumes base-level dimensions (num_rows), but at mip level N, the 2D
      // texture becomes (8192 >> N) x (num_rows >> N), which breaks the mapping
      // when num_rows >> N becomes 1 while the shader still expects multiple
      // rows. Mipmaps are rarely used with 1D lookup textures anyway.
      mip_max_level = 0;
    }
    assert_false(fetch.tiled);
    if (fetch.tiled) {
      REXLOG_ERROR(
          "1D texture has tiling enabled in the fetch constant, but this "
          "appears to be completely wrong - ignoring! Report the game to Xenia "
          "developers");
      is_invalid_1d = true;
    }
    assert_false(fetch.packed_mips);
    if (fetch.packed_mips) {
      REXLOG_ERROR(
          "1D texture has packed mips enabled in the fetch constant, but this "
          "appears to be completely wrong - ignoring! Report the game to Xenia "
          "developers");
      is_invalid_1d = true;
    }
    if (is_invalid_1d) {
      return;
    }
  }

  xenos::TextureFormat format = GetBaseFormat(fetch.format);

  key_out.base_page = base_page;
  key_out.mip_page = mip_page;
  key_out.dimension = fetch.dimension;
  key_out.width_minus_1 = width_minus_1;
  key_out.height_minus_1 = height_minus_1;
  key_out.depth_or_array_size_minus_1 = depth_or_array_size_minus_1;
  key_out.pitch = fetch.pitch;
  key_out.mip_max_level = mip_max_level;
  key_out.tiled = fetch.tiled;
  key_out.packed_mips = fetch.packed_mips;
  key_out.format = format;
  key_out.endianness = fetch.endianness;

  key_out.is_valid = 1;

  if (swizzled_signs_out != nullptr) {
    *swizzled_signs_out = texture_util::SwizzleSigns(fetch);
  }
}

void TextureCache::ResetTextureBindings(bool from_destructor) {
  uint32_t bindings_reset = 0;
  for (size_t i = 0; i < texture_bindings_.size(); ++i) {
    TextureBinding& binding = texture_bindings_[i];
    if (!binding.key.is_valid) {
      continue;
    }
    binding.Reset();
    bindings_reset |= UINT32_C(1) << i;
  }
  texture_bindings_in_sync_ &= ~bindings_reset;
  texture_bindings_outdated_check_ &= ~bindings_reset;
  for (auto& slot : slot_fetch_decode_cache_) {
    slot.valid = false;
    slot.slot_gen = 0;
  }
  pre_resolved_slots_.fill({});
  BumpLoadCheckEpoch();  // [draw-prep-lite2]
  if (!from_destructor && bindings_reset) {
    UpdateTextureBindingsImpl(bindings_reset);
  }
}

void TextureCache::UpdateTexturesTotalHostMemoryUsage(uint64_t add,
                                                      uint64_t subtract) {
  textures_total_host_memory_usage_ =
      textures_total_host_memory_usage_ - subtract + add;
  COUNT_profile_set("gpu/texture_cache/total_host_memory_usage_mb",
                    uint32_t((textures_total_host_memory_usage_ +
                              ((UINT32_C(1) << 20) - 1)) >>
                             20));
}

bool TextureCache::IsRangeScaledResolved(uint32_t start_unscaled,
                                         uint32_t length_unscaled) const {
  if (!IsDrawResolutionScaled()) {
    return false;
  }

  start_unscaled = std::min(start_unscaled, SharedMemory::kBufferSize);
  length_unscaled =
      std::min(length_unscaled, SharedMemory::kBufferSize - start_unscaled);
  if (!length_unscaled) {
    return false;
  }

  // Two-level check for faster rejection since resolve targets are usually
  // placed in relatively small and localized memory portions (confirmed by
  // testing - pretty much all times the deeper level was entered, the texture
  // was a resolve target).
  uint32_t page_first = start_unscaled >> 12;
  uint32_t page_last = (start_unscaled + length_unscaled - 1) >> 12;
  uint32_t block_first = page_first >> 5;
  uint32_t block_last = page_last >> 5;
  uint32_t l2_block_first = block_first >> 6;
  uint32_t l2_block_last = block_last >> 6;
  auto global_lock = global_critical_region_.Acquire();
  for (uint32_t i = l2_block_first; i <= l2_block_last; ++i) {
    uint64_t l2_block = scaled_resolve_pages_l2_[i];
    if (i == l2_block_first) {
      l2_block &= ~((UINT64_C(1) << (block_first & 63)) - 1);
    }
    if (i == l2_block_last && (block_last & 63) != 63) {
      l2_block &= (UINT64_C(1) << ((block_last & 63) + 1)) - 1;
    }
    uint32_t block_relative_index;
    while (rex::bit_scan_forward(l2_block, &block_relative_index)) {
      l2_block &= ~(UINT64_C(1) << block_relative_index);
      uint32_t block_index = (i << 6) + block_relative_index;
      uint32_t check_bits = UINT32_MAX;
      if (block_index == block_first) {
        check_bits &= ~((UINT32_C(1) << (page_first & 31)) - 1);
      }
      if (block_index == block_last && (page_last & 31) != 31) {
        check_bits &= (UINT32_C(1) << ((page_last & 31) + 1)) - 1;
      }
      if (scaled_resolve_pages_[block_index] & check_bits) {
        return true;
      }
    }
  }
  return false;
}

void TextureCache::ScaledResolveGlobalWatchCallbackThunk(
    const global_unique_lock_type& global_lock, void* context,
    uint32_t address_first, uint32_t address_last, bool invalidated_by_gpu) {
  TextureCache* texture_cache = reinterpret_cast<TextureCache*>(context);
  texture_cache->ScaledResolveGlobalWatchCallback(
      global_lock, address_first, address_last, invalidated_by_gpu);
}

void TextureCache::ScaledResolveGlobalWatchCallback(
    const global_unique_lock_type& global_lock, uint32_t address_first,
    uint32_t address_last, bool invalidated_by_gpu) {
  assert_true(IsDrawResolutionScaled());
  if (invalidated_by_gpu) {
    // Resolves themselves do exactly the opposite of what this should do.
    return;
  }
  // Mark scaled resolve ranges as non-scaled. Textures themselves will be
  // invalidated by their shared memory watches.
  uint32_t resolve_page_first = address_first >> 12;
  uint32_t resolve_page_last = address_last >> 12;
  uint32_t resolve_block_first = resolve_page_first >> 5;
  uint32_t resolve_block_last = resolve_page_last >> 5;
  uint32_t resolve_l2_block_first = resolve_block_first >> 6;
  uint32_t resolve_l2_block_last = resolve_block_last >> 6;
  bool scaled_resolve_changed = false;
  for (uint32_t i = resolve_l2_block_first; i <= resolve_l2_block_last; ++i) {
    uint64_t resolve_l2_block = scaled_resolve_pages_l2_[i];
    // Pre-mask to only process blocks within the write range.
    if (i == resolve_l2_block_first) {
      resolve_l2_block &= ~((UINT64_C(1) << (resolve_block_first & 63)) - 1);
    }
    if (i == resolve_l2_block_last && (resolve_block_last & 63) != 63) {
      resolve_l2_block &= (UINT64_C(1) << ((resolve_block_last & 63) + 1)) - 1;
    }
    uint32_t resolve_block_relative_index;
    while (
        rex::bit_scan_forward(resolve_l2_block, &resolve_block_relative_index)) {
      resolve_l2_block &= ~(UINT64_C(1) << resolve_block_relative_index);
      uint32_t resolve_block_index = (i << 6) + resolve_block_relative_index;
      uint32_t resolve_keep_bits = 0;
      if (resolve_block_index == resolve_block_first) {
        resolve_keep_bits |= (UINT32_C(1) << (resolve_page_first & 31)) - 1;
      }
      if (resolve_block_index == resolve_block_last &&
          (resolve_page_last & 31) != 31) {
        resolve_keep_bits |=
            ~((UINT32_C(1) << ((resolve_page_last & 31) + 1)) - 1);
      }
      if (scaled_resolve_pages_[resolve_block_index] & ~resolve_keep_bits) {
        scaled_resolve_changed = true;
      }
      scaled_resolve_pages_[resolve_block_index] &= resolve_keep_bits;
      if (scaled_resolve_pages_[resolve_block_index] == 0) {
        scaled_resolve_pages_l2_[i] &=
            ~(UINT64_C(1) << resolve_block_relative_index);
      }
    }
  }
  if (scaled_resolve_changed) {
    // [tex-key-memo] after the bits, under the caller's global lock.
    scaled_resolve_generation_.fetch_add(1, std::memory_order_release);
  }
}

}  // namespace gpu
}  // namespace xe
