// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/gpu/metal_headless_precompile_test.cpp
 * @brief       rex_metal_precompile_m360_shaders (librexgpu-xenos-metal) and the precompile
 *              cancel C-ABI (librexbase), loaded with dlopen/dlsym as a launcher does.
 *
 * The end-to-end cases need a real shader seed: REX_TEST_SHADER_SEED_DIR=<dir with
 * 454107D9.xsh and 454107D9.metal.xpso> (NFSMW). Without it they are skipped.
 *
 * @license     0BSD / BSD 3-Clause License
 */

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "rex_test.h"

#include <rex/ui/shader_progress_c.h>

#include "filesystem/m360_synth.h"
#include "temp_folder.h"

#if defined(__APPLE__) && defined(REX_TEST_METAL_PATH)
#include <dlfcn.h>
#endif

namespace {

REX_TEST_CASE("Shader precompile cancel C-ABI flag", "[gpu][m360]") {
  rex_shader_precompile_reset_cancel();
  CHECK(rex_shader_precompile_is_cancelled() == 0);
  rex_shader_precompile_cancel();
  CHECK(rex_shader_precompile_is_cancelled() == 1);
  rex_shader_precompile_cancel();  // idempotent
  CHECK(rex_shader_precompile_is_cancelled() == 1);
  rex_shader_precompile_reset_cancel();
  CHECK(rex_shader_precompile_is_cancelled() == 0);
}

#if defined(__APPLE__) && defined(REX_TEST_METAL_PATH)

using PrecompileFn = int (*)(const char*, const char*, const char*, uint32_t);
using Clock = std::chrono::steady_clock;

PrecompileFn LoadPrecompile() {
  void* lib = dlopen(REX_TEST_METAL_PATH, RTLD_NOW | RTLD_LOCAL);
  const char* error = lib ? nullptr : dlerror();
  INFO((error ? error : ""));
  REQUIRE(lib);
  auto fn = reinterpret_cast<PrecompileFn>(dlsym(lib, "rex_metal_precompile_m360_shaders"));
  REQUIRE(fn);
  return fn;  // kept loaded: its creation threads and teardown outlive a call
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The seed folder from REX_TEST_SHADER_SEED_DIR, or empty when it is not set up.
std::filesystem::path SeedDir() {
  const char* dir = std::getenv("REX_TEST_SHADER_SEED_DIR");
  if (!dir || !*dir || !std::filesystem::exists(std::filesystem::path(dir) / "454107D9.xsh") ||
      !std::filesystem::exists(std::filesystem::path(dir) / "454107D9.metal.xpso")) {
    return {};
  }
  return dir;
}

std::filesystem::path WriteSeedM360(const std::filesystem::path& folder,
                                    const std::filesystem::path& seed) {
  return rex::filesystem::test::WriteSyntheticM360(
      folder / "nfsmw.m360",
      {{"game", "default.xex", "XEX"},
       {"meta", "shader_seed/454107D9.xsh", ReadFile(seed / "454107D9.xsh")},
       {"meta", "shader_seed/454107D9.metal.xpso", ReadFile(seed / "454107D9.metal.xpso")}},
      4096, {}, false, 0, "454107D9");
}

size_t CountFiles(const std::filesystem::path& root, std::string_view suffix) {
  size_t n = 0;
  for (const auto& e : std::filesystem::recursive_directory_iterator(root)) {
    const std::string name = e.path().filename().string();
    n += name.size() >= suffix.size() && name.ends_with(suffix);
  }
  return n;
}

REX_TEST_CASE("Headless Metal precompile rejects invalid input", "[gpu][m360]") {
  const PrecompileFn precompile = LoadPrecompile();
  rex::test::TempFolder temp("rex_headless_precompile_");
  const std::string cache = (temp.path / "cache").string();
  CHECK(precompile(nullptr, nullptr, cache.c_str(), 0x454107D9) == -1);
  CHECK(precompile("", "", cache.c_str(), 0x454107D9) == -1);
  CHECK(precompile(nullptr, temp.path.string().c_str(), nullptr, 0x454107D9) == -1);
  // No title id: no .m360 TOC to read it from.
  CHECK(precompile(nullptr, temp.path.string().c_str(), cache.c_str(), 0) == -2);
  // Nothing in the fallback folder or a missing archive.
  CHECK(precompile(nullptr, temp.path.string().c_str(), cache.c_str(), 0x454107D9) == -3);
  CHECK(precompile((temp.path / "missing.m360").string().c_str(), nullptr, cache.c_str(),
                   0x454107D9) == -3);
}

REX_TEST_CASE("Headless Metal precompile of an .m360 seed, then a fast second run", "[gpu][m360]") {
  const std::filesystem::path seed = SeedDir();
  if (seed.empty()) {
    SKIP("REX_TEST_SHADER_SEED_DIR with 454107D9.{xsh,metal.xpso} not set");
  }
  const PrecompileFn precompile = LoadPrecompile();
  rex::test::TempFolder temp("rex_headless_precompile_");
  const std::filesystem::path m360 = WriteSeedM360(temp.path, seed);
  const std::string cache = (temp.path / "cache").string();

  rex_shader_progress_reset();
  auto start = Clock::now();
  REQUIRE(precompile(m360.string().c_str(), nullptr, cache.c_str(), 0) == 0);
  const double first_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  RexShaderCompileProgress progress{};
  rex_shader_progress_get(&progress);
  const uint32_t first_total = progress.seed_queued;
  CHECK(first_total > 0);
  CHECK(progress.seed_pending == 0);
  CHECK(progress.pipelines_pending == 0);
  CHECK(progress.active == 0);
  CHECK(CountFiles(cache, ".binarchive") > 0);
  CHECK(CountFiles(cache, ".metal.xpso") > 0);

  // Second run: everything is stored, nothing to compile.
  start = Clock::now();
  REQUIRE(precompile(m360.string().c_str(), nullptr, cache.c_str(), 0) == 0);
  const double second_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  rex_shader_progress_get(&progress);
  CHECK(progress.seed_queued == 0);
  CHECK(second_ms * 4 < first_ms);
  std::printf("[headless-precompile] first run %u pipelines in %.0f ms, second run %u in %.0f ms\n",
              first_total, first_ms, progress.seed_queued, second_ms);

  // The fallback folder alone (title id given) finds the same stored state.
  REQUIRE(precompile(nullptr, seed.string().c_str(), cache.c_str(), 0x454107D9) == 0);
  rex_shader_progress_get(&progress);
  CHECK(progress.seed_queued == 0);
}

REX_TEST_CASE("Headless Metal precompile cancel returns quickly and resumes", "[gpu][m360]") {
  const std::filesystem::path seed = SeedDir();
  if (seed.empty()) {
    SKIP("REX_TEST_SHADER_SEED_DIR with 454107D9.{xsh,metal.xpso} not set");
  }
  const PrecompileFn precompile = LoadPrecompile();
  rex::test::TempFolder temp("rex_headless_precompile_");
  const std::filesystem::path m360 = WriteSeedM360(temp.path, seed);
  const std::string cache = (temp.path / "cache").string();

  rex_shader_progress_reset();
  std::atomic<int> result{-100};
  std::atomic<int64_t> returned_ns{0};
  std::thread run([&] {
    result = precompile(m360.string().c_str(), nullptr, cache.c_str(), 0);
    returned_ns = Clock::now().time_since_epoch().count();
  });
  // Cancel once at least one pipeline is done.
  RexShaderCompileProgress progress{};
  const auto deadline = Clock::now() + std::chrono::seconds(60);
  uint32_t total = 0;
  while (result.load() == -100 && Clock::now() < deadline) {
    rex_shader_progress_get(&progress);
    if (progress.seed_queued && progress.seed_pending < progress.seed_queued) {
      total = progress.seed_queued;
      break;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  const auto cancel_at = Clock::now();
  rex_shader_precompile_cancel();
  run.join();
  if (result == 0) {
    SKIP("the seed finished before the cancel landed");
  }
  REQUIRE(result == 1);
  const double latency_ms = std::chrono::duration<double, std::milli>(
                                Clock::duration(returned_ns.load()) - cancel_at.time_since_epoch())
                                .count();
  std::printf("[headless-precompile] cancel after %u of %u returned in %.2f ms\n",
              total - progress.seed_pending, total, latency_ms);
  CHECK(latency_ms < 100.0);

  // Resume: waits for the cancelled run's save, then compiles only what is left.
  REQUIRE(precompile(m360.string().c_str(), nullptr, cache.c_str(), 0) == 0);
  rex_shader_progress_get(&progress);
  std::printf("[headless-precompile] resume compiled %u of %u\n", progress.seed_queued, total);
  CHECK(progress.seed_queued < total);
  CHECK(CountFiles(cache, ".binarchive") > 0);
  REQUIRE(precompile(m360.string().c_str(), nullptr, cache.c_str(), 0) == 0);
  rex_shader_progress_get(&progress);
  CHECK(progress.seed_queued == 0);
}

#endif  // __APPLE__ && REX_TEST_METAL_PATH

}  // namespace
