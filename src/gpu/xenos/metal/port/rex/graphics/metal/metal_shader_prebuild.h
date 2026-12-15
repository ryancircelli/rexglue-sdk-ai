// SPDX-License-Identifier: 0BSD

// Shipped shader prebuild (tools/mac/shader_prebuild.py): build-time-compiled
// shader state that cuts the first-launch seed.
//
// The app bundle carries a "shader_prebuild" folder (built at app build time,
// beside the shader seed):
//   index.tsv     one line per artifact: "shader <file> <vs|ps> <entry>" for a
//                 translated shader library (the REX_METAL_NS_DUMP_DIR harvest,
//                 translated Metal that CompileNativeXlate would otherwise
//                 produce at runtime), "archive <set-suffix> <file>" for a
//                 metal-tt universal binary archive of the seed's pipelines.
//   *.metallib    the translated shader libraries, keyed
//                 <vs|ps>_<ucode hash>_<modification>.metallib.
//   *.gpubin      metal-tt binary archives (GPU binaries for every targeted
//                 Apple GPU), or binary archive segments of the build Mac's
//                 own prep run; several "archive" lines may name one set.
//
// First launch stages the folder into the shader cache, keyed by the shader
// storage ABI tag and the index's content id, so it survives app updates, and
// neither a build that changes the translator or pipeline formats nor another
// prebuild under the same ABI tag (the translators can differ while the tag
// does not) is ever read in its place:
//   <cache_root>/shaders/shareable/metal-prebuild/<abi tag>-<content id>/
// Pipeline creation then finds the GPU binaries in the staged archives (a
// lookup, not a compile), and native translations install from the staged
// libraries instead of translating + compiling MSL. Everything missing falls
// back to the ordinary runtime path; nothing here is needed for correctness.
//
// The metal_shader_prebuild cvar (REX_METAL_SHADER_PREBUILD) selects the
// folder: empty = shader_prebuild beside the executable / in the app bundle's
// Resources, 'off'/'0' = disabled, else a folder path used in place (for
// development and harvesting).
//
// Title prebuild (src/gpu/xenos/metal/tools/prebuild_ios.py, for iOS): per title, in the
// .m360's meta/shader_prebuild/ (else shader_prebuild beside the executable / in Resources):
//   <TID>.ios.metallib          every seed translation, the function named
//                               <vs|ps>_<XXH3-64 of its MSL source>: a translation whose
//                               source matches skips the MSL -> AIR compile (Level 1).
//   <TID>.<gpu arch>.binarchive metal-tt GPU binaries of the seed's pipelines for that GPU,
//                               staged into the cache and installed as an archive segment
//                               of the plain and ".ns1" pipeline sets (Level 2).
//   <TID>.ios-prebuild.json     manifest; its bytes key the staged archive.
// Keying on the source makes a translator or translator-config change a miss, never a
// stale shader; a rejected or mismatched archive is a lookup miss (a normal compile).
//
// gpu.metal.allow_external_prebuild=false (forced by REX_APPSTORE_MODE) skips the .m360's
// meta/shader_prebuild and a folder path in metal_shader_prebuild: only the signed app bundle's
// shader_prebuild loads, and everything else compiles on the device from the shader seed.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "third_party/metal-cpp/Metal/Metal.hpp"

namespace rex {
namespace gpu::v10 {
namespace metal {

class ShaderPrebuild {
 public:
  // Discovers the shipped folder, stages it under the cache root keyed by the
  // ABI tag, and reads the index. Safe to call repeatedly (later calls are
  // no-ops). Without a device, or when nothing shipped, enabled() is false.
  // read_meta: a file of the mounted .m360's meta mount (nullopt when absent).
  using MetaReader =
      std::function<std::optional<std::vector<uint8_t>>(const std::string& rel_path)>;
  void Initialize(MTL::Device* device, const std::filesystem::path& cache_root,
                  const std::string& abi_tag, uint32_t title_id = 0,
                  const MetaReader& read_meta = {});
  ~ShaderPrebuild();

  bool enabled() const { return enabled_.load(std::memory_order_acquire); }
  const std::filesystem::path& staged_dir() const { return staged_dir_; }

  // CompileNativeXlate hook: on a store hit, loads the staged library file and
  // returns its entry point, skipping the translate + MSL compile. Only the
  // plain variant (no baked constants / point / rectangle / tessellation
  // variants) is prebuilt. Returns false when there is no hit or the library
  // fails to load (the caller falls back to the normal path).
  bool LookupLibrary(bool vertex, uint64_t ucode_hash, uint64_t modification,
                     MTL::Library** library_out, MTL::Function** function_out,
                     std::string* entry_out);

  // CompileNativeXlate hook after translating: the title prebuild's function compiled
  // from exactly this source (+1 references to the shared library and the function).
  bool LookupSource(bool vertex, const std::string& source,
                    MTL::Library** library_out, MTL::Function** function_out);
  // <vs|ps>_<XXH3-64 of source>, as prebuild_ios.py names it.
  static std::string SourceFunctionName(bool vertex, const std::string& source);
  // GPU binaries from user content may load (gpu.metal.allow_external_prebuild; false under REX_APPSTORE_MODE).
  static bool AllowExternal();
  static std::string TitleArchiveName(uint32_t title_id, const std::string& gpu_arch);
  // Live GPU's metal-tt arch name (MTLDevice.architecture), empty when unknown.
  static std::string GpuArchName(MTL::Device* device);
  bool title_library_loaded() const { return title_library_ != nullptr; }
  // The title library hashes the pre-kVersion-3 emitter's source (manifest without "msl_wave" >= 7):
  // a translation that misses is looked up again with MslShaderTranslatorV2's source.
  bool title_library_pre_wave7() const { return title_library_ && title_msl_wave_ < 7; }
  // The manifest's "msl_wave" (0 when absent or unreadable).
  static uint32_t ManifestMslWave(const std::vector<uint8_t>& manifest);

  // Number of translations served from the store (for the seed report).
  uint64_t lookup_hits() const { return lookup_hits_.load(std::memory_order_relaxed); }

  // Content id of the shipped index (16 hex digits): part of the staging key,
  // and the archive installer's once-per-prebuild marker.
  const std::string& id() const { return id_; }

  // Paths of the staged binary archives for a pipeline archive set suffix
  // (path_suffixes in the pipeline cache: "rtv-bindless", "rtv-bindless.ns1",
  // ...), in index order; empty when the prebuild ships none for it.
  std::vector<std::filesystem::path> ArchivesForSet(const std::string& set_suffix) const;

 private:
  bool DiscoverSourceDir(const std::string& setting);
  bool StageIntoCache(const std::filesystem::path& cache_root,
                      const std::string& abi_tag);
  bool LoadIndex();
  // Level 1 + 2 of the title prebuild; returns the content id ("" when nothing loaded).
  std::string LoadTitlePrebuild(uint32_t title_id, const MetaReader& read_meta,
                                const std::filesystem::path& cache_root,
                                const std::string& abi_tag);

  MTL::Device* device_ = nullptr;
  bool initialized_ = false;  // Initialize ran (succeed or not); CP thread only
  std::atomic<bool> enabled_{false};  // set last, after the maps below
  std::filesystem::path source_dir_;  // the shipped folder (bundle)
  std::filesystem::path staged_dir_;  // source_dir_, or the staged copy
  struct ShaderEntry {
    bool vertex = false;
    std::string file;
    std::string entry;
  };
  std::unordered_map<std::string, ShaderEntry> shaders_;  // key -> entry
  std::unordered_map<std::string, std::vector<std::string>> archives_; // set suffix -> files
  std::string id_;
  MTL::Library* title_library_ = nullptr;  // Level 1, read-only after Initialize
  std::unordered_set<std::string> title_functions_;
  uint32_t title_msl_wave_ = 0;
  std::atomic<uint64_t> lookup_hits_{0};
};

// Producer side (metal_shader_prebuild_out, set for a headless metal_shader_prep run): the prep's plain
// native translations and binary archive segments become a shader_prebuild folder this reader consumes.
bool PrebuildOutEnabled();
bool PrebuildOutSucceeded();
// A translation library, as the toolchain bytes the runtime loaded (so archive lookups match them).
void PrebuildOutAddShader(bool vertex, uint64_t ucode_hash, uint64_t modification, const std::string& entry,
                          const std::vector<uint8_t>& bytes);
// After the archives are saved: copies each set's segments (set suffix, segment file prefix) and writes index.tsv.
bool PrebuildOutFinish(const std::vector<std::pair<std::string, std::filesystem::path>>& archive_sets);

}  // namespace metal
}  // namespace gpu
}  // namespace rex
