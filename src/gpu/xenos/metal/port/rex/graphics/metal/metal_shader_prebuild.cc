/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license.                                          *
 * See backends/metal/licenses/XeniOS-LICENSE for the full terms.             *
 ******************************************************************************
 */

#include "rex/graphics/metal/metal_shader_prebuild.h"

#include <dlfcn.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string_view>
#include <system_error>
#include <vector>
#include <unistd.h>

#include "fmt/format.h"
#include "rex/cvar.h"
#include "rex/filesystem.h"
#include "rex/logging.h"
#include "xxhash.h"

// gpu.metal.allow_external_prebuild. App Store builds pass -DREX_APPSTORE_MODE=1 (Guideline 2.5.2): an imported .m360 may
// carry a manifest that sets this cvar, so only the compile-time switch is binding there.
REXCVAR_DEFINE_BOOL(metal_allow_external_prebuild, true, "Metal",
                    "Load GPU binaries that arrive with user content: the .m360's meta/shader_prebuild metallib "
                    "and binary archives, and a metal_shader_prebuild folder path. false = only the app bundle's "
                    "own shader_prebuild; the .m360's shader_seed still loads and compiles on the device. Always "
                    "false in REX_APPSTORE_MODE builds.");

namespace rex {
namespace gpu::v10 {
namespace metal {
namespace {

std::atomic<bool> g_prebuild_out_succeeded{false};

// One directory level per work, like the pipeline cache's own storage.
std::filesystem::path PrebuildCacheRoot(const std::filesystem::path& cache_root,
                                        const std::string& abi_tag, const std::string& id) {
  return cache_root / "shaders" / "shareable" / "metal-prebuild" / (abi_tag + "-" + id);
}

// Title prebuild archives join every set its pipelines are looked up in (MetalPipelineCache
// path_suffixes): set 0 for pipelines without a pixel shader, and ".ns1" for those whose pixel
// shader is a native translation (native-first publishes it as the optimized function, which
// routes the pipeline to ".ns1"; installed in set 0 only, every such pipeline missed).
constexpr const char* kTitleArchiveSets[] = {"rtv-bindless", "rtv-bindless.ns1"};

std::string ContentId(const std::vector<uint8_t>& bytes) {
  constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ull;  // published FNV-1a 64-bit constants
  constexpr uint64_t kFnvPrime = 1099511628211ull;
  uint64_t h = kFnvOffsetBasis;
  for (uint8_t c : bytes) {
    h = (h ^ c) * kFnvPrime;
  }
  return fmt::format("{:016X}", h);
}

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& bytes) {
  std::FILE* file = std::fopen(path.string().c_str(), "rb");
  if (!file) {
    return false;
  }
  bytes.clear();
  uint8_t buffer[65536];
  size_t bytes_read;
  while ((bytes_read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
    bytes.insert(bytes.end(), buffer, buffer + bytes_read);
  }
  const bool read_failed = std::ferror(file) != 0;
  std::fclose(file);
  return !read_failed;
}

bool WriteFile(const std::filesystem::path& path, const void* data, size_t size) {
  std::FILE* f = std::fopen(path.string().c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(data, 1, size, f) == size;
  return std::fclose(f) == 0 && ok;
}

// FNV-1a of the index file: the index names every artifact and the producer adds each file's size, so a new
// prebuild gets a new id.
std::string IndexContentId(const std::filesystem::path& index) {
  std::vector<uint8_t> bytes;
  ReadFileBytes(index, bytes);
  return ContentId(bytes);
}

bool CloneOrCopy(const std::filesystem::path& from,
                 const std::filesystem::path& to_dir) {
  std::error_code ec;
  std::filesystem::create_directories(to_dir, ec);
  if (ec) {
    return false;
  }
  // APFS clonefile first (the bundle and the cache usually share the volume):
  // an app-sized folder clones in milliseconds.
  auto clonefile = reinterpret_cast<int (*)(const char*, const char*, unsigned)>(
      dlsym(RTLD_DEFAULT, "clonefile"));
  for (const auto& entry : std::filesystem::directory_iterator(from, ec)) {
    const std::filesystem::path dst = to_dir / entry.path().filename();
    std::filesystem::remove(dst, ec);
    bool done = false;
    if (clonefile) {
      done = clonefile(entry.path().c_str(), dst.c_str(), 0) == 0;
    }
    if (!done) {
      std::filesystem::copy(entry.path(), dst,
                            std::filesystem::copy_options::overwrite_existing,
                            ec);
      done = !ec;
    }
    if (!done) {
      return false;
    }
  }
  return !ec;
}

}  // namespace

ShaderPrebuild::~ShaderPrebuild() {
  if (title_library_) {
    title_library_->release();
  }
}

void ShaderPrebuild::Initialize(MTL::Device* device,
                                const std::filesystem::path& cache_root,
                                const std::string& abi_tag, uint32_t title_id,
                                const MetaReader& read_meta) {
  if (initialized_) {
    return;
  }
  initialized_ = true;
  device_ = device;
  if (!device_) {
    return;
  }
  const std::string& setting = REXCVAR_GET(metal_shader_prebuild);
  if (setting == "off" || setting == "0") {
    REXLOG_INFO("[shader-prebuild] off (metal_shader_prebuild={})", setting);
    return;
  }
  const bool external = AllowExternal();
  if (!external && (read_meta || !setting.empty())) {
    REXLOG_INFO("[shader-prebuild] external prebuilds disabled: using only the app bundle's shader_prebuild");
  }
  const std::string title_content_id =
      title_id ? LoadTitlePrebuild(title_id, external ? read_meta : MetaReader{}, cache_root, abi_tag)
               : std::string();
  // Nothing shipped: the runtime path, unchanged.
  bool folder = DiscoverSourceDir(external ? setting : std::string()) && StageIntoCache(cache_root, abi_tag);
  if (folder && !LoadIndex()) {
    REXLOG_WARN("[shader-prebuild] {}: no usable index.tsv",
                rex::path_to_utf8(staged_dir_));
    staged_dir_.clear();
    folder = false;
  }
  if (!folder && title_content_id.empty()) {
    return;
  }
  if (!title_content_id.empty()) {
    // The archive installer's once-per-prebuild marker covers both.
    id_ = folder ? id_ + "-" + title_content_id : title_content_id;
  }
  enabled_.store(true, std::memory_order_release);
  if (!folder) {
    return;
  }
  REXLOG_INFO(
      "[shader-prebuild] {} shaders, {} binary archives staged from {} "
      "(key {}-{})",
      shaders_.size(), archives_.size(), rex::path_to_utf8(source_dir_),
      abi_tag, id_);
}

bool ShaderPrebuild::DiscoverSourceDir(const std::string& setting) {
  if (!setting.empty()) {
    // A folder path (cvar or REX_METAL_SHADER_PREBUILD): used in place.
    source_dir_ = setting;
    staged_dir_ = source_dir_;
    id_ = IndexContentId(source_dir_ / "index.tsv");
    return true;
  }
  const std::filesystem::path exe = rex::filesystem::GetExecutableFolder();
  for (const std::filesystem::path& candidate :
       {exe / "shader_prebuild",
        exe.parent_path() / "Resources" / "shader_prebuild",
        exe.parent_path() / "Resources" / "runtime" / "shader_prebuild"}) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate / "index.tsv", ec)) {
      source_dir_ = candidate;
      id_ = IndexContentId(candidate / "index.tsv");
      return true;
    }
  }
  return false;
}

bool ShaderPrebuild::StageIntoCache(const std::filesystem::path& cache_root,
                                    const std::string& abi_tag) {
  if (source_dir_ == staged_dir_ && !staged_dir_.empty()) {
    return true;  // cvar path: used in place, no staging
  }
  const std::filesystem::path target = PrebuildCacheRoot(cache_root, abi_tag, id_);
  std::error_code ec;
  if (std::filesystem::is_regular_file(target / "index.tsv", ec)) {
    staged_dir_ = target;  // staged by an earlier launch of this build
    return true;
  }
  std::filesystem::path staging = target;
  staging += fmt::format(".tmp-{}", getpid());
  std::filesystem::remove_all(staging, ec);
  if (!CloneOrCopy(source_dir_, staging)) {
    std::filesystem::remove_all(staging, ec);
    REXLOG_WARN("[shader-prebuild] could not stage {} into {}",
                rex::path_to_utf8(source_dir_), rex::path_to_utf8(target));
    return false;
  }
  std::filesystem::rename(staging, target, ec);
  if (ec) {
    // Another process may have completed the same content-addressed staging.
    std::filesystem::remove_all(staging, ec);
    ec.clear();
    if (!std::filesystem::is_regular_file(target / "index.tsv", ec)) return false;
  }
  staged_dir_ = target;
  return true;
}

bool ShaderPrebuild::LoadIndex() {
  std::FILE* f =
      std::fopen((staged_dir_ / "index.tsv").string().c_str(), "rb");
  if (!f) {
    return false;
  }
  char line[1024];
  bool any = false;
  while (std::fgets(line, sizeof(line), f)) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
      s.pop_back();
    }
    if (s.empty()) {
      continue;
    }
    const size_t t1 = s.find('\t');
    const size_t t2 = t1 == std::string::npos ? t1 : s.find('\t', t1 + 1);
    const size_t t3 = t2 == std::string::npos ? t2 : s.find('\t', t2 + 1);
    if (t2 == std::string::npos) {
      continue;
    }
    const std::string kind = s.substr(0, t1);
    if (kind == "shader") {
      if (t3 == std::string::npos) {
        continue;
      }
      ShaderEntry e;
      e.file = s.substr(t1 + 1, t2 - t1 - 1);
      e.vertex = s.substr(t2 + 1, t3 - t2 - 1) == "vs";
      e.entry = s.substr(t3 + 1);
      shaders_[e.file] = std::move(e);
    } else if (kind == "archive") {
      archives_[s.substr(t1 + 1, t2 - t1 - 1)].push_back(s.substr(t2 + 1));
    }
    any = true;
  }
  std::fclose(f);
  return any && (!shaders_.empty() || !archives_.empty());
}

bool ShaderPrebuild::LookupLibrary(bool vertex, uint64_t ucode_hash,
                                   uint64_t modification,
                                   MTL::Library** library_out,
                                   MTL::Function** function_out,
                                   std::string* entry_out) {
  if (!enabled()) {
    return false;
  }
  const std::string key =
      fmt::format("{}_{:016X}_{:X}.metallib", vertex ? "vs" : "ps", ucode_hash,
                  modification);
  const auto it = shaders_.find(key);
  if (it == shaders_.end()) {
    return false;
  }
  const ShaderEntry& e = it->second;
  std::vector<uint8_t> bytes;
  if (!ReadFileBytes(staged_dir_ / e.file, bytes) || bytes.empty()) {
    REXLOG_WARN("[shader-prebuild] {} failed to read", e.file);
    return false;
  }
  NS::Error* error = nullptr;
  dispatch_data_t data = dispatch_data_create(
      bytes.data(), bytes.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  MTL::Library* library = device_->newLibrary(data, &error);
  dispatch_release(data);
  if (!library) {
    REXLOG_WARN("[shader-prebuild] {} failed to load: {}",
                e.file, error ? error->localizedDescription()->utf8String()
                              : "unknown error");
    return false;
  }
  NS::String* entry_name = NS::String::string(e.entry.c_str(), NS::UTF8StringEncoding);
  MTL::Function* function = library->newFunction(entry_name);
  if (!function) {
    REXLOG_WARN("[shader-prebuild] {} has no entry {}", e.file, e.entry);
    library->release();
    return false;
  }
  *library_out = library;
  *function_out = function;
  *entry_out = e.entry;
  lookup_hits_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool ShaderPrebuild::AllowExternal() {
#if defined(REX_APPSTORE_MODE) && REX_APPSTORE_MODE
  return false;
#else
  return REXCVAR_GET(metal_allow_external_prebuild);
#endif
}

std::string ShaderPrebuild::SourceFunctionName(bool vertex, const std::string& source) {
  return fmt::format("{}_{:016X}", vertex ? "vs" : "ps",
                     XXH3_64bits(source.data(), source.size()));
}

uint32_t ShaderPrebuild::ManifestMslWave(const std::vector<uint8_t>& manifest) {
  const std::string_view text(reinterpret_cast<const char*>(manifest.data()), manifest.size());
  const size_t key = text.find("\"msl_wave\"");
  if (key == std::string_view::npos) {
    return 0;
  }
  size_t i = text.find_first_not_of(" \t\r\n:", key + 10);
  uint32_t wave = 0;
  for (; i < text.size() && text[i] >= '0' && text[i] <= '9' && wave < 1000; ++i) {
    wave = wave * 10 + uint32_t(text[i] - '0');
  }
  return wave;
}

std::string ShaderPrebuild::TitleArchiveName(uint32_t title_id, const std::string& gpu_arch) {
  return fmt::format("{:08X}.{}.binarchive", title_id, gpu_arch);
}

std::string ShaderPrebuild::GpuArchName(MTL::Device* device) {
  if (!device) {
    return {};
  }
  if (__builtin_available(macOS 14.0, iOS 17.0, *)) {
    MTL::Architecture* architecture = device->architecture();
    NS::String* name = architecture ? architecture->name() : nullptr;
    if (name) {
      return name->utf8String();
    }
  }
  return {};  // e.g. the iOS Simulator (no architecture)
}

std::string ShaderPrebuild::LoadTitlePrebuild(uint32_t title_id, const MetaReader& read_meta,
                                              const std::filesystem::path& cache_root,
                                              const std::string& abi_tag) {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  struct PoolRelease {
    NS::AutoreleasePool* pool;
    ~PoolRelease() { pool->release(); }
  } pool_release{pool};
  const std::filesystem::path exe = rex::filesystem::GetExecutableFolder();
  std::string where;  // where the last read found its file (for the logs)
  // The mounted .m360's meta/shader_prebuild first, then the shipped folders.
  auto read = [&](const std::string& name) -> std::optional<std::vector<uint8_t>> {
    if (read_meta) {
      if (std::optional<std::vector<uint8_t>> bytes = read_meta("shader_prebuild/" + name);
          bytes && !bytes->empty()) {
        where = "meta/shader_prebuild";
        return bytes;
      }
    }
    for (const std::filesystem::path& dir :
         {exe / "shader_prebuild", exe.parent_path() / "Resources" / "shader_prebuild"}) {
      std::vector<uint8_t> bytes;
      if (ReadFileBytes(dir / name, bytes) && !bytes.empty()) {
        where = rex::path_to_utf8(dir);
        return bytes;
      }
    }
    return std::nullopt;
  };
  const std::string tid = fmt::format("{:08X}", title_id);

  // Level 1: the universal AIR library, loaded from memory.
  std::optional<std::vector<uint8_t>> library_bytes = read(tid + ".ios.metallib");
  if (!library_bytes) {
    return {};
  }
  const size_t library_size = library_bytes->size();
  const std::string library_where = where;
  // Keys the staged archive: the manifest records every artifact's size and hash.
  const std::optional<std::vector<uint8_t>> manifest = read(tid + ".ios-prebuild.json");
  const std::string content_id = ContentId(manifest ? *manifest : *library_bytes);
  NS::Error* error = nullptr;
  // The data owns the bytes (no second copy of a library that can be ~100 MB).
  auto* owned = new std::vector<uint8_t>(std::move(*library_bytes));
  dispatch_data_t data =
      dispatch_data_create(owned->data(), owned->size(), nullptr, ^{ delete owned; });
  MTL::Library* library = device_->newLibrary(data, &error);
  dispatch_release(data);
  if (!library) {
    REXLOG_WARN("[shader-prebuild] embedded iOS metallib {}/{}.ios.metallib rejected ({}); "
                "translations compile at runtime",
                library_where, tid, error ? error->localizedDescription()->utf8String() : "unknown error");
    return {};
  }
  NS::Array* names = library->functionNames();
  for (NS::UInteger i = 0; names && i < names->count(); ++i) {
    title_functions_.insert(static_cast<NS::String*>(names->object(i))->utf8String());
  }
  title_library_ = library;
  title_msl_wave_ = manifest ? ManifestMslWave(*manifest) : 0;
  REXLOG_INFO("[shader-prebuild] loaded embedded iOS metallib {}/{}.ios.metallib "
              "({} functions, {} bytes, MSL wave {}, skipping MSL->AIR compile)",
              library_where, tid, title_functions_.size(), library_size, title_msl_wave_);

  // Level 2: this GPU's binary archive. Metal needs a file, so it is staged once into the
  // cache: content-addressed by the manifest (sizes and hashes), written atomically.
  const std::string arch = GpuArchName(device_);
  if (arch.empty()) {
    REXLOG_INFO("[shader-prebuild] GPU architecture unknown: Level 1 metallib only");
    return content_id;
  }
  const std::string archive_name = TitleArchiveName(title_id, arch);
  const std::filesystem::path staged =
      PrebuildCacheRoot(cache_root, abi_tag, tid + "-" + content_id) / archive_name;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(staged, ec)) {
    std::optional<std::vector<uint8_t>> archive_bytes = read(archive_name);
    if (!archive_bytes) {
      REXLOG_INFO("[shader-prebuild] no {} shipped for this GPU: Level 1 metallib only",
                  archive_name);
      return content_id;
    }
    std::filesystem::create_directories(staged.parent_path(), ec);
    std::filesystem::path tmp = staged;
    tmp += fmt::format(".tmp-{}", getpid());
    bool staged_ok = WriteFile(tmp, archive_bytes->data(), archive_bytes->size());
    if (staged_ok) {
      std::filesystem::rename(tmp, staged, ec);
      staged_ok = !ec;
    }
    if (!staged_ok) {
      std::filesystem::remove(tmp, ec);
      REXLOG_WARN("[shader-prebuild] could not stage {}: Level 1 metallib only",
                  rex::path_to_utf8(staged));
      return content_id;
    }
  }
  // A device that cannot read it (another GPU, a future driver) falls back to Level 1.
  MTL::BinaryArchiveDescriptor* desc = MTL::BinaryArchiveDescriptor::alloc()->init();
  desc->setUrl(NS::URL::fileURLWithPath(
      NS::String::string(staged.string().c_str(), NS::UTF8StringEncoding)));
  NS::Error* archive_error = nullptr;
  MTL::BinaryArchive* archive = nullptr;
  std::string exception_what;
  try {  // Metal can throw std::bad_alloc here under memory pressure
    archive = device_->newBinaryArchive(desc, &archive_error);
  } catch (const std::exception& e) {
    exception_what = e.what();
  } catch (...) {
    exception_what = "unknown C++ exception";
  }
  desc->release();
  if (!archive) {
    REXLOG_WARN("[shader-prebuild] embedded iOS binary archive {} rejected ({}): Level 1 "
                "metallib only",
                archive_name,
                !exception_what.empty()
                    ? exception_what
                    : (archive_error ? archive_error->localizedDescription()->utf8String()
                                     : "unknown error"));
    return content_id;
  }
  archive->release();
  for (const char* set : kTitleArchiveSets) {
    archives_[set].push_back(staged.string());
  }
  REXLOG_INFO("[shader-prebuild] loaded embedded iOS binary archive {} from {} "
              "({} bytes, GPU {})",
              archive_name, where, std::filesystem::file_size(staged, ec), arch);
  return content_id;
}

bool ShaderPrebuild::LookupSource(bool vertex, const std::string& source,
                                  MTL::Library** library_out, MTL::Function** function_out) {
  if (!enabled() || !title_library_) {
    return false;
  }
  const std::string name = SourceFunctionName(vertex, source);
  if (!title_functions_.count(name)) {
    return false;
  }
  MTL::Function* function =
      title_library_->newFunction(NS::String::string(name.c_str(), NS::UTF8StringEncoding));
  if (!function) {
    return false;
  }
  title_library_->retain();
  *library_out = title_library_;
  *function_out = function;
  lookup_hits_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

std::vector<std::filesystem::path> ShaderPrebuild::ArchivesForSet(
    const std::string& set_suffix) const {
  std::vector<std::filesystem::path> out;
  if (!enabled()) {
    return out;
  }
  const auto it = archives_.find(set_suffix);
  if (it != archives_.end()) {
    for (const std::string& file : it->second) {
      out.push_back(staged_dir_ / file);
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Producer (metal_shader_prebuild_out)
// ---------------------------------------------------------------------------
namespace {
struct PrebuildOut {
  std::mutex mutex;
  std::filesystem::path dir;
  std::vector<std::string> shader_lines;  // index.tsv "shader" lines
  uint64_t failures = 0;
};
PrebuildOut& Out() {
  static PrebuildOut out;
  return out;
}
}  // namespace

bool PrebuildOutEnabled() {
  static const bool on = [] {
    const std::string& dir = REXCVAR_GET(metal_shader_prebuild_out);
    if (dir.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    Out().dir = dir;
    REXLOG_INFO("[shader-prebuild] writing a prebuild to {}{}", dir, ec ? " (create failed: " + ec.message() + ")" : "");
    return !ec;
  }();
  return on;
}

bool PrebuildOutSucceeded() {
  return g_prebuild_out_succeeded.load(std::memory_order_acquire);
}

void PrebuildOutAddShader(bool vertex, uint64_t ucode_hash, uint64_t modification, const std::string& entry,
                          const std::vector<uint8_t>& bytes) {
  if (!PrebuildOutEnabled()) return;
  const std::string file =
      fmt::format("{}_{:016X}_{:X}.metallib", vertex ? "vs" : "ps", ucode_hash, modification);
  PrebuildOut& out = Out();
  std::lock_guard<std::mutex> lock(out.mutex);
  if (bytes.empty()) {
    ++out.failures;
    return;
  }
  const bool ok = WriteFile(out.dir / file, bytes.data(), bytes.size());
  if (!ok) {
    ++out.failures;
    return;
  }
  // Sizes go on their own "size" lines (the reader skips them): they only feed the index's content id.
  out.shader_lines.push_back(fmt::format("shader\t{}\t{}\t{}\nsize\t{}\t{}\n", file, vertex ? "vs" : "ps", entry,
                                         file, bytes.size()));
}

bool PrebuildOutFinish(const std::vector<std::pair<std::string, std::filesystem::path>>& archive_sets) {
  if (!PrebuildOutEnabled()) return false;
  PrebuildOut& out = Out();
  std::lock_guard<std::mutex> lock(out.mutex);
  std::string index;
  std::sort(out.shader_lines.begin(), out.shader_lines.end());
  out.shader_lines.erase(std::unique(out.shader_lines.begin(), out.shader_lines.end()), out.shader_lines.end());
  for (const std::string& line : out.shader_lines) index += line;
  size_t archives = 0;
  for (const auto& [suffix, prefix] : archive_sets) {
    // This run's segments, oldest first (<prefix>.segNNNNNN[.full].binarchive).
    const std::string seg = prefix.filename().string() + ".seg";
    std::vector<std::filesystem::path> segments;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(prefix.parent_path(), ec)) {
      const std::string name = entry.path().filename().string();
      if (name.compare(0, seg.size(), seg) == 0 && name.size() > 11 &&
          name.compare(name.size() - 11, 11, ".binarchive") == 0) {
        segments.push_back(entry.path());
      }
    }
    std::sort(segments.begin(), segments.end());
    for (const std::filesystem::path& from : segments) {
      const std::string file = fmt::format("{}.{}.binarchive", suffix, ++archives);
      std::error_code copy_ec;
      std::filesystem::copy_file(from, out.dir / file, std::filesystem::copy_options::overwrite_existing, copy_ec);
      if (copy_ec) {
        ++out.failures;
        continue;
      }
      index += fmt::format("archive\t{}\t{}\nsize\t{}\t{}\n", suffix, file, file,
                           std::filesystem::file_size(out.dir / file, copy_ec));
    }
  }
  if (out.shader_lines.empty() && archives == 0) ++out.failures;
  const bool ok = WriteFile(out.dir / "index.tsv", index.data(), index.size()) && out.failures == 0;
  g_prebuild_out_succeeded.store(ok, std::memory_order_release);
  if (!ok) {
    std::error_code ec;
    std::filesystem::remove(out.dir / "index.tsv", ec);
  }
  REXLOG_INFO("[shader-prebuild] wrote {}: {} shaders, {} archive segments, {} failures", out.dir.string(),
              out.shader_lines.size(), archives, out.failures);
  return ok;
}

}  // namespace metal
}  // namespace gpu
}  // namespace rex
