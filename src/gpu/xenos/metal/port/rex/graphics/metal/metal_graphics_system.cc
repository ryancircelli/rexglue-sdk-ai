// SPDX-License-Identifier: BSD-3-Clause
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <sys/event.h>
#include "rex/graphics/metal/metal_graphics_system.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <vector>
#include <format>
#include <future>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <unistd.h>

#include <rex/chrono.h>
#include <rex/kernel/savepoint.h>
#include <rex/stream.h>
#include <rex/logging/log_category.h>
#include <rex/string/text.h>

#include "gpu/xenos/vblank_pacing.h"
#include <rex/swap_fence_pacer.h>
#include "rex/graphics/metal/metal_command_processor.h"
#include "rex/graphics/metal/metal_frame_dump.h"
#include "rex/graphics/metal/metal_frame_log.h"
#include "rex/graphics/metal/metal_pipeline_cache.h"
#include "rex/graphics/metal/metal_render_target_cache.h"
#include "rex/graphics/metal/metal_savepoint.h"
#include "rex/graphics/metal/metal_texture_cache.h"
#include "rex/graphics/metal/metal_vsync_lock.h"
#include "rex/ui/metal/metal_provider.h"
#include "rex/ui/metal/metal_test_control.h"

namespace rex::gpu::v10::metal {

namespace {

// The GPU part of a save point (rex/kernel/savepoint.h). The kernel holds graphics interrupts.
bool SavepointHook(void* gfx, int op, std::vector<u8>& state, std::vector<u8>& gpu_pages) {
  auto* graphics = static_cast<MetalGraphicsSystem*>(gfx);
  auto* cp = static_cast<MetalCommandProcessor*>(graphics->command_processor());
  if (!cp) {
    return false;
  }
  auto& regs = graphics->register_file()->values;
  constexpr size_t kSwapBytes = 9 * sizeof(uint32_t);
  if (op == 0) {
    if (!PrepareSavepointCapture(*cp)) {
      return false;
    }
    std::vector<uint8_t> ring(256);
    ::rex::stream::ByteStream ring_stream(ring.data(), ring.size());
    if (!cp->Save(&ring_stream)) {
      return false;
    }
    const uint32_t ring_len = uint32_t(ring_stream.offset());
    state.resize(4 + ring_len + sizeof(regs) + kSwapBytes);
    uint8_t* out = state.data();
    std::memcpy(out, &ring_len, 4);
    std::memcpy(out + 4, ring.data(), ring_len);
    std::memcpy(out + 4 + ring_len, regs, sizeof(regs));
    std::memcpy(out + 4 + ring_len + sizeof(regs), cp->last_swap(), kSwapBytes);
    auto* sm = cp->shared_memory();
    const auto* gpu = static_cast<const uint8_t*>(sm->GetBuffer()->contents());
    gpu_pages.clear();
    for (auto [address, size] : sm->GpuWrittenRanges()) {
      const size_t at = gpu_pages.size();
      gpu_pages.resize(at + 8 + size);
      std::memcpy(gpu_pages.data() + at, &address, 4);
      std::memcpy(gpu_pages.data() + at + 4, &size, 4);
      std::memcpy(gpu_pages.data() + at + 8, gpu + address, size);
    }
    return true;
  }
  if (op != 1 && op != 2) {
    return false;
  }
  // Before guest threads run again: ring state and register file, GPU-only pages, then the saved
  // frame on screen.
  uint32_t ring_len = 0;
  if (state.size() < 4) {
    return false;
  }
  std::memcpy(&ring_len, state.data(), 4);
  if (state.size() != 4 + size_t(ring_len) + sizeof(regs) + kSwapBytes) {
    return false;
  }
  const bool launch_load = op == 2;
  // A load in the same process runs on the worker thread at its safe point: no pause needed.
  const bool on_worker = cp->OnWorkerThread();
  if (on_worker ? !cp->DrainForCheckpoint()
                : !cp->PauseForCheckpoint(!launch_load)) {
    return false;
  }
  ::rex::stream::ByteStream ring_stream(state.data() + 4, ring_len);
  const bool ok = cp->Restore(&ring_stream);
  std::memcpy(regs, state.data() + 4 + ring_len, sizeof(regs));
  // First on the worker: no draw may reuse bindings made from the registers after the save.
  cp->CallInThread([cp] { cp->OnRegistersRestoredExternally(); });
  // The callbacks below are queued while the worker is still held and waited for at the end:
  // restored guest threads must not run before them (the page copy would overwrite their writes).
  cp->CallInThread([cp] { cp->InvalidateGpuMemory(); });
  // Pages only the GPU copy held current go back there (guest memory keeps the CPU's view).
  cp->CallInThread([cp, gpu_pages = std::move(gpu_pages)] {
    auto* sm = cp->shared_memory();
    auto* gpu = static_cast<uint8_t*>(sm->GetBuffer()->contents());
    for (size_t at = 0; at + 8 <= gpu_pages.size();) {
      uint32_t address, size;
      std::memcpy(&address, &gpu_pages[at], 4);
      std::memcpy(&size, &gpu_pages[at + 4], 4);
      if (at + 8 + size > gpu_pages.size() || u64(address) + size > SharedMemory::kBufferSize) {
        break;
      }
      std::memcpy(gpu + address, &gpu_pages[at + 8], size);
      sm->RangeWrittenByGpu(address, size);
      at += 8 + size;
    }
  });
  uint32_t swap[9];
  std::memcpy(swap, state.data() + 4 + ring_len + sizeof(regs), kSwapBytes);
  if (swap[0]) {
    // The swap reads fetch constant 0 as it was at that swap; later draws in the frame changed it.
    cp->CallInThread([cp, swap, rv = &regs[0]] {
      uint32_t now[6];
      std::memcpy(now, &rv[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], sizeof now);
      std::memcpy(&rv[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], &swap[3], sizeof now);
      static_cast<CommandProcessor*>(cp)->IssueSwap(swap[0], swap[1], swap[2]);
      std::memcpy(&rv[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], now, sizeof now);
    });
  }
  auto done = std::make_shared<std::promise<void>>();
  std::future<void> finished = done->get_future();
  cp->CallInThread([done] { done->set_value(); });
  if (on_worker) {
    cp->ServicePendingFunctions();
  } else {
    cp->ResumeFromCheckpoint();
  }
  if (finished.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
    REXGPU_ERROR("[savepoint] restore callbacks did not run on the command processor within 60 s");
    return false;
  }
  return ok;
}

}  // namespace

MetalGraphicsSystem::MetalGraphicsSystem() : XenosSettings() {}
MetalGraphicsSystem::~MetalGraphicsSystem() { Shutdown(); }

bool MetalGraphicsSystem::IsAvailable() { return MetalProvider::IsMetalAPIAvailable(); }
void MetalGraphicsSystem::SetGraphicsSettings(GraphicsSettings* settings) {
  provided_settings_ = settings;
}

Result<void> MetalGraphicsSystem::Initialize(IDriverContext& context) {
  if (settings_) return Ok();
  if (auto registered = context.GetSettingsRegistry().Register(*this); !registered) {
    return Err(ErrorCategory::kConfig,
               std::format("gpu.xenos settings: {}", registered.error().message));
  }
  settings_ = &context.GetSettingsRegistry();
  graphics_settings_ = provided_settings_;
  return Ok();
}

void MetalGraphicsSystem::Shutdown() {
  DetachTitle();
  presentation_.reset();
  provider_.reset();
  if (settings_) {
    graphics_settings_ = nullptr;
    settings_->Unregister(*this);
    settings_ = nullptr;
  }
}

void MetalGraphicsSystem::CreateProvider(bool with_presentation) {
  provider_ = MetalProvider::Create();
}

Result<void> MetalGraphicsSystem::SetSurface(const NativeWindow& window) {
  CreateProvider(true);
  if (!provider_) return Err(ErrorCategory::kRuntime, "Unable to create Metal provider");
  presentation_ = XenosPresentation::Create(
      window, *provider_, *this,
      [this](bool is_responsible, [[maybe_unused]] bool statically_from_ui_thread) {
        REXGPU_FATAL("Metal graphics device lost");
      });
  if (!presentation_) {
    provider_.reset();
    return Err(ErrorCategory::kRuntime, "Unable to create Metal presenter");
  }
  // Wake the present loop for each requested paint (it otherwise waits up to 100 ms for a swap).
  presentation_->SetPaintRequestHandler([this] { NotifySwap(); });
  return Ok();
}

namespace {
// [shader-prep] metal_shader_prep=1|<status.json> (REX_METAL_SHADER_PREP): a headless shader preparation run.
// Shader storage init (queued on the command processor thread just before) loads the stored shader and pipeline
// lists and the shader seed and queues the warm-up. This waits, on the title-attach thread so the guest never
// starts, until every warm-up queue stays empty, saves the archives and shader storage (and, with
// metal_shader_prebuild_out, the prebuild), writes the status file and exits.
[[noreturn]] void RunShaderPrep(MetalCommandProcessor* cp, bool storage_queued,
                               const std::function<void()>& before_exit) {
  const std::string target = REXCVAR_GET(metal_shader_prep);
  const std::filesystem::path status_path =
      target.size() > 5 && target.ends_with(".json") ? std::filesystem::path(target) : std::filesystem::path();
  const double timeout_s = REXCVAR_GET(metal_shader_prep_timeout_s);  // guard only
  MetalPipelineCache* cache = nullptr;  // created by the command processor thread; read after storage init
  const auto start = std::chrono::steady_clock::now();
  auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
  struct Pending {
    readiness::Background bg;
    uint32_t xfer = 0, tile = 0, rtt = 0;
    uint32_t total() const {
      return bg.pipelines_pending + bg.ns_pending + bg.ns_spec_pending + xfer + tile + rtt + bg.warmup_pending;
    }
  };
  auto sample = [&] {
    Pending p;
    if (cache) p.bg = cache->ReadinessBackground();
    if (cp->render_target_cache()) {
      p.xfer = cp->render_target_cache()->XferPrewarmPending();
      p.tile = cp->render_target_cache()->TileResolvePrewarmPending();
    }
    if (cp->texture_cache()) p.rtt = cp->texture_cache()->RttPrewarmPending();
    return p;
  };
  auto write_status = [&](const char* phase, const Pending& p, bool done, bool ok) {
    if (status_path.empty()) return;
    const std::string json = std::format(
        "{{\"phase\":\"{}\",\"done\":{},\"ok\":{},\"seconds\":{:.2f},\"pid\":{},"
        "\"pending\":{{\"pipelines\":{},\"native_shaders\":{},\"ns_spec\":{},\"xfer\":{},\"tile\":{},"
        "\"rtt\":{}}},{}}}\n",
        phase, done, ok, seconds(), int(getpid()), p.bg.pipelines_pending, p.bg.ns_pending, p.bg.ns_spec_pending,
        p.xfer, p.tile, p.rtt, cache ? cache->ShaderPrepCountsJson() : std::string("\"no_cache\":true"));
    std::filesystem::path tmp = status_path;
    tmp += ".tmp";
    if (FILE* f = std::fopen(tmp.c_str(), "w")) {
      std::fwrite(json.data(), 1, json.size(), f);
      std::fclose(f);
      std::error_code ec;
      std::filesystem::rename(tmp, status_path, ec);
    }
  };
  auto fail_timeout = [&] {
    Pending p;
    write_status("done", p, true, false);
    before_exit();
    rex::log::Flush();
    std::_Exit(3);
  };
  if (!storage_queued) {
    REXGPU_ERROR("[shader-prep] storage initialization was not queued (cache root empty or store_shaders disabled)");
    fail_timeout();
  }
  auto on_cp_thread = [&](std::function<void()> fn) {
    std::atomic<bool> done{false};
    cp->CallInThread([&] {
      fn();
      done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire)) {
      if (seconds() > timeout_s) {
        REXGPU_ERROR("[shader-prep] timed out waiting for command processor initialization");
        fail_timeout();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  };
  REXGPU_INFO("[shader-prep] headless shader preparation: the guest is not started (status {})",
              status_path.empty() ? std::string("log only") : status_path.string());
  on_cp_thread([] {});  // storage init (queued before this) has started
  while (!cp->shader_storage_ready()) {
    if (seconds() > timeout_s) {
      REXGPU_ERROR("[shader-prep] timed out waiting for shader storage initialization");
      fail_timeout();
    }
    Pending p;
    write_status("init", p, false, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  cache = cp->pipeline_cache();
  // Work hands over between queues (a created pipeline queues its shader for optimization, ...), so idle must
  // hold across a settle window before it counts; the timeout is a guard.
  constexpr double kSettleS = 0.5;
  double idle_since = -1.0, last_write = -1.0;
  bool timed_out = false;
  Pending last;
  for (;;) {
    last = sample();
    const double now = seconds();
    if (now - last_write >= 0.25) {
      write_status("warm-up", last, false, true);
      last_write = now;
    }
    if (now > timeout_s) {
      timed_out = true;
      break;
    }
    if (last.total() == 0) {
      if (idle_since < 0) idle_since = now;
      if (now - idle_since >= kSettleS) break;
    } else {
      idle_since = -1.0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  REXGPU_INFO("[shader-prep] queues {} after {:.2f}s; saving the binary archives and shader storage",
              timed_out ? "NOT drained (timeout)" : "drained", seconds());
  write_status("saving", last, false, !timed_out);
  // On timeout, worker queues may still be using the cache and prebuild writer.
  // The process exits below, so leave them intact rather than tearing them down
  // underneath those workers or publishing a partial prebuild index.
  if (cache && !timed_out) on_cp_thread([cache] { cache->ShutdownShaderStorage(); });
  const bool prebuild_ok = !PrebuildOutEnabled() || PrebuildOutSucceeded();
  const bool ok = !timed_out && prebuild_ok;
  REXGPU_INFO("[shader-prep] done in {:.2f}s (ok {})", seconds(), ok);
  write_status("done", last, true, ok);
  before_exit();
  REXGPU_INFO("Title terminated; hard-exiting process.");
  rex::log::Flush();
  std::_Exit(ok ? 0 : 3);
}
}  // namespace

Result<void> MetalGraphicsSystem::AttachTitle(
    const TitleInfo& info, IPhysicalMemory& memory, IPhysicalWriteWatch& watch,
    IGuestInterrupts& interrupts) {
  if (!settings_) return Err(ErrorCategory::kRuntime, "AttachTitle needs Initialize first");
  title_info_ = info;
  physical_memory_ = &memory;
  write_watch_ = &watch;
  guest_interrupts_ = &interrupts;
  if (!provider_) CreateProvider(false);

  command_processor_ = CreateCommandProcessor();
  if (command_processor_) {
    command_processor_->SetSafePointHook(rex::kernel::savepoint::AtSafePoint);
  }
  if (!command_processor_ || !command_processor_->Initialize()) {
    return Err(ErrorCategory::kRuntime, "Unable to initialize Metal command processor");
  }
  attached_.store(this, std::memory_order_release);
  const std::string effect = rex::string::utf8_lower_ascii(swap_post_effect.Get());
  command_processor_->SetDesiredSwapPostEffect(
      effect == "fxaa" ? CommandProcessor::SwapPostEffect::kFxaa
                       : effect == "fxaa_extreme" ? CommandProcessor::SwapPostEffect::kFxaaExtreme
                                                  : CommandProcessor::SwapPostEffect::kNone);

  vsync_worker_running_ = true;
  auto thread = guest_interrupts_->StartHostThread("GPU VSync", [this](const std::stop_token&) {
    const f64 refresh_rate_hz = std::max(1.0, static_cast<f64>(title_info_.video_mode.refresh_rate));
    const u64 guest_tick_frequency = Clock::GetGuestTickFrequency();
    const u64 vsync_interval_ticks = std::max(
        static_cast<u64>(1),
        static_cast<u64>(static_cast<f64>(guest_tick_frequency) / refresh_rate_hz));
    const u64 no_vsync_interval_ticks = std::max(static_cast<u64>(1), guest_tick_frequency / 1000);
    const f64 nanoseconds_per_tick = 1e9 / static_cast<f64>(guest_tick_frequency);
    constexpr std::chrono::milliseconds kLongestSleep{50};
    u64 last_frame_time = Clock::QueryGuestTickCount();
    // Precise wakes: macOS coalesces plain sleeps and even mach_wait_until (~200 ms under App Nap
    // or background QoS / taskpolicy -c background), which starves guests waiting on VBlank.
    // Combine time-constraint policy with a NOTE_CRITICAL kqueue timer so 60 Hz VBlanks stay
    // accurate under foreground, background, and Low Power Mode without busy-spinning.
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    const int kq = kqueue();
    ScopeGuard close_kq([kq] {
      if (kq >= 0) close(kq);
    });
    {
      const f64 ns_to_abs = static_cast<f64>(tb.denom) / static_cast<f64>(tb.numer);
      thread_time_constraint_policy_data_t policy;
      policy.period = static_cast<u32>(1e9 / refresh_rate_hz * ns_to_abs);
      policy.computation = static_cast<u32>(500e3 * ns_to_abs);
      policy.constraint = static_cast<u32>(2e6 * ns_to_abs);
      policy.preemptible = 1;
      const kern_return_t kr = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                                                 reinterpret_cast<thread_policy_t>(&policy),
                                                 THREAD_TIME_CONSTRAINT_POLICY_COUNT);
      if (kr != KERN_SUCCESS) REXGPU_WARN("[vsync] time-constraint policy failed ({})", static_cast<int>(kr));
    }
    REXGPU_INFO("[vsync] vblank worker: guest {:.2f} Hz, {} ticks per vblank", refresh_rate_hz,
                vsync_interval_ticks);
    while (vsync_worker_running_) {
      const bool vsync = IsVSyncEnabled();
      vsync_lock::SetSuspended(!vsync || Clock::IsFrameLocked());  // frame lock: no display phase lock
      const i64 correction_ns = vsync_lock::TakeCorrectionNs();
      if (correction_ns && vsync) {
        last_frame_time += static_cast<u64>(static_cast<i64>(
            std::llround(static_cast<f64>(correction_ns) / nanoseconds_per_tick)));
      }
      const u64 interval_ticks = vsync ? vsync_interval_ticks : no_vsync_interval_ticks;
      DeliverVblanks(
          Clock::QueryGuestTickCount(), last_frame_time, interval_ticks, kMaxVblankCatchUp,
          [this] {
            const f64 before = vsync_lock::NowSeconds();
            MarkVblank();
            vsync_lock::NoteVblank(before);
          },
          [this] { return vsync_worker_running_.load(); });
      const u64 current_time = Clock::QueryGuestTickCount();
      const u64 next_time = last_frame_time + interval_ticks;
      const u64 remaining_ticks = next_time > current_time ? next_time - current_time : 0;
      const f64 wait_ns = std::min(static_cast<f64>(remaining_ticks) * nanoseconds_per_tick,
                                   static_cast<f64>(kLongestSleep.count()) * 1e6);
      if (wait_ns > 0) {
        bool waited = false;
        if (kq >= 0) {
          struct kevent64_s ev{};
          ev.ident = 1;
          ev.filter = EVFILT_TIMER;
          ev.flags = EV_ADD | EV_ONESHOT;
          ev.fflags = NOTE_CRITICAL | NOTE_NSECONDS;
          ev.data = std::max<int64_t>(1, static_cast<int64_t>(std::llround(wait_ns)));
          struct kevent64_s out{};
          waited = (kevent64(kq, &ev, 1, &out, 1, 0, nullptr) >= 0 || errno == EINTR);
        }
        if (!waited) {
          mach_wait_until(mach_absolute_time() +
                          static_cast<u64>(wait_ns * static_cast<f64>(tb.denom) / static_cast<f64>(tb.numer)));
        }
      }
    }
  });
  if (!thread) {
    vsync_worker_running_ = false;
    return Err(ErrorCategory::kRuntime,
               std::format("Unable to start the vsync thread, {}", thread.error().message));
  }
  vsync_worker_thread_ = std::move(*thread);

  frame_log::Initialize();
  frame_log::Warmup(store_shaders.Get());
  StartFrameDump(GetHostPresenter(), info.title_id);
  StartMetalTestControl(GetHostPresenter());
  rex::kernel::savepoint::SetGraphicsHook(this, SavepointHook);
  const std::filesystem::path cache_root = REX_PATHS().cache_root.Get();
  const bool shader_storage_queued = !cache_root.empty() && store_shaders.Get();
  if (shader_storage_queued) {
    command_processor_->CallInThread(
        [this, cache_root] { command_processor_->InitializeShaderStorage(cache_root, title_info_.title_id, false); });
  }
  if (const std::string& prep = REXCVAR_GET(metal_shader_prep); !prep.empty() && prep != "0") {
    RunShaderPrep(static_cast<MetalCommandProcessor*>(command_processor_.get()), shader_storage_queued,
                  [this] { PrepareForHardExit(); });
  }
  return Ok();
}

void MetalGraphicsSystem::DetachTitle() {
  rex::kernel::savepoint::SetGraphicsHook(nullptr, nullptr);
  attached_.store(nullptr, std::memory_order_release);
  StopFrameDump(GetHostPresenter());
  vsync_worker_running_ = false;
  vsync_worker_thread_ = ScopeGuard();
  if (command_processor_) {
    command_processor_->Shutdown();
    command_processor_.reset();
  }
  physical_memory_ = nullptr;
  write_watch_ = nullptr;
  guest_interrupts_ = nullptr;
}

void MetalGraphicsSystem::PrepareForHardExit() { StopFrameDump(GetHostPresenter()); }

std::unique_ptr<CommandProcessor> MetalGraphicsSystem::CreateCommandProcessor() {
  return std::make_unique<MetalCommandProcessor>(
      this, title_info_, *physical_memory_, *write_watch_, *guest_interrupts_);
}

FrameStatus MetalGraphicsSystem::WaitForFrame(u32 timeout_ms) {
  std::unique_lock lock(frame_mutex_);
  frame_signal_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [this] { return swap_count_ != swap_seen_; });
  FrameStatus status;
  status.new_frame = swap_count_ != swap_seen_;
  swap_seen_ = swap_count_;
  return status;
}

void MetalGraphicsSystem::NotifySwap() {
  {
    std::lock_guard lock(frame_mutex_);
    ++swap_count_;
  }
  frame_signal_.notify_all();
}

void MetalGraphicsSystem::MarkVblank() {
  if (command_processor_) command_processor_->CallInThread([this] { command_processor_->increment_counter(); });
  DispatchInterruptCallback(0, 2);
  rex::SwapFencePacer::Instance().OnVblank();
}

void MetalGraphicsSystem::DispatchInterruptCallback(u32 source, u32 cpu) {
  if (auto raised = guest_interrupts_->RaiseGraphicsInterrupt(source, cpu); !raised) {
    REXGPU_ERROR("Graphics interrupt refused, {}", raised.error().message);
  }
}

bool MetalGraphicsSystem::IsVSyncEnabled() const {
  return graphics_settings_ ? graphics_settings_->vsync.Get() : true;
}

void MetalGraphicsSystem::ResizeSurface(u32 width, u32 height) {
  if (presentation_) presentation_->Resize(width, height);
}
bool MetalGraphicsSystem::BeginPresent() { return presentation_ && presentation_->ConnectToWindow(); }
void MetalGraphicsSystem::EndPresent() {
  if (presentation_) presentation_->Present();
}
void MetalGraphicsSystem::RenderOverlays(ImDrawData& draw_data) {
  if (presentation_) presentation_->SetOverlays(draw_data);
}
void MetalGraphicsSystem::InitializeRingBuffer(u32 address, u32 size_log2) {
  command_processor_->InitializeRingBuffer(address, size_log2);
}
void MetalGraphicsSystem::EnableReadPointerWriteBack(u32 address, u32 block_size_log2) {
  command_processor_->EnableReadPointerWriteBack(address, block_size_log2);
}

u32 MetalGraphicsSystem::ReadRegister(u32 r) {
  if (!physical_memory_) return 0;
  switch (r) {
    case 0x0F00:
      return 0x08100748;
    case 0x0F01:
      return 0x0000200E;
    case 0x194C:
      return std::min(title_info_.video_mode.height, 0x0FFFu);
    case 0x1951:
      return 1;
    case 0x1961:
      return (std::min(title_info_.video_mode.width, 0x0FFFu) << 16) |
             std::min(title_info_.video_mode.height, 0x0FFFu);
    default:
      break;
  }
  REX_ASSERT(r < RegisterFile::kRegisterCount);
  return register_file_.values[r];
}

void MetalGraphicsSystem::WriteRegister(u32 r, u32 value) {
  switch (r) {
    case 0x01C5:
      if (command_processor_) command_processor_->UpdateWritePointer(value);
      break;
    case 0x1844:
      break;
    default:
      REXGPU_WARN("Unknown GPU register {:04X} write: {:08X}", r, value);
      break;
  }
  REX_ASSERT(r < RegisterFile::kRegisterCount);
  register_file_.values[r] = value;
}

}  // namespace rex::gpu::v10::metal
