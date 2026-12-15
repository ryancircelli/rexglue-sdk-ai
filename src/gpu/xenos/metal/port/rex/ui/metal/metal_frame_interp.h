// metal_frame_interp.h - 2x frame generation, 30 rendered -> 60 shown (or 60 -> 120 on a 120 Hz display)
// (docs/macos-metal.md "Frame generation"; launcher Settings > Display "Frame generation").
//
// Off unless turned on: the metal_frame_gen cvar (REX_METAL_FRAME_GEN=true) at startup, or the game
// (rex_metal_frame_interp_enable, e.g. live with F10). The midpoint comes from MetalFrameGenerator
// (metal_frame_generator.h): GPU-estimated motion, then the compute or the MetalFX backend (metal_frame_gen_mode).
// Generated only at a steady 20 to 125 FPS with at least two display refreshes per guest frame; no game data and no
// guest-side hooks.
//
// UI thread (presenter), once per new guest frame:
//   Process        copies the guest output into a 2-frame ring and generates the midpoint of (previous, current)
//                  on the presenter queue after the guest output's copy.
//   AcquireTarget / SubmitPresent  the presenter paints the generated frame, then the real one, into offscreen
//                  targets; the present thread copies each into a drawable and presents it at a display time on
//                  the vsync grid (presentDrawable:atTime:): generated on vsync N, real on N + k/2 (k = refreshes
//                  per real frame). It reports each real frame to the vsync phase lock (external mode). A present
//                  whose drawable does not come is skipped (at most two are queued; generated frames go first).
//   WaitPresentTick  repaints of an unchanged frame wait for the next present or new guest frame.
#pragma once

#include <cstdint>

namespace rex::gpu::v10::metal::frame_interp {

// On: the cvar or the game enabled it. Cheap (one atomic load).
bool Enabled();
// op: 1 = on, 0 = off, 2 = query support. Returns 1 (on / supported) or 0 (off). Logs the backend when turned on.
int Enable(int op);
// Frees the generator and its textures (the present thread must be stopped). Next use allocates again.
void ReleaseResources();
// Updates the active display refresh rate (Hz) used for vsync-grid scheduling (60, 120 ProMotion, etc.).
// Called by the presenter on surface connect and screen refresh changes, independent of vsync_lock.
void SetDisplayRefreshHz(double hz);
// Current display refresh period in seconds used by frame generation pacing.
double DisplayRefreshPeriod();
// One line of totals (generated, scene cuts, drawable skips, GPU time) if anything was generated, then resets them.
void LogTotals();
double Now();

// UI thread, once per new guest frame. device id<MTLDevice>, queue id<MTLCommandQueue>, color the guest output
// id<MTLTexture>, wait_event id<MTLSharedEvent> (may be null) + wait_value: the guest output's copy submission.
// ready_s: Now() when the frame reached the presenter. Returns the generated texture to show first (null: show only
// the real frame, e.g. the first frame or after a gap).
void* Process(void* device, void* queue, void* color, uint64_t frame_id, void* wait_event, uint64_t wait_value,
              double ready_s);

// A free offscreen BGRA8 target of the drawable size to paint into (id<MTLTexture>; null when all are queued).
void* AcquireTarget(void* device, uint32_t width, uint32_t height);
// After committing the paint into `target`: queue it for the present thread. ready_s: when the real frame reached
// the presenter (0 for the generated frame), frame_id: frame log id (0 = none), lock_frame: vsync lock frame id of
// the real frame (both presents of a pair carry it; 0 = none).
void SubmitPresent(void* layer, void* queue, void* target, bool generated, double ready_s, uint64_t frame_id,
                   uint64_t lock_frame);
// A new guest output is ready: wakes WaitPresentTick so the UI thread handles it at once.
void NotifyNewGuestFrame();
// Blocks until the present thread presents again, a new guest frame arrives, or the timeout.
void WaitPresentTick(double timeout_s);
void StopPresentThread();
// Waits (up to timeout_s) until the present thread has presented every queued frame: turning frame generation off
// hands presenting back to the UI thread without two threads presenting at once.
void Drain(double timeout_s);

}  // namespace rex::gpu::v10::metal::frame_interp
