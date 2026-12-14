// SPDX-License-Identifier: 0BSD
/**
 * @file        graphics/metal/metal_headless_precompile.cc
 * @brief       rex_metal_precompile_m360_shaders: a launcher precompiles a title's shader seed
 *              into the persistent Metal cache without booting the guest.
 *
 * Reuses MetalPipelineCache (seed loading, creation threads, binary archive, local storage)
 * with a register file of zeros and no guest, command processor, layer or title app.
 */

#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "filesystem/m360_archive.h"
#include "fmt/format.h"
#include "rex/cvar.h"
#include "rex/graphics/metal/metal_pipeline_cache.h"
#include "rex/graphics/register_file.h"
#include "rex/logging.h"
#include "rex/ui/shader_progress_c.h"

DECLARE_bool(gamma_render_target_as_unorm16);
DECLARE_bool(metal_allow_gamma_unorm16);

namespace rex::gpu::v10::metal {

namespace {

// One precompile at a time; a cancelled run's teardown (in-flight compiles, final saves)
// holds it until its cache is saved, so the next run starts from that state.
std::mutex g_precompile_mutex;

constexpr uint32_t kHeadlessSaveEvery = 250;

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>* out) {
  std::ifstream in(path, std::ios::binary);
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return !in.bad() && !out->empty();
}

}  // namespace

void MetalPipelineCache::SetHeadlessSeed(std::vector<uint8_t> xsh, std::vector<uint8_t> xpso) {
  headless_ = true;
  headless_xsh_ = std::move(xsh);
  headless_xpso_ = std::move(xpso);
}

int MetalPipelineCache::RunHeadlessPrecompile(const std::filesystem::path& cache_root,
                                              uint32_t title_id, uint32_t* total_out) {
  *total_out = 0;
  if (!headless_ || creation_threads_.empty() ||
      !InitializeShaderStorageInternal(cache_root, title_id, false, {})) {
    return -6;
  }
  if (!seed_descriptions_read_) {
    return -4;
  }
  const uint32_t total = seed_queued_.load(std::memory_order_acquire);
  *total_out = total;
  REXLOG_INFO("[headless-precompile] {:08X}: {} of {} seed pipelines to create", title_id, total,
              seed_descriptions_read_);
  uint32_t saved_at = 0;
  while (const uint32_t pending = seed_pending_.load(std::memory_order_acquire)) {
    if (rex_shader_precompile_is_cancelled()) {
      return 1;
    }
    const uint32_t done = total > pending ? total - pending : 0;
    if (done >= saved_at + kHeadlessSaveEvery && MaybeSavePipelineBinaryArchiveAsync(true)) {
      saved_at = done;
    }
    EndSubmission();  // storage file flushes
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return 0;
}

}  // namespace rex::gpu::v10::metal

extern "C" REX_METAL_PRECOMPILE_C_API int rex_metal_precompile_m360_shaders(
    const char* m360_path, const char* fallback_seed_dir, const char* cache_dir,
    uint32_t title_id) {
  using rex::filesystem::M360Archive;
  using rex::gpu::v10::RegisterFile;
  using rex::gpu::v10::metal::MetalPipelineCache;

  rex_shader_precompile_reset_cancel();
  const bool have_m360 = m360_path && *m360_path;
  const bool have_fallback = fallback_seed_dir && *fallback_seed_dir;
  if (!cache_dir || !*cache_dir || (!have_m360 && !have_fallback)) {
    return -1;
  }

  std::unique_lock<std::mutex> lock(rex::gpu::v10::metal::g_precompile_mutex);

  if (title_id == 0 && have_m360) {
    if (auto archive = M360Archive::Open(m360_path)) {
      const std::string& text = (*archive)->GetMetadata().title_id;
      uint32_t parsed = 0;
      const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), parsed, 16);
      if (ec == std::errc() && end == text.data() + text.size()) {
        title_id = parsed;
      }
    }
  }
  if (title_id == 0) {
    return -2;
  }

  const std::string xsh_name = fmt::format("{:08X}.xsh", title_id);
  const std::string xpso_name = fmt::format("{:08X}.metal.xpso", title_id);
  std::vector<uint8_t> xsh;
  std::vector<uint8_t> xpso;
  if (have_m360) {
    auto xpso_res = M360Archive::ReadLayeredMetaFile(m360_path, "shader_seed/" + xpso_name);
    auto xsh_res = M360Archive::ReadLayeredMetaFile(m360_path, "shader_seed/" + xsh_name);
    if (xpso_res && xsh_res && !xpso_res->empty() && !xsh_res->empty()) {
      xpso = std::move(*xpso_res);
      xsh = std::move(*xsh_res);
    }
  }
  if (xpso.empty() && have_fallback) {
    const std::filesystem::path dir(fallback_seed_dir);
    if (!rex::gpu::v10::metal::ReadWholeFile(dir / xpso_name, &xpso) ||
        !rex::gpu::v10::metal::ReadWholeFile(dir / xsh_name, &xsh)) {
      xpso.clear();
      xsh.clear();
    }
  }
  if (xpso.empty()) {
    return -3;
  }

  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = MTL::CreateSystemDefaultDevice();
  if (!device) {
    pool->release();
    return -5;
  }
  auto registers = std::make_unique<RegisterFile>();
  auto cache = std::make_unique<MetalPipelineCache>(device, *registers);
  cache->SetHeadlessSeed(std::move(xsh), std::move(xpso));
  // The translator settings MetalCommandProcessor uses with the default cvars (no EDRAM ROV,
  // native resolution), so the compiled pipelines are the ones the game looks up.
  // shortcut: metal_res_scale (experimental) is not honoured; pass it in if it becomes a setting.
  const bool gamma_as_unorm8 =
      !(REXCVAR_GET(gamma_render_target_as_unorm16) && REXCVAR_GET(metal_allow_gamma_unorm16));
  uint32_t total = 0;
  int result = -6;
  if (cache->InitializeShaderTranslation(gamma_as_unorm8, device->supportsTextureSampleCount(2), 1,
                                         1)) {
    result = cache->RunHeadlessPrecompile(cache_dir, title_id, &total);
  }
  if (result == 1) {
    // In-flight compiles finish and the archive and storage are saved off the caller's thread.
    std::thread([lock = std::move(lock), cache = std::move(cache), registers = std::move(registers),
                 device]() mutable {
      NS::AutoreleasePool* teardown_pool = NS::AutoreleasePool::alloc()->init();
      cache.reset();
      registers.reset();
      device->release();
      teardown_pool->release();
    }).detach();
    pool->release();
    return 1;
  }
  cache.reset();  // joins the creation threads, saves the archive and the storage
  device->release();
  pool->release();
  if (result == 0) {
    rex_shader_progress_update(0, total, 0);
  }
  return result;
}
