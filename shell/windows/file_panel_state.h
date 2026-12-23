// Pure dual-pane file-panel state shared by the native shell and its Linux
// tests.
//
// This header deliberately has no Win32 dependency. It mirrors the Web
// FileTransferPanel layout (local | actions | remote), keeps each pane's
// path/selection independent, and tracks the folder navigation stack and the
// per-direction action gates. The Win32 calls (FindFirstFileW, Direct2D,
// session_client) stay in ui_kit_demo.cpp and session_client.cpp.
#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "file_panel_logic.h"

namespace molink::files {

enum class file_pane { local = 0, remote = 1 };

struct panel_rect {
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;

  float width() const { return right > left ? right - left : 0.0f; }
  float height() const { return bottom > top ? bottom - top : 0.0f; }
  bool empty() const { return width() <= 0.0f || height() <= 0.0f; }
};

// Web FileTransferPanel drawer: `w-[min(96vw,980px)]`.
constexpr float kDualPaneMaxWidth = 980.0f;
constexpr float kDualPaneMinWidth = 760.0f;
constexpr float kDualPaneActionWidth = 74.0f;
constexpr float kDualPaneActionHeight = 44.0f;
constexpr float kDualPaneGap = 6.0f;
constexpr float kDualPanePadding = 8.0f;

inline float files_drawer_width(float window_width) {
  if (!(window_width > 0.0f)) return 0.0f;
  const float scaled = window_width * 0.96f;
  return scaled < kDualPaneMaxWidth ? scaled : kDualPaneMaxWidth;
}

enum class dual_layout_mode { side_by_side, stacked };
enum class collapsed_pane { none, local, remote };

struct dual_pane_layout {
  dual_layout_mode mode = dual_layout_mode::side_by_side;
  collapsed_pane collapsed = collapsed_pane::none;
  panel_rect local;
  panel_rect actions;
  panel_rect remote;

  bool show_local() const { return !local.empty(); }
  bool show_remote() const { return !remote.empty(); }
};

/// Splits the drawer body into the local pane, the middle upload/download
/// column and the remote pane. Wide drawers use the Web's three-column grid;
/// narrow drawers stack local above remote with a horizontal action bar so a
/// minimum-size window still shows both listings. Collapsing one pane gives
/// the other the whole body.
inline dual_pane_layout layout_dual_pane(float left, float top, float right,
                                         float bottom,
                                         collapsed_pane collapsed =
                                             collapsed_pane::none) {
  dual_pane_layout out;
  out.collapsed = collapsed;
  if (!(right > left) || !(bottom > top)) return out;
  const float width = right - left;
  out.mode = width >= kDualPaneMinWidth ? dual_layout_mode::side_by_side
                                        : dual_layout_mode::stacked;
  const float inner_left = left + kDualPanePadding;
  const float inner_right = right - kDualPanePadding;
  const float inner_top = top + kDualPanePadding;
  const float inner_bottom = bottom - kDualPanePadding;
  if (!(inner_right > inner_left) || !(inner_bottom > inner_top)) return out;

  if (collapsed == collapsed_pane::local) {
    out.remote = {inner_left, inner_top, inner_right, inner_bottom};
    return out;
  }
  if (collapsed == collapsed_pane::remote) {
    out.local = {inner_left, inner_top, inner_right, inner_bottom};
    return out;
  }

  if (out.mode == dual_layout_mode::side_by_side) {
    const float available = (inner_right - inner_left) - kDualPaneActionWidth -
                            2.0f * kDualPaneGap;
    if (available > 0.0f) {
      const float half = available / 2.0f;
      out.local = {inner_left, inner_top, inner_left + half, inner_bottom};
      out.actions = {out.local.right + kDualPaneGap, inner_top,
                     out.local.right + kDualPaneGap + kDualPaneActionWidth,
                     inner_bottom};
      out.remote = {out.actions.right + kDualPaneGap, inner_top, inner_right,
                    inner_bottom};
      return out;
    }
    out.mode = dual_layout_mode::stacked;
  }

  const float available_h = (inner_bottom - inner_top) -
                            kDualPaneActionHeight - 2.0f * kDualPaneGap;
  if (!(available_h > 0.0f)) return out;
  const float half_h = available_h / 2.0f;
  out.local = {inner_left, inner_top, inner_right, inner_top + half_h};
  out.actions = {inner_left, out.local.bottom + kDualPaneGap, inner_right,
                 out.local.bottom + kDualPaneGap + kDualPaneActionHeight};
  out.remote = {inner_left, out.actions.bottom + kDualPaneGap, inner_right,
                inner_bottom};
  return out;
}

// ---------------------------------------------------------------------------
// Folder navigation history (up/home/crumb jumps)
// ---------------------------------------------------------------------------

class navigation_stack {
 public:
  void reset(const std::string& path) {
    entries_.assign(1, path);
    index_ = 0;
  }

  /// Records a new displayed folder. Returns false when it is already the
  /// current entry. Forward entries are dropped, like a browser history.
  bool visit(const std::string& path) {
    if (entries_.empty()) {
      entries_.assign(1, path);
      index_ = 0;
      return true;
    }
    if (entries_[index_] == path) return false;
    entries_.resize(index_ + 1);
    if (entries_.size() >= kMaxEntries) {
      entries_.erase(entries_.begin());
      --index_;
    }
    entries_.push_back(path);
    index_ = entries_.size() - 1;
    return true;
  }

  bool can_back() const { return index_ > 0; }
  bool can_forward() const { return !entries_.empty() && index_ + 1 < entries_.size(); }

  bool back(std::string* path) {
    if (!can_back()) return false;
    --index_;
    if (path != nullptr) *path = entries_[index_];
    return true;
  }

  bool forward(std::string* path) {
    if (!can_forward()) return false;
    ++index_;
    if (path != nullptr) *path = entries_[index_];
    return true;
  }

  const std::string& current() const {
    static const std::string kEmpty;
    return entries_.empty() ? kEmpty : entries_[index_];
  }
  const std::vector<std::string>& entries() const { return entries_; }
  std::size_t index() const { return index_; }

 private:
  static constexpr std::size_t kMaxEntries = 64;
  std::vector<std::string> entries_;
  std::size_t index_ = 0;
};

// ---------------------------------------------------------------------------
// One pane's listing + selection state
// ---------------------------------------------------------------------------

struct pane_state {
  std::string path;    ///< displayed folder ("" is the roots/drives view)
  std::string input;   ///< path box text
  std::string root;    ///< home / root reported by the listing
  std::string parent;  ///< listing.parent ("" at a volume/share root)
  std::string error;   ///< inline failure, empty when the listing is valid
  bool loading = false;
  bool truncated = false;
  bool roots_open = false;
  int scroll = 0;
  std::size_t row_count = 0;
  selection_model selection;
  navigation_stack history;

  /// A requested navigation: keep the current rows visible until the answer
  /// arrives, but drop the stale selection and remember what was typed.
  void begin_browse(const std::string& target) {
    loading = true;
    error.clear();
    roots_open = false;
    input = target;
    selection.clear();
    scroll = 0;
  }

  /// Inline failure: the previous listing (path/rows) stays on screen so a
  /// mistyped path never looks like an empty folder.
  void browse_failed(const std::string& message) {
    loading = false;
    error = message;
  }

  void browse_succeeded(const std::string& listed_path,
                        const std::string& listed_root,
                        const std::string& listed_parent,
                        std::size_t rows, bool truncated_listing) {
    loading = false;
    error.clear();
    roots_open = false;
    path = listed_path;
    input = listed_path;
    if (!listed_root.empty()) root = listed_root;
    parent = listed_parent;
    row_count = rows;
    truncated = truncated_listing;
    scroll = 0;
    selection.clear();
    history.visit(listed_path);
  }
};

// ---------------------------------------------------------------------------
// Two independent panes + focus/collapse + action gates
// ---------------------------------------------------------------------------

struct file_panel_state {
  pane_state local;
  pane_state remote;
  file_pane active = file_pane::local;
  collapsed_pane collapsed = collapsed_pane::none;

  pane_state& pane(file_pane which) {
    return which == file_pane::local ? local : remote;
  }
  const pane_state& pane(file_pane which) const {
    return which == file_pane::local ? local : remote;
  }

  void focus(file_pane which) { active = which; }
  void collapse(collapsed_pane which) { collapsed = which; }
  bool is_collapsed(file_pane which) const {
    return (which == file_pane::local && collapsed == collapsed_pane::local) ||
           (which == file_pane::remote &&
            collapsed == collapsed_pane::remote);
  }

  void set_row_count(file_pane which, std::size_t count) {
    pane_state& p = pane(which);
    p.row_count = count;
    if (p.selection.empty()) return;
    bool needs_prune = false;
    for (std::size_t index : p.selection.indexes()) {
      if (index >= count) {
        needs_prune = true;
        break;
      }
    }
    if (!needs_prune) return;
    selection_model kept;
    for (std::size_t index : p.selection.indexes()) {
      if (index < count) kept.toggle(index);
    }
    p.selection = kept;
  }

  void click_row(file_pane which, std::size_t index, bool ctrl, bool shift) {
    pane_state& p = pane(which);
    if (index >= p.row_count) return;
    p.selection.click(index, ctrl, shift, p.row_count);
    active = which;
  }

  void toggle_row(file_pane which, std::size_t index) {
    pane_state& p = pane(which);
    if (index >= p.row_count) return;
    p.selection.toggle(index);
    active = which;
  }

  /// Toggles between select-all and clear, matching the Web header checkbox.
  void toggle_select_all(file_pane which) {
    pane_state& p = pane(which);
    if (p.row_count == 0) {
      p.selection.clear();
      return;
    }
    if (p.selection.all_selected(p.row_count)) {
      p.selection.clear();
    } else {
      p.selection.select_all(p.row_count);
    }
  }

  void invert_selection(file_pane which) {
    pane_state& p = pane(which);
    p.selection.invert(p.row_count);
    active = which;
  }

  void clear_selection(file_pane which) { pane(which).selection.clear(); }

  bool has_local_source() const {
    return !local.path.empty() || local.row_count > 0;
  }
  bool has_remote_target(bool session_live) const {
    return session_live && !remote.path.empty() && remote.error.empty();
  }
};

struct file_action_state {
  transfer_block upload = transfer_block::no_selection;
  transfer_block download = transfer_block::no_selection;

  bool upload_enabled() const { return upload == transfer_block::none; }
  bool download_enabled() const { return download == transfer_block::none; }
};

inline file_action_state action_state_for(const file_panel_state& state,
                                          bool session_live,
                                          bool upload_busy,
                                          bool download_busy) {
  file_action_state out;
  out.upload = upload_block_reason(state.local.selection.size(),
                                   state.has_local_source(),
                                   state.has_remote_target(session_live),
                                   upload_busy);
  out.download = download_block_reason(state.remote.selection.size(),
                                       download_busy);
  return out;
}

}  // namespace molink::files
