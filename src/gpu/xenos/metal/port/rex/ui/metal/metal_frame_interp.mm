// metal_frame_interp.mm - frame generation (see metal_frame_interp.h, docs/macos-metal.md "Frame generation").
// Manual reference counting (like metal_presenter.mm).

#include "rex/ui/metal/metal_frame_interp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include <pthread.h>

#include "rex/cvar.h"
#include "rex/graphics/metal/metal_frame_log.h"
#include "rex/graphics/metal/metal_vsync_lock.h"
#include "rex/logging.h"
#include "rex/ui/metal/metal_frame_generator.h"
#include <rex/ui/ios_host_surface_c.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

namespace rex::gpu::v10::metal::frame_interp {

namespace {

std::atomic<bool> g_on{false};
std::atomic<bool> g_reset_schedule{false};  // set on each enable: the present thread starts a fresh cadence

// ---------------------------------------------------------------- interpolation (UI thread)

using Backend = MetalFrameGenerator::Backend;
MetalFrameGenerator* g_gen = nullptr;
id<MTLTexture> g_color[2] = {nil, nil};  // indexed by guest frame id % 2
uint64_t g_color_frame[2] = {};
id<MTLTexture> g_out = nil;
uint64_t g_last_generated_frame = 0;  // curr of the generator's last pair (its history)
id<MTLCommandBuffer> g_pending_cb = nil;  // the last generation, for its scene-cut result
int g_pending_slot = -1;
double g_last_ready = 0, g_interval_ema = 0;

// Stats ([frame-interp] line every kStatEvery real frames).
constexpr uint32_t kStatEvery = 300;
uint32_t g_stat_frames = 0, g_stat_generated = 0;
std::atomic<uint64_t> g_gpu_us_sum{0}, g_gpu_us_max{0}, g_gpu_n{0};
std::atomic<uint32_t> g_dropped{0};  // generated frames dropped before presentation (queue full, slip, catch-up)
// Totals for the shutdown line.
uint64_t g_total_generated = 0, g_total_scene_cuts = 0, g_total_dropped = 0, g_total_gpu_us = 0, g_total_gpu_n = 0;
std::atomic<uint64_t> g_drawable_skips{0};  // nextDrawable gave none (or a stale size): that present was skipped
std::mutex g_present_mutex;          // the stats below (presented handlers, present thread)
double g_last_presented = 0;
double g_gap_sum[2] = {}, g_gap_sq[2] = {};  // gap before a generated / real present
uint32_t g_gap_n[2] = {};
double g_wait_sum = 0, g_wait_max = 0;  // present thread nextDrawable waits
uint32_t g_wait_n = 0;
double g_lat_sum = 0, g_lat_max = 0;  // real frame ready -> on screen
uint32_t g_lat_n = 0;

extern std::atomic<double> g_sched_lead;
extern std::atomic<uint32_t> g_sched_slips, g_sched_late, g_sched_pullins;

void MaybeLogStats() {
  if (++g_stat_frames < kStatEvery) return;
  const uint64_t n = g_gpu_n.exchange(0), sum = g_gpu_us_sum.exchange(0), mx = g_gpu_us_max.exchange(0);
  const uint32_t dropped = g_dropped.exchange(0);
  g_total_gpu_n += n;
  g_total_gpu_us += sum;
  g_total_dropped += dropped;
  std::lock_guard<std::mutex> lock(g_present_mutex);
  auto mean = [](double s, uint32_t k) { return k ? s / k * 1000.0 : 0.0; };
  auto sd = [](double s, double q, uint32_t k) {
    if (!k) return 0.0;
    const double m = s / k;
    return std::sqrt(std::max(0.0, q / k - m * m)) * 1000.0;
  };
  REXLOG_INFO(
      "[frame-interp] real {} generated {} dropped {} | real interval {:.2f} ms | gpu mean {:.3f} ms max {:.3f} ms | "
      "gap before generated {:.2f}+-{:.2f} ms, before real {:.2f}+-{:.2f} ms | ready->on screen {:.2f} ms mean "
      "{:.2f} max | nextDrawable {:.2f} ms mean {:.2f} max | lead {:.2f} ms slips {} late {} pull-ins {}",
      g_stat_frames, g_stat_generated, dropped, g_interval_ema * 1000.0, n ? sum / 1000.0 / n : 0.0,
      mx / 1000.0, mean(g_gap_sum[0], g_gap_n[0]), sd(g_gap_sum[0], g_gap_sq[0], g_gap_n[0]),
      mean(g_gap_sum[1], g_gap_n[1]), sd(g_gap_sum[1], g_gap_sq[1], g_gap_n[1]), mean(g_lat_sum, g_lat_n),
      g_lat_max * 1000.0, mean(g_wait_sum, g_wait_n), g_wait_max * 1000.0, g_sched_lead.load() * 1000.0,
      g_sched_slips.exchange(0), g_sched_late.exchange(0), g_sched_pullins.exchange(0));
  g_stat_frames = g_stat_generated = 0;
  g_gap_sum[0] = g_gap_sum[1] = g_gap_sq[0] = g_gap_sq[1] = 0;
  g_gap_n[0] = g_gap_n[1] = 0;
  g_wait_sum = g_wait_max = 0;
  g_wait_n = 0;
  g_lat_sum = g_lat_max = 0;
  g_lat_n = 0;
}

void OnPresented(bool generated, double presented_s, double ready_s) {
  if (presented_s <= 0) return;
  std::lock_guard<std::mutex> lock(g_present_mutex);
  if (g_last_presented > 0 && presented_s > g_last_presented) {
    const double gap = presented_s - g_last_presented;
    if (gap < 0.2) {
      const int k = generated ? 0 : 1;
      g_gap_sum[k] += gap;
      g_gap_sq[k] += gap * gap;
      ++g_gap_n[k];
    }
  }
  g_last_presented = std::max(g_last_presented, presented_s);
  if (!generated && ready_s > 0 && presented_s > ready_s) {
    const double lat = presented_s - ready_s;
    g_lat_sum += lat;
    g_lat_max = std::max(g_lat_max, lat);
    ++g_lat_n;
  }
}

void NoteDrawableWait(double seconds) {
  std::lock_guard<std::mutex> lock(g_present_mutex);
  g_wait_sum += seconds;
  g_wait_max = std::max(g_wait_max, seconds);
  ++g_wait_n;
}

// Present log (dev: REX_METAL_FRAME_INTERP_PRESENT_LOG=<file>): one CSV row per present with its presentedTime.
FILE* PresentLog() {
  static FILE* f = [] {
    const char* e = MetalDebugEnv("FRAME_INTERP_PRESENT_LOG");  // getenv-ok: once
    FILE* file = e && *e ? std::fopen(e, "w") : nullptr;
    if (file) std::fprintf(file, "kind,frame,taken,target,presented,ready,arrived\n");
    return file;
  }();
  return f;
}
std::mutex g_log_mutex;
void LogPresent(const char* kind, uint64_t frame, double taken, double target, double presented, double ready,
                double arrived) {
  FILE* f = PresentLog();
  if (!f) return;
  std::lock_guard<std::mutex> lock(g_log_mutex);
  std::fprintf(f, "%s,%llu,%.6f,%.6f,%.6f,%.6f,%.6f\n", kind, (unsigned long long)frame, taken, target, presented,
               ready, arrived);
  static int n = 0;
  if (++n % 60 == 0) std::fflush(f);
}

// ---------------------------------------------------------------- presentation (present thread)

constexpr int kTargets = 6;
struct Target {
  id<MTLTexture> tex = nil;
  bool busy = false;
  uint64_t gen = 0;
};
Target g_targets[kTargets];
struct Job {
  int idx;
  uint64_t target_gen;
  bool generated;
  double ready;
  uint64_t frame_id;
  uint64_t lock_frame;
  double submitted;  // CACurrentMediaTime at SubmitPresent (the pair's arrival)
  CAMetalLayer* layer;
  id<MTLCommandQueue> queue;
};
std::mutex g_job_mutex;  // g_targets, g_jobs, g_stop, g_ticks
std::condition_variable g_job_cv;
std::deque<Job> g_jobs;
std::thread g_thread;
bool g_stop = false;
bool g_busy = false;  // the present thread is handling a job
std::condition_variable g_tick_cv;
uint64_t g_ticks = 0;

void FreeTarget(int idx, uint64_t gen) {
  std::lock_guard<std::mutex> lock(g_job_mutex);
  if (idx >= 0 && idx < kTargets && g_targets[idx].gen == gen) {
    g_targets[idx].busy = false;
  }
}

// ---- Grid scheduling. Every present gets an explicit display time on the display's vsync grid (presentAtTime): per
// real frame the generated frame goes on vsync N and the real one on N + k/2 (k = refreshes per real frame: 2 for
// 30 -> 60 on a 60 Hz display). N is the next planned slot (the previous pair's N + k), or, when the frame came too
// late for it, the first vsync at least `lead` after the drawable was taken (a slip: the previous real frame stays
// up longer). WindowServer needs a present a little over two refreshes before its display time, and with 3
// drawables at 60 presents/s a drawable comes free about three refreshes before the vsync it will be shown on; so a
// pair that arrives early waits for a drawable, and a backlog (after a hitch elsewhere) never drains by itself.
// When pairs keep arriving a refresh earlier than their slot needs, one generated frame is skipped and the real
// frame takes its slot (catch-up: one refresh less latency from then on). The vsync lock (OnExternalSchedule) moves
// the guest vblank so pairs arrive just before the slot deadline (target - lead).
// Present thread only:
double g_grid = 0;          // a known vsync (latest presentedTime), mach seconds
double g_slot_vsync = 0;    // planned vsync of the next real frame's first present
double g_pair_target = 0;   // vsync of the current pair's first present
int g_pair_half = 1;        // refreshes from the pair's first present to its real frame
bool g_pair_open = false;   // a generated frame was scheduled (or skipped); its real frame follows
int g_slip_run = 0;         // consecutive pairs too late for their slot
int g_behind_run = 0;       // consecutive pairs that arrived a refresh earlier than their slot needed
int g_catchup_need = 3;     // behind_run that triggers a catch-up; doubles when a catch-up is followed by a slip
int g_pairs_since_catchup = 1 << 20;
std::atomic<double> g_grid_atomic{0.0};
std::atomic<double> g_display_refresh_hz{0.0};
std::atomic<double> g_sched_lead{0.0};  // commit -> display lead needed (learned), seconds
std::atomic<uint32_t> g_sched_slips{0}, g_sched_late{0}, g_sched_pullins{0};
std::atomic<uint64_t> g_presents_ok{0};
double g_lead_floor = 0.0;        // lowest lead: two refreshes (or a lower REX_METAL_FRAME_INTERP_LEAD_MS)
double g_sched_lead_period = 0.0; // display period for which g_sched_lead was computed

double Period() {
  const double hz = g_display_refresh_hz.load(std::memory_order_relaxed);
  if (hz >= 20.0 && hz <= 500.0) return 1.0 / hz;
  double period = 0, unused = 0;
  metal::vsync_lock::DisplayGrid(&unused, &period);
  return period > 0 ? period : 1.0 / 60.0;
}

double SchedLead(double period) {
  double lead = g_sched_lead.load(std::memory_order_relaxed);
  if (lead > 0 && g_sched_lead_period > 0 && std::fabs(period - g_sched_lead_period) <= 0.0005) {
    return lead;
  }
  // Dev tuning: REX_METAL_FRAME_INTERP_LEAD_MS = initial lead.
  static const double ms = [] {
    const char* e = MetalDebugEnv("FRAME_INTERP_LEAD_MS");  // getenv-ok: once
    return e ? std::strtod(e, nullptr) : 0.0;
  }();
  // Measured at 60 Hz: a 32 ms lead was a refresh late, 33.3+ on time.
  lead = ms > 0 ? ms / 1000.0 : 2 * period + 0.0015;
  g_lead_floor = std::min(2 * period, lead);
  g_sched_lead_period = period;
  g_sched_lead.store(lead, std::memory_order_relaxed);
  return lead;
}

double CeilGrid(double t, double period) { return g_grid + std::ceil((t - g_grid) / period - 1e-6) * period; }

int RefreshesPerFrame(double period) {
  const double interval = g_interval_ema > 0 ? g_interval_ema : 2 * period;
  return std::max(1, int(std::lround(interval / period)));
}

// Catch-up check for a generated job, before taking a drawable: true = skip it (its real frame takes its slot).
bool SkipForCatchUp(const Job& job, double period) {
  if (g_grid <= 0 || g_slot_vsync <= 0 || !job.generated) return false;
  const double ideal = CeilGrid(job.submitted + SchedLead(period), period);
  if (g_slot_vsync - ideal < 0.5 * period) {
    g_behind_run = 0;
    return false;
  }
  if (++g_behind_run < g_catchup_need) return false;
  g_behind_run = 0;
  g_pairs_since_catchup = 0;
  g_sched_pullins.fetch_add(1, std::memory_order_relaxed);
  g_pair_open = true;
  g_pair_target = g_slot_vsync;
  g_pair_half = 0;
  g_slot_vsync += (RefreshesPerFrame(period) - 1) * period;
  return true;
}

// Pre-drawable late-generated-frame skip: if a generated job has already missed its planned vsync
// before we even call nextDrawable (while still in time for the pair's real frame), drop it now
// without acquiring or potentially stalling on a drawable.
bool SkipLateBeforeDrawable(const Job& job, double now, double period, double* deadline) {
  *deadline = 0.0;
  if (g_grid <= 0 || g_slot_vsync <= 0 || !job.generated || g_slip_run != 0) return false;
  const int k = RefreshesPerFrame(period);
  const int half = std::max(1, k / 2);
  const double lead = SchedLead(period);
  const double feasible = CeilGrid(now + lead, period);
  if (feasible <= g_slot_vsync + 0.5 * period || feasible > g_slot_vsync + (half + 0.5) * period) {
    return false;
  }
  ++g_slip_run;
  *deadline = g_slot_vsync - lead;
  g_sched_slips.fetch_add(1, std::memory_order_relaxed);
  g_pair_open = true;
  g_pair_target = g_slot_vsync;
  g_pair_half = half;
  g_slot_vsync += k * period;
  return true;
}

// Display time for a job (0 = present as soon as possible, -1 = drop it). taken = when its drawable was taken.
double ScheduleJob(const Job& job, double taken, double period, double* deadline, bool* slipped) {
  *deadline = 0;
  *slipped = false;
  if (g_grid <= 0) return 0.0;
  const int k = RefreshesPerFrame(period);
  if (!job.generated && g_pair_open) {
    // The real frame of the pair: half a real interval after its generated frame (or in its slot after a skip).
    g_pair_open = false;
    const double target = g_pair_target + g_pair_half * period;
    return std::max(target, CeilGrid(taken + SchedLead(period), period));
  }
  const double lead = SchedLead(period);
  const double feasible = CeilGrid(taken + lead, period);
  double target = feasible;
  if (g_slot_vsync > 0) {
    const int half = std::max(1, k / 2);
    if (feasible <= g_slot_vsync + 0.5 * period) {
      target = g_slot_vsync;
      g_slip_run = 0;
    } else if (job.generated && g_slip_run++ == 0 && feasible <= g_slot_vsync + (half + 0.5) * period) {
      // Too late for its slot but in time for the real frame's: drop the generated frame and keep the cadence (the
      // previous real frame stays up one refresh longer; nothing after it moves). A second slip in a row means the
      // pairs now arrive a refresh later than the cadence (the vsync lock aligns arrivals only modulo one refresh),
      // so the next one re-anchors the cadence instead.
      *slipped = true;
      *deadline = g_slot_vsync - lead;
      g_sched_slips.fetch_add(1, std::memory_order_relaxed);
      g_pair_open = true;
      g_pair_target = g_slot_vsync;
      g_pair_half = half;
      g_slot_vsync += k * period;
      return -1.0;
    } else {
      *slipped = true;
      g_behind_run = 0;
      g_slip_run = 0;
      g_sched_slips.fetch_add(1, std::memory_order_relaxed);
      // A slip soon after a catch-up: the earlier slot was not sustainable (drawables), back off.
      if (g_pairs_since_catchup < 30) g_catchup_need = std::min(g_catchup_need * 2, 960);
    }
  }
  if (++g_pairs_since_catchup == 600) g_catchup_need = 3;
  *deadline = target - lead;
  g_slot_vsync = target + k * period;
  if (job.generated) {
    g_pair_open = true;
    g_pair_target = target;
    g_pair_half = std::max(1, k / 2);
  } else {
    g_pair_open = false;
  }
  return target;
}

void OnScheduledPresented(double target, double taken, double presented) {
  if (presented <= 0) return;
  const double prev = g_grid_atomic.load(std::memory_order_relaxed);
  if (presented > prev) g_grid_atomic.store(presented, std::memory_order_relaxed);
  if (target <= 0) return;
  const double period = Period();
  const double lead = g_sched_lead.load(std::memory_order_relaxed);
  if (presented > target + 0.5 * period) {
    g_sched_late.fetch_add(1, std::memory_order_relaxed);
    g_presents_ok.store(0, std::memory_order_relaxed);
    // Late with a lead near the current one: the compositor needs more. A late present with a longer lead is a
    // hitch elsewhere (every present queued behind it is late too) or a session where WindowServer takes a refresh
    // longer; raising the lead to chase those starves the 3 drawables (measured: stuck at 30 FPS), so it is left.
    if (target - taken < lead + 0.002) {
      g_sched_lead.store(std::min(2 * period + 0.006, lead + 0.001), std::memory_order_relaxed);
    }
  } else if (g_presents_ok.fetch_add(1, std::memory_order_relaxed) + 1 >= 600) {
    // 10 s on time: try a little less lead (not below two refreshes, or a lower REX_METAL_FRAME_INTERP_LEAD_MS).
    g_presents_ok.store(0, std::memory_order_relaxed);
    g_sched_lead.store(std::max(g_lead_floor > 0 ? g_lead_floor : 2 * period, lead - 0.00025),
                       std::memory_order_relaxed);
  }
}

// iOS rejects command buffers committed in the background. Blocks while the host is backgrounded, but wakes for
// StopPresentThread too (rex_ios_wait_while_backgrounded only wakes for resume or app shutdown, so it would hang a
// teardown). Returns true if it waited.
bool WaitForeground() {
  bool waited = false;
  std::unique_lock<std::mutex> lock(g_job_mutex);
  while (!g_stop && rex_ios_is_backgrounded() && !rex_ios_is_shutdown_requested()) {
    waited = true;
    // shortcut: polls for resume every 50 ms since the lifecycle condition variable is private to librexbase.
    g_job_cv.wait_for(lock, std::chrono::milliseconds(50));
  }
  return waited;
}

void PresentThread() {
  pthread_setname_np("FrameInterpPresent");
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(g_job_mutex);
      g_job_cv.wait(lock, [] { return g_stop || !g_jobs.empty(); });
      if (g_stop) return;
      job = g_jobs.front();
      g_jobs.pop_front();
      g_busy = true;
    }
    struct Idle {
      ~Idle() {
        {
          std::lock_guard<std::mutex> lock(g_job_mutex);
          g_busy = false;
        }
        g_tick_cv.notify_all();
      }
    } idle;
    @autoreleasepool {
      g_grid = g_grid_atomic.load(std::memory_order_relaxed);
      if (g_reset_schedule.exchange(false)) {
        // Turned on again (F10): plan a new cadence from this pair; the learned lead stays.
        g_slot_vsync = g_pair_target = 0;
        g_pair_open = false;
        g_slip_run = g_behind_run = 0;
        g_catchup_need = 3;
        g_pairs_since_catchup = 1 << 20;
      }
      if (WaitForeground()) {
        // Back from the background (or stopping): the pair's display slot has long passed, so drop it and plan a
        // new cadence from the next one.
        g_reset_schedule.store(true);
        FreeTarget(job.idx, job.target_gen);
        continue;
      }
      const double period = Period();
      if (SkipForCatchUp(job, period)) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        FreeTarget(job.idx, job.target_gen);
        continue;
      }
      const double t0 = CACurrentMediaTime();
      double early_deadline = 0.0;
      if (SkipLateBeforeDrawable(job, t0, period, &early_deadline)) {
        if (early_deadline > 0 && job.lock_frame) {
          constexpr double kSafety = 0.002;
          metal::vsync_lock::OnExternalSchedule(job.lock_frame, job.submitted, early_deadline - kSafety, true);
        }
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        FreeTarget(job.idx, job.target_gen);
        continue;
      }
      id<CAMetalDrawable> drawable = [job.layer nextDrawable];
      const double taken = CACurrentMediaTime();
      NoteDrawableWait(taken - t0);
      id<MTLTexture> src = g_targets[job.idx].tex;
      if (!drawable || !src || drawable.texture.width != src.width || drawable.texture.height != src.height ||
          drawable.texture.framebufferOnly) {
        // No drawable (or a stale one): skip this present; the next job (the pair's real frame) goes on.
        g_drawable_skips.fetch_add(1, std::memory_order_relaxed);
        if (!job.generated) g_pair_open = false;
        FreeTarget(job.idx, job.target_gen);
        continue;
      }
      double deadline = 0;
      bool slipped = false;
      const double target = ScheduleJob(job, taken, period, &deadline, &slipped);
      if (target != 0 && deadline > 0 && job.lock_frame) {
        // The lock times the pair's arrival (the UI thread's submit of its first present), against a deadline
        // kSafety early: arrivals jitter by a millisecond or two (a late one costs a generated frame).
        constexpr double kSafety = 0.002;
        metal::vsync_lock::OnExternalSchedule(job.lock_frame, job.submitted, deadline - kSafety, slipped);
      }
      if (target < 0) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        FreeTarget(job.idx, job.target_gen);  // generated frame dropped (slip); the drawable goes back unpresented
        continue;
      }
      id<MTLCommandBuffer> cb = [job.queue commandBuffer];
      cb.label = @"FrameInterpPresent";
      id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
      [blit copyFromTexture:src toTexture:drawable.texture];
      [blit endEncoding];
      const bool generated = job.generated;
      const double ready = job.ready;
      const double submitted = job.submitted;
      const uint64_t frame_id = job.frame_id;
      const uint64_t lock_frame = job.lock_frame;
#if !TARGET_OS_SIMULATOR
      [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
        const double presented = shown.presentedTime;
        OnScheduledPresented(target, taken, presented);
        OnPresented(generated, presented, ready);
        LogPresent(generated ? "gen" : "real", lock_frame, taken, target, presented, ready, submitted);
        if (!generated && lock_frame) metal::vsync_lock::OnPresented(lock_frame, presented);
        if (frame_id && metal::frame_log::Enabled()) {
          metal::frame_log::Presented(frame_id, presented);
        }
      }];
#else
      (void)generated;
      (void)ready;
      (void)submitted;
      (void)frame_id;
      (void)lock_frame;
#endif
      const int idx = job.idx;
      const uint64_t target_gen = job.target_gen;
      [cb addCompletedHandler:^(id<MTLCommandBuffer>) { FreeTarget(idx, target_gen); }];
      if (target > 0) {
        // A tenth of a refresh before the vsync, so rounding can only land on it.
        [cb presentDrawable:drawable atTime:target - 0.1 * period];
      } else {
        [cb presentDrawable:drawable];
      }
      if (WaitForeground()) {
        // Backgrounded while it waited for the drawable: never commit; the uncommitted buffer and its drawable are
        // released by the pool, so free the target here (its completed handler will not run).
        g_reset_schedule.store(true);
        FreeTarget(idx, target_gen);
        continue;
      }
      [cb commit];
      {
        std::lock_guard<std::mutex> lock(g_job_mutex);
        ++g_ticks;
      }
      g_tick_cv.notify_all();
    }
  }
}

// The backend metal_frame_gen_mode asks for, on this device (decided once).
Backend ChosenBackend() {
  static const Backend backend = [] {
    const std::string mode = REXCVAR_GET(metal_frame_gen_mode);
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    const bool fx = MetalFrameGenerator::MetalFXSupported(device);
    [device release];
    if (mode == "metalfx") {
      if (fx) return Backend::kMetalFX;
      REXLOG_WARN("[frame-gen] metal_frame_gen_mode=metalfx needs macOS / iOS 26 and a supported GPU; using compute");
    } else if (mode != "auto" && mode != "compute") {
      REXLOG_WARN("[frame-gen] unknown metal_frame_gen_mode '{}' (auto, compute or metalfx); using auto", mode);
    }
    // auto = compute: about 0.9 ms at 720p on an M5 Max against MetalFX's 1.8 to 2.2 ms (which has fewer
    // artifacts at motion edges), and it runs on every GPU.
    return Backend::kCompute;
  }();
  return backend;
}

const char* BackendName(Backend backend) { return backend == Backend::kMetalFX ? "metalfx" : "compute"; }

// The generator and the history and output textures for a w x h guest output; false (frame generation off) on
// failure.
bool EnsureGenerator(id<MTLDevice> device, MTLPixelFormat format, uint32_t w, uint32_t h) {
  if (!g_gen) {
    g_gen = new MetalFrameGenerator(device, ChosenBackend());
    std::string error;
    if (!g_gen->Initialize(&error)) {
      REXLOG_WARN("[frame-gen] kernel compile failed ({}); frame generation off", error);
      delete g_gen;
      g_gen = nullptr;
      return false;
    }
  }
  if (g_out && g_out.width == w && g_out.height == h && g_out.pixelFormat == format) return true;
  for (id<MTLTexture>* t : {&g_color[0], &g_color[1], &g_out}) {
    [*t release];
    *t = nil;
  }
  g_color_frame[0] = g_color_frame[1] = 0;
  g_last_generated_frame = 0;
  MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                width:w
                                                                               height:h
                                                                            mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.usage = MetalFrameGenerator::kTextureUsage;
  for (auto& t : g_color) t = [device newTextureWithDescriptor:td];
  g_out = [device newTextureWithDescriptor:td];
  if (!g_color[0] || !g_color[1] || !g_out) {
    REXLOG_WARN("[frame-gen] texture allocation failed; frame generation off");
    return false;
  }
  return true;
}

// Counts the scene-cut result of the previous generation once its command buffer is done (UI thread).
void CollectSceneCut() {
  if (!g_pending_cb || g_pending_cb.status < MTLCommandBufferStatusCompleted) return;
  if (g_gen && g_pending_slot >= 0 && g_pending_cb.status == MTLCommandBufferStatusCompleted &&
      g_gen->SceneCut(g_pending_slot)) {
    ++g_total_scene_cuts;
  }
  [g_pending_cb release];
  g_pending_cb = nil;
  g_pending_slot = -1;
}

}  // namespace

bool Enabled() { return g_on.load(std::memory_order_relaxed); }
double Now() { return CACurrentMediaTime(); }

void SetDisplayRefreshHz(double hz) {
  if (!(hz >= 20.0 && hz <= 500.0)) hz = 60.0;
  g_display_refresh_hz.store(hz, std::memory_order_relaxed);
}

double DisplayRefreshPeriod() { return Period(); }

void* Process(void* device_v, void* queue_v, void* color_v, uint64_t frame_id, void* wait_event_v,
              uint64_t wait_value, double ready_s) {
  id<MTLDevice> device = (id<MTLDevice>)device_v;
  id<MTLCommandQueue> queue = (id<MTLCommandQueue>)queue_v;
  id<MTLTexture> color = (id<MTLTexture>)color_v;
  double interval = 0;
  if (g_last_ready > 0) {
    interval = ready_s - g_last_ready;
    if (interval > 1.0 / 250.0 && interval < 0.2) {
      g_interval_ema = g_interval_ema > 0 ? g_interval_ema * 0.9 + interval * 0.1 : interval;
    }
  }
  g_last_ready = ready_s;
  // UI thread: never wait for the foreground here; a background frame just gets no generated midpoint.
  if (!color || !Enabled() || rex_ios_is_backgrounded()) return nullptr;
  MaybeLogStats();
  CollectSceneCut();
  const uint32_t w = uint32_t(color.width), h = uint32_t(color.height);
  if (!EnsureGenerator(device, color.pixelFormat, w, h)) {
    g_on.store(false, std::memory_order_relaxed);
    return nullptr;
  }
  const int cur = int(frame_id % 2), prev = int((frame_id + 1) % 2);
  const bool consecutive = frame_id > 1 && g_color_frame[prev] == frame_id - 1;
  // Steady rate only: ~18 to 125 FPS, no gap (pause, hitch, game switch) since the previous frame, and at least two
  // display refreshes per guest frame (60 FPS needs a 120 Hz display), or there is no slot for the generated frame.
  const bool steady = g_interval_ema >= 0.008 && g_interval_ema <= 0.055 && interval < 0.1 &&
                      RefreshesPerFrame(Period()) >= 2;
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  cb.label = @"FrameGen";
  if (wait_event_v) [cb encodeWaitForEvent:(id<MTLSharedEvent>)wait_event_v value:wait_value];
  g_color_frame[cur] = frame_id;
  id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
  [blit copyFromTexture:color toTexture:g_color[cur]];
  [blit endEncoding];
  int slot = -1;
  if (consecutive && steady) {
    // MetalFX keeps history: reset unless the previous pair ended on this pair's prev.
    slot = g_gen->Encode(cb, g_color[prev], g_color[cur], g_out, g_last_generated_frame != frame_id - 1,
                         float(g_interval_ema));
  }
  const bool generate = slot >= 0;
  if (generate) {
    g_last_generated_frame = frame_id;
    ++g_stat_generated;
    ++g_total_generated;
    [g_pending_cb release];  // still running: its scene-cut result goes uncounted
    g_pending_cb = [cb retain];
    g_pending_slot = slot;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
      const double s = done.GPUStartTime, e = done.GPUEndTime;
      if (s > 0 && e >= s) {
        const uint64_t us = uint64_t((e - s) * 1e6);
        g_gpu_us_sum += us;
        ++g_gpu_n;
        uint64_t m = g_gpu_us_max.load();
        while (us > m && !g_gpu_us_max.compare_exchange_weak(m, us)) {
        }
      }
    }];
  }
  [cb commit];
  return generate ? (void*)g_out : nullptr;
}

void* AcquireTarget(void* device_v, uint32_t width, uint32_t height) {
  id<MTLDevice> device = (id<MTLDevice>)device_v;
  if (!device || !width || !height) return nullptr;
  std::lock_guard<std::mutex> lock(g_job_mutex);
  int idx = -1;
  for (int i = 0; i < kTargets; ++i) {
    if (!g_targets[i].busy) {
      idx = i;
      break;
    }
  }
  if (idx < 0) {
    // Behind: drop the oldest queued generated frame and reuse its target.
    for (auto it = g_jobs.begin(); it != g_jobs.end(); ++it) {
      if (it->generated) {
        idx = it->idx;
        g_jobs.erase(it);
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        break;
      }
    }
    if (idx < 0) return nullptr;
  }
  Target& t = g_targets[idx];
  if (!t.tex || t.tex.width != width || t.tex.height != height) {
    [t.tex release];
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:width
                                                                                height:height
                                                                             mipmapped:NO];
    // Targets are rendered into and blitted to the drawable (never sampled by a shader),
    // so RenderTarget-only usage preserves Apple GPU lossless framebuffer compression.
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    t.tex = [device newTextureWithDescriptor:d];
    if (!t.tex) return nullptr;
  }
  t.busy = true;
  ++t.gen;
  return (void*)t.tex;
}

void SubmitPresent(void* layer_v, void* queue_v, void* target, bool generated, double ready_s, uint64_t frame_id,
                   uint64_t lock_frame) {
  CAMetalLayer* layer = (CAMetalLayer*)layer_v;
  const bool need_fbo = layer.framebufferOnly;
  const bool need_drawables = layer.maximumDrawableCount != 3;
  if (need_fbo || need_drawables) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (need_fbo) layer.framebufferOnly = NO;  // the present thread copies into the drawable
    // 3 drawables: each present is committed two refreshes ahead of its display time, so with 2 the present thread
    // hands over only 20 presents/s (measured 2026-10-22: 30 unique/s, 136 ms latency).
    if (need_drawables) {
      layer.maximumDrawableCount = 3;
      REXLOG_INFO("[present] maximumDrawableCount = 3 (frame generation)");
    }
    [CATransaction commit];
  }
  std::lock_guard<std::mutex> lock(g_job_mutex);
  int idx = -1;
  for (int i = 0; i < kTargets; ++i) {
    if ((void*)g_targets[i].tex == target) idx = i;
  }
  if (idx < 0) return;
  if (!g_thread.joinable()) {
    g_stop = false;
    g_thread = std::thread(PresentThread);
  }
  // Keep at most two frames waiting: drop the oldest generated one first.
  while (g_jobs.size() >= 2) {
    auto it = g_jobs.begin();
    while (it != g_jobs.end() && !it->generated) ++it;
    if (it == g_jobs.end()) it = g_jobs.begin();
    g_targets[it->idx].busy = false;
    g_jobs.erase(it);
    g_dropped.fetch_add(1, std::memory_order_relaxed);
  }
  g_jobs.push_back(Job{idx, g_targets[idx].gen, generated, ready_s, frame_id, lock_frame, CACurrentMediaTime(), layer,
                       (id<MTLCommandQueue>)queue_v});
  g_job_cv.notify_one();
}

void WaitPresentTick(double timeout_s) {
  std::unique_lock<std::mutex> lock(g_job_mutex);
  const uint64_t start = g_ticks;
  g_tick_cv.wait_for(lock, std::chrono::microseconds(int64_t(timeout_s * 1e6)),
                     [start] { return g_ticks != start || g_stop; });
}

void NotifyNewGuestFrame() {
  {
    std::lock_guard<std::mutex> lock(g_job_mutex);
    ++g_ticks;
  }
  g_tick_cv.notify_all();
}

void Drain(double timeout_s) {
  std::unique_lock<std::mutex> lock(g_job_mutex);
  g_tick_cv.wait_for(lock, std::chrono::microseconds(int64_t(timeout_s * 1e6)),
                     [] { return (g_jobs.empty() && !g_busy) || g_stop; });
}

void StopPresentThread() {
  {
    std::lock_guard<std::mutex> lock(g_job_mutex);
    g_stop = true;
    for (const Job& j : g_jobs) g_targets[j.idx].busy = false;
    g_jobs.clear();
  }
  g_job_cv.notify_all();
  g_tick_cv.notify_all();
  if (g_thread.joinable()) g_thread.join();
}

int Enable(int op) {
  if (op == 0) {
    g_on.store(false, std::memory_order_relaxed);
    return 0;
  }
  // Compute runs on any GPU; MetalFX needs OS 26 and a supported GPU (ChosenBackend falls back to compute).
  const Backend backend = ChosenBackend();
  if (op == 1 && !g_on.load(std::memory_order_relaxed)) {
    g_reset_schedule.store(true);
    g_on.store(true, std::memory_order_relaxed);
    REXLOG_INFO("[frame-gen] 2x GPU frame generation enabled (backend={})", BackendName(backend));
  }
  return 1;
}

void ReleaseResources() {
  CollectSceneCut();
  [g_pending_cb release];
  g_pending_cb = nil;
  g_pending_slot = -1;
  for (id<MTLTexture>* t : {&g_color[0], &g_color[1], &g_out}) {
    [*t release];
    *t = nil;
  }
  {
    std::lock_guard<std::mutex> lock(g_job_mutex);
    for (Target& t : g_targets) {
      [t.tex release];
      t.tex = nil;
      t.busy = false;
      ++t.gen;
    }
  }
  g_color_frame[0] = g_color_frame[1] = 0;
  g_last_generated_frame = 0;
  g_last_ready = g_interval_ema = 0;
  delete g_gen;
  g_gen = nullptr;
}

void LogTotals() {
  g_total_gpu_n += g_gpu_n.exchange(0);
  g_total_gpu_us += g_gpu_us_sum.exchange(0);
  g_total_dropped += g_dropped.exchange(0);
  const uint64_t drawable_skips = g_drawable_skips.exchange(0);
  if (!g_total_generated && !drawable_skips) return;
  REXLOG_INFO("[frame-gen] stats: generated {}, scene_cut_skips {}, drawable_skips {}, dropped {} | gpu mean {:.3f} ms",
              g_total_generated, g_total_scene_cuts, drawable_skips, g_total_dropped,
              g_total_gpu_n ? double(g_total_gpu_us) / 1000.0 / double(g_total_gpu_n) : 0.0);
  g_total_generated = g_total_scene_cuts = g_total_dropped = g_total_gpu_us = g_total_gpu_n = 0;
}

}  // namespace rex::gpu::v10::metal::frame_interp

// A game (via dlsym) turns frame generation on or off, e.g. after its frame-rate decision or from a hotkey
// (UI thread). op: 1 = on, 0 = off, 2 = query support only.
// Returns 1 = on (or supported, for 2), 0 = off. The generator is created on the first new frame after turning on;
// turning off goes back to the UI thread's own presents after the queued ones (metal_presenter.mm).
extern "C" __attribute__((visibility("default"), used)) int rex_metal_frame_interp_enable(int op) {
  return rex::gpu::v10::metal::frame_interp::Enable(op);
}
