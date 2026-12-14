// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/overlay/guide_overlay.h
 * @brief       The in-game Guide: a Blades-styled overlay opened by the
 *              controller's Guide button. Pages come from rex/ui/guide.h.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <string_view>

#include <rex/ui/guide.h>
#include <rex/ui/ui_system.h>

struct ImFont;
struct ImFontAtlas;
struct ImDrawList;
struct ImVec2;
struct ImTextureData;

namespace rex::ui::guide {

bool SetCvar(std::string_view name, std::string_view label, std::string_view value);

}  // namespace rex::ui::guide

namespace rex::ui {

struct ModuleOverlayContext;

/// The Guide's clickable controls, by name ("blade:System", "row:Volume",
/// "back", "close", ...): x0, y0, x1, y1 in fractions of the window. Only
/// while the Guide is open. For scripted tests (kbm_test_script).
bool GuideTarget(std::string_view name, float rect[4]);

/// Loads the Guide's fonts into the ImGui atlas (call from the font setup).
void LoadGuideFonts(ImFontAtlas* atlas);

// Guide > Game > Save States (save_states_page.cpp).
void RegisterSaveStatesPage();

class GuideDialog : public DialogBase {
 public:
  explicit GuideDialog(const ModuleOverlayContext& context);
  ~GuideDialog() override;

  /// The player whose pad drives the Guide (-1: opened from the keyboard or mouse, any pad
  /// drives it). Only that pad drives it until it disconnects: then any pad can take the Guide
  /// over or close it. Set before the overlay is shown.
  void SetOwner(int user) { pending_owner_ = user; }

  /// Moves straight to a blade by name (tests, "open on page").
  void SelectBlade(std::string_view name);

  bool Draw(ImGuiIO& io) override;
  void OnShow() override;
  bool WantsExclusiveInput() const override { return true; }
  void RequestClose(bool by_guide = false);
  bool RecentlyClosedByGuide(int64_t window_ms = 250) const;

 private:
  struct Entry {
    size_t page = 0;
    std::string group;
    std::string title;
    std::string description;
  };
  struct Blade {
    std::string name;
    std::vector<Entry> entries;
  };
  enum Button : uint32_t {
    kUp = 1u << 0, kDown = 1u << 1, kLeft = 1u << 2, kRight = 1u << 3,
    kA = 1u << 4, kB = 1u << 5, kX = 1u << 6, kY = 1u << 7,
    kLB = 1u << 8, kRB = 1u << 9, kGuide = 1u << 10,
  };

  void Rebuild();
  std::vector<guide::Item> ItemsFor(const Entry& entry);
  std::vector<guide::Item> CurrentItems();
  uint32_t PollPads();
  bool OwnerConnected() const;
  uint32_t PollKeyboard();
  bool HandleNumberEntry(std::vector<guide::Item>& items);
  void HandleButtons(uint32_t pressed, std::vector<guide::Item>& items);
  void Activate(guide::Item& item, int direction);
  void SetSlider(guide::Item& item, double value);
  void SwitchBlade(int delta);
  void Back();
  static void RegisterCorePages(const ModuleOverlayContext& context);

  // Drawing (design units: a 700 px tall Guide).
  struct Span {
    float l, r;
  };
  std::vector<Span> Layout(size_t open, float x, float w) const;
  void DrawGuide(ImDrawList* dl, float x, float y, float w, float h,
                 std::vector<guide::Item>& items);
  void DrawClosedBlade(ImDrawList* dl, size_t i, Span span, bool left, float y, float h, bool own = false);
  void DrawOpenBlade(ImDrawList* dl, Span span, float y, float h, std::vector<guide::Item>& items);
  void DrawContent(ImDrawList* dl, float x0, float y0, float x1, float y1,
                   std::vector<guide::Item>& items);
  void PublishTargets(float display_w, float display_h);
  // The Xbox button's ring of light with the owner's quadrant lit, and "Player N".
  void DrawPlayerRing(ImDrawList* dl, ImVec2 center, float r, float text_size);

  // The Blades bow: nominal x is pushed out from the centre line, most at
  // mid height, so straight edges draw as ( and ) curves.
  ImVec2 Warp(float x, float y) const;
  float UnwarpX(float x, float y) const;
  void WarpVertices(ImDrawList* dl, int first_vertex) const;

  const ModuleOverlayContext& context_;
  int owner_ = -1;
  int pending_owner_ = -1;
  // The owner's pad is gone: any pad may take over (first button) or close.
  bool orphaned_ = false;
  // Each player's Guide buttons on the last poll (take-over edges).
  std::array<uint32_t, 4> pad_prev_{};
  std::vector<guide::Page> pages_;
  std::string active_page_id_;
  // Item pictures by path: {file time, texture}; reloaded when the file changes.
  std::map<std::string, std::pair<int64_t, std::unique_ptr<ImTextureData>>> images_;
  ImTextureData* Image(const std::string& path);
  std::vector<Blade> blades_;
  size_t blade_ = 0;
  int level_ = 0;  // 0: the blade's entries, 1: an entry's items
  std::vector<int> entry_sel_;
  int item_sel_ = 0;
  float scroll_ = 0.0f;
  bool ensure_visible_ = true;
  uint32_t prev_buttons_ = 0;
  bool first_poll_ = true;
  bool close_requested_ = false;
  int64_t last_guide_close_ms_ = -1;
  int64_t repeat_at_ms_ = 0;
  uint32_t repeat_button_ = 0;
  std::string pending_blade_;
  // Blade slide.
  size_t anim_from_ = 0;
  int64_t anim_start_ms_ = 0;
  // Typed number for a slider.
  bool editing_ = false;
  int edit_row_ = -1;
  std::string edit_text_;
  // Slider drag.
  int drag_row_ = -1;
  double drag_value_ = 0.0;
  float drag_x0_ = 0.0f, drag_x1_ = 0.0f;
  // Mouse.
  int hover_row_ = -1;
  bool hover_back_ = false;
  bool hover_close_ = false;
  // Last frame's list metrics (mouse wheel).
  float s_ = 1.0f;
  float row_h_ = 0.0f;
  bool overflow_ = false;
  // Warp.
  float warp_cx_ = 0.0f, warp_y0_ = 0.0f, warp_h_ = 1.0f, warp_k_ = 0.0f;
  // Mouse targets from the last frame, in nominal (unwarped) coordinates.
  enum HitKind : int {
    kHitBlade, kHitRow, kHitLegend, kHitPanel, kHitBack, kHitClose, kHitSlider, kHitPrev, kHitNext,
  };
  struct HitRect {
    float x0, y0, x1, y1;
    int kind;
    int index;
    std::string name;
  };
  std::vector<HitRect> hits_;
};

}  // namespace rex::ui
