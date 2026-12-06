#include "gpu/xenos/host/xenos_presentation.h"

#include <utility>

#include <imgui.h>

#include "gpu/xenos/host/immediate_drawer.h"

namespace rex::gpu {

XenosPresentation::XenosPresentation(const NativeWindow& window) : surface_(window) {}

std::unique_ptr<XenosPresentation> XenosPresentation::Create(
    const NativeWindow& window, GraphicsProvider& provider, const PresenterDriver& driver,
    Presenter::HostGPULossCallback loss_callback) {
  std::unique_ptr<XenosPresentation> presentation(new XenosPresentation(window));
  presentation->presenter_ = provider.CreatePresenter(driver, std::move(loss_callback));
  if (!presentation->presenter_) {
    return nullptr;
  }
  presentation->drawer_ = provider.CreateImmediateDrawer();
  if (!presentation->drawer_) {
    return nullptr;
  }
  presentation->drawer_->SetPresenter(presentation->presenter_.get());
  presentation->overlay_ = std::make_unique<ImGuiOverlay>(*presentation->drawer_);
  presentation->presenter_->AddOverlayLayer(presentation.get(), 0);
  return presentation;
}

XenosPresentation::~XenosPresentation() {
  if (presenter_) {
    presenter_->RemoveOverlayLayer(this);
    presenter_->Attach(nullptr, nullptr);
  }
  overlay_.reset();
  if (drawer_) {
    drawer_->SetPresenter(nullptr);
  }
  drawer_.reset();
  presenter_.reset();
}

void XenosPresentation::Resize(u32 width, u32 height) {
  surface_.SetSize(width, height);
  if (attached_) {
    presenter_->OnSurfaceResize();
  }
}

bool XenosPresentation::ConnectToWindow() {
  u32 width = 0;
  u32 height = 0;
  if (!surface_.GetSize(width, height)) {
    return false;
  }
  if (!attached_) {
    attached_ = presenter_->Attach(this, &surface_);
  }
  return attached_;
}

void XenosPresentation::SetOverlays(ImDrawData& draw_data) {
  overlay_->UpdateTextures(draw_data);
  // A registered but hidden dialog draws nothing; only real overlay geometry moves painting to the UI thread.
  draw_data_ = draw_data.TotalVtxCount > 0 ? &draw_data : nullptr;
}

void XenosPresentation::Present() {
  const bool overlay = draw_data_ != nullptr;
  const bool requested = paint_requested_.exchange(false, std::memory_order_acq_rel);
  const uint64_t refreshes = presenter_->GetGuestOutputRefreshCount();
  const bool guest_frames_flowing = refreshes != last_guest_output_refreshes_;
  last_guest_output_refreshes_ = refreshes;
  // While guest frames present themselves, an idle repaint here only re-presents the last frame and takes a
  // drawable and a vsync slot from the next guest frame (NFSMW: every 100 ms wait timeout, ~1 frame in 15 at 20-30 ms).
  // A stalled guest still gets it, so captures and connection recovery keep working.
  const bool redundant = !overlay && !overlay_was_active_ && !requested && guest_frames_flowing &&
                         presenter_->IsGuestOutputThreadPainting();
  overlay_was_active_ = overlay;
  presenter_->SetOverlayActive(overlay);
  if (!redundant) {
    presenter_->Paint(true);
  }
  draw_data_ = nullptr;
}

void XenosPresentation::Draw(OverlayDrawContext& context) {
  if (draw_data_ != nullptr) {
    overlay_->Render(context, *draw_data_);
  }
}

}  // namespace rex::gpu
