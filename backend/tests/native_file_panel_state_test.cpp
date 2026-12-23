// Dual-pane file panel state shared with the Windows shell: responsive
// local | actions | remote layout, independent per-pane path/selection,
// navigation history, and the upload/download action gates.

#include <cmath>
#include <cstdio>
#include <string>

#include "file_panel_state.h"

namespace {

using namespace molink::files;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_int(int actual, int expected, const char* description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: %d\n  actual:   %d\n",
               description, expected, actual);
}

void expect_eq(const std::string& actual, const std::string& expected,
               const char* description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: %s\n  actual:   %s\n",
               description, expected.c_str(), actual.c_str());
}

void expect_near(float actual, float expected, const char* description) {
  ++checks;
  if (std::fabs(actual - expected) < 0.01f) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: %.2f\n  actual:   %.2f\n",
               description, expected, actual);
}

void test_drawer_width() {
  expect_near(files_drawer_width(760.0f), 729.6f,
              "760px window uses 96vw below the 980px cap");
  expect_near(files_drawer_width(1280.0f), 980.0f,
              "wide window caps the drawer at 980px");
  expect_near(files_drawer_width(0.0f), 0.0f, "zero window has no drawer");
}

void test_side_by_side_layout() {
  const dual_pane_layout layout =
      layout_dual_pane(0.0f, 79.0f, 980.0f, 700.0f);
  expect(layout.mode == dual_layout_mode::side_by_side,
         "wide drawer uses the Web three-column layout");
  expect(layout.show_local() && layout.show_remote(),
         "both panes are visible side by side");
  expect(layout.local.right <= layout.actions.left,
         "local pane ends before the action column");
  expect(layout.actions.right <= layout.remote.left,
         "remote pane starts after the action column");
  expect_near(layout.local.width(), layout.remote.width(),
              "local and remote panes have equal width");
  expect_near(layout.actions.width(), kDualPaneActionWidth,
              "middle action column keeps the Web 74px width");
  expect_near(layout.local.top, layout.remote.top,
              "side-by-side panes share the same top");
  expect_near(layout.local.bottom, layout.remote.bottom,
              "side-by-side panes share the same bottom");
  expect(layout.local.right <= layout.remote.left,
         "no horizontal overlap between panes");
  expect(layout.remote.right <= 972.01f,
         "remote pane respects the drawer padding");
}

void test_stacked_narrow_layout() {
  const dual_pane_layout layout =
      layout_dual_pane(0.0f, 79.0f, 720.0f, 520.0f);
  expect(layout.mode == dual_layout_mode::stacked,
         "narrow drawer stacks the panes vertically");
  expect(layout.show_local() && layout.show_remote(),
         "stacked layout still shows both panes");
  expect(layout.local.bottom <= layout.actions.top,
         "local pane sits above the action bar");
  expect(layout.actions.bottom <= layout.remote.top,
         "remote pane sits below the action bar");
  expect_near(layout.local.width(), layout.remote.width(),
              "stacked panes share the full inner width");
  expect(layout.local.height() > 0.0f && layout.remote.height() > 0.0f,
         "both stacked panes get vertical room");
  expect_near(layout.local.height(), layout.remote.height(),
              "stacked panes split the remaining height evenly");
  expect_near(layout.actions.height(), kDualPaneActionHeight,
              "stacked action bar keeps its compact height");
}

void test_collapsed_and_degenerate_layout() {
  const dual_pane_layout local_collapsed =
      layout_dual_pane(0.0f, 79.0f, 980.0f, 700.0f, collapsed_pane::local);
  expect(local_collapsed.local.empty(),
         "collapsing local hides the local pane");
  expect(local_collapsed.actions.empty(),
         "collapsing a pane also hides the action column");
  expect(!local_collapsed.remote.empty(),
         "the remaining remote pane fills the body");
  expect_near(local_collapsed.remote.width(), 964.0f,
              "remaining pane uses the full padded width");

  const dual_pane_layout remote_collapsed =
      layout_dual_pane(0.0f, 79.0f, 720.0f, 520.0f, collapsed_pane::remote);
  expect(remote_collapsed.remote.empty(),
         "collapsing remote hides the remote pane");
  expect(!remote_collapsed.local.empty(),
         "the remaining local pane fills the body");
  expect_near(remote_collapsed.local.height(), 425.0f,
              "collapsed pane fills the full padded height");

  const dual_pane_layout empty = layout_dual_pane(10.0f, 10.0f, 10.0f, 10.0f);
  expect(empty.local.empty() && empty.actions.empty() && empty.remote.empty(),
         "zero-size drawer yields empty rects");

  const dual_pane_layout tiny =
      layout_dual_pane(0.0f, 0.0f, 400.0f, 40.0f);
  expect(tiny.local.empty() && tiny.actions.empty() && tiny.remote.empty(),
         "too-short stacked drawer refuses to produce overlapping panes");
}

void test_navigation_stack() {
  navigation_stack nav;
  expect(!nav.can_back() && !nav.can_forward(),
         "fresh navigation stack cannot go back or forward");
  nav.reset("/home/me");
  expect_eq(nav.current(), "/home/me", "reset sets the current folder");
  expect(!nav.visit("/home/me"), "visiting the same folder is ignored");
  expect(nav.visit("/home/me/docs"), "visiting a child pushes history");
  expect_eq(nav.current(), "/home/me/docs", "child becomes current");
  expect(nav.can_back() && !nav.can_forward(),
         "after a push only back is available");

  std::string path;
  expect(nav.back(&path), "back succeeds after a push");
  expect_eq(path, "/home/me", "back returns the previous folder");
  expect_eq(nav.current(), "/home/me", "back updates the current folder");
  expect(nav.can_forward(), "back enables forward");
  expect(nav.forward(&path), "forward succeeds");
  expect_eq(path, "/home/me/docs", "forward restores the child");
  expect(nav.back(&path), "back again works");
  expect(nav.visit("/etc"), "navigating after back pushes a new branch");
  expect(!nav.can_forward(), "a new branch drops forward history");
  expect_eq(nav.current(), "/etc", "the new branch becomes current");

  navigation_stack capped;
  capped.reset("/0");
  for (int i = 1; i < 80; ++i) {
    capped.visit("/" + std::to_string(i));
  }
  expect(capped.entries().size() <= 64, "history is bounded to 64 entries");
  expect(capped.can_back(), "a capped history can still go back");
}

void test_independent_panes_and_focus() {
  file_panel_state state;
  expect(state.local.path.empty() && state.remote.path.empty(),
         "both panes start empty");
  expect(state.active == file_pane::local, "local pane starts focused");

  state.local.browse_succeeded("/home/me", "/home/me", "", 3, false);
  state.remote.browse_succeeded("C:\\Users\\me", "C:\\Users\\me", "C:\\", 5,
                                true);
  expect_eq(state.local.path, "/home/me", "local path is recorded locally");
  expect_eq(state.remote.path, "C:\\Users\\me", "remote path is remote");
  expect_int(static_cast<int>(state.local.row_count), 3,
             "local row count is independent");
  expect_int(static_cast<int>(state.remote.row_count), 5,
             "remote row count is independent");
  expect(state.remote.truncated && !state.local.truncated,
         "truncation is per pane");

  state.focus(file_pane::remote);
  expect(state.active == file_pane::remote, "focus switches to remote");
  state.click_row(file_pane::local, 1, false, false);
  expect(state.active == file_pane::local,
         "clicking a local row focuses the local pane");
  expect(state.local.selection.contains(1), "local row selected");
  expect(state.remote.selection.empty(),
         "local selection does not touch remote");

  state.click_row(file_pane::remote, 4, false, false);
  expect(state.active == file_pane::remote,
         "clicking a remote row focuses the remote pane");
  expect(state.remote.selection.contains(4), "remote row selected");
  expect(state.local.selection.size() == 1,
         "remote selection does not touch local");

  state.focus(file_pane::local);
  state.focus(file_pane::remote);
  expect(state.local.selection.contains(1) &&
             state.remote.selection.contains(4),
         "switching focus preserves both selections");

  state.collapse(collapsed_pane::remote);
  expect(state.is_collapsed(file_pane::remote) &&
             !state.is_collapsed(file_pane::local),
         "collapse is reported per pane");
  state.collapse(collapsed_pane::none);
  expect(!state.is_collapsed(file_pane::local) &&
             !state.is_collapsed(file_pane::remote),
         "collapse can be cleared");
}

void test_selection_modes() {
  file_panel_state state;
  state.local.browse_succeeded("/src", "/src", "", 6, false);
  state.remote.browse_succeeded("/dst", "/dst", "", 4, false);

  state.click_row(file_pane::local, 2, false, false);
  expect_int(static_cast<int>(state.local.selection.size()), 1,
             "plain click selects one local row");
  state.click_row(file_pane::local, 4, true, false);
  expect_int(static_cast<int>(state.local.selection.size()), 2,
             "ctrl click adds a local row");
  state.click_row(file_pane::local, 4, true, false);
  expect_int(static_cast<int>(state.local.selection.size()), 1,
             "ctrl click toggles a local row off");

  state.toggle_row(file_pane::local, 5);
  expect(state.local.selection.contains(5), "checkbox toggle selects a row");
  state.toggle_row(file_pane::local, 5);
  expect(!state.local.selection.contains(5),
         "checkbox toggle deselects a row");

  state.click_row(file_pane::local, 0, false, false);
  state.click_row(file_pane::local, 3, false, true);
  expect(state.local.selection.size() == 4 &&
             state.local.selection.contains(0) &&
             state.local.selection.contains(1) &&
             state.local.selection.contains(2) &&
             state.local.selection.contains(3),
         "shift click selects a contiguous range");

  state.click_row(file_pane::local, 5, true, true);
  expect(state.local.selection.size() == 6,
         "ctrl+shift extends the range from the anchor");

  state.toggle_select_all(file_pane::local);
  expect(state.local.selection.empty(),
         "select-all on a full selection clears it");
  state.toggle_select_all(file_pane::local);
  expect(state.local.selection.all_selected(6),
         "select-all selects every local row");
  state.clear_selection(file_pane::local);
  state.invert_selection(file_pane::local);
  expect(state.local.selection.size() == 6,
         "invert on an empty selection selects all rows");
  state.toggle_row(file_pane::local, 1);
  state.toggle_row(file_pane::local, 4);
  state.invert_selection(file_pane::local);
  expect(state.local.selection.size() == 2 &&
             state.local.selection.contains(1) &&
             state.local.selection.contains(4),
         "invert keeps the previously unselected rows");
  expect(state.remote.selection.empty(),
         "inverting local selection leaves the remote pane alone");

  state.set_row_count(file_pane::local, 2);
  expect(state.local.selection.size() == 1 &&
             state.local.selection.contains(1),
         "shrinking rows prunes only out-of-range selections");
  state.set_row_count(file_pane::local, 1);
  expect(state.local.selection.empty(),
         "shrinking rows clears remaining out-of-range selection");

  state.click_row(file_pane::local, 9, false, false);
  state.toggle_row(file_pane::local, 9);
  expect(state.local.selection.empty(),
         "out-of-range clicks and toggles are ignored");
}

void test_action_enablement() {
  file_panel_state state;
  state.local.browse_succeeded("/src", "/src", "", 3, false);
  state.remote.browse_succeeded("C:\\dst", "C:\\Users\\me", "C:\\", 4, false);

  file_action_state actions = action_state_for(state, true, false, false);
  expect(actions.upload == transfer_block::no_selection,
         "upload is blocked without a local selection");
  expect(actions.download == transfer_block::no_selection,
         "download is blocked without a remote selection");
  expect(!actions.upload_enabled() && !actions.download_enabled(),
         "both action buttons start disabled");

  // A remote selection alone must not enable upload, and vice versa.
  state.click_row(file_pane::remote, 1, false, false);
  actions = action_state_for(state, true, false, false);
  expect(actions.upload == transfer_block::no_selection,
         "remote selection does not enable upload");
  expect(actions.download_enabled(),
         "remote selection enables download");

  state.clear_selection(file_pane::remote);
  state.click_row(file_pane::local, 0, false, false);
  actions = action_state_for(state, true, false, false);
  expect(actions.upload_enabled(), "local selection enables upload");
  expect(actions.download == transfer_block::no_selection,
         "local selection does not enable download");

  expect(action_state_for(state, false, false, false).upload ==
             transfer_block::no_target,
         "upload needs a live session");
  expect(action_state_for(state, true, true, false).upload ==
             transfer_block::busy,
         "busy upload blocks the upload action");
  expect(action_state_for(state, true, false, true).download ==
             transfer_block::busy,
         "busy download blocks the download action");
  state.click_row(file_pane::remote, 2, false, false);
  expect(action_state_for(state, true, true, false).download_enabled(),
         "upload busy does not disable download");

  // Empty local listing removes the source even with a selected index.
  state.local.browse_succeeded("", "/home/me", "", 0, false);
  expect(state.local.selection.empty(),
         "listing roots clears old selection");
  actions = action_state_for(state, true, false, false);
  expect(actions.upload == transfer_block::no_selection,
         "roots view with no rows has no local source selection");
  expect(actions.upload == transfer_block::no_selection ||
             actions.upload == transfer_block::no_source,
         "empty local state never enables upload");
}

void test_empty_and_invalid_input_states() {
  file_panel_state state;
  state.local.browse_succeeded("/empty", "/home/me", "/home", 0, false);
  state.remote.browse_succeeded("/empty", "/home/me", "/home", 0, false);
  expect_int(static_cast<int>(state.local.row_count), 0,
             "empty folder has zero rows");
  expect_int(static_cast<int>(state.remote.row_count), 0,
             "empty remote folder has zero rows");
  state.toggle_select_all(file_pane::local);
  expect(state.local.selection.empty(),
         "select-all on an empty folder selects nothing");
  state.toggle_select_all(file_pane::remote);
  expect(state.remote.selection.empty(),
         "remote select-all on an empty folder selects nothing");

  // Invalid remote input: begin_browse clears stale selection, failure keeps
  // the previous listing visible but marks the target invalid.
  state.remote.browse_succeeded("C:\\valid", "C:\\Users\\me", "C:\\", 2, false);
  state.click_row(file_pane::remote, 0, false, false);
  state.remote.begin_browse("C:\\missing");
  expect(state.remote.loading, "browsing marks the pane loading");
  expect(state.remote.selection.empty(),
         "starting a browse drops the old remote selection");
  expect_eq(state.remote.path, "C:\\valid",
            "the old remote listing stays until the answer");
  state.remote.browse_failed("no such folder");
  expect(!state.remote.loading, "a failed browse stops loading");
  expect_eq(state.remote.error, "no such folder",
            "a failed browse keeps the inline error");
  expect_eq(state.remote.path, "C:\\valid",
            "a failed browse does not replace the displayed path");
  expect_int(static_cast<int>(state.remote.row_count), 2,
             "a failed browse keeps the displayed rows");
  state.click_row(file_pane::local, 0, false, false);
  state.local.browse_succeeded("/src", "/home/me", "/home", 2, false);
  state.click_row(file_pane::local, 0, false, false);
  expect(action_state_for(state, true, false, false).upload ==
             transfer_block::no_target,
         "an invalid remote path blocks upload even with local selection");
  state.remote.browse_succeeded("C:\\valid", "C:\\Users\\me", "C:\\", 2, false);
  expect(action_state_for(state, true, false, false).upload_enabled(),
         "a successful browse clears the invalid target");

  // Too many / unsafe? Local failure also keeps the last good path and rows.
  state.local.begin_browse("Z:\\missing");
  state.local.browse_failed("no such folder");
  expect_eq(state.local.path, "/src", "local failure keeps the prior path");
  expect_int(static_cast<int>(state.local.row_count), 2,
             "local failure keeps the prior rows");
  expect(!state.local.error.empty(), "local failure records the reason");

  // Navigating to roots resets the parent and keeps history entries.
  state.remote.browse_succeeded("", "C:\\Users\\me", "", 3, false);
  expect_eq(state.remote.path, "", "roots view has an empty path");
  expect_eq(state.remote.parent, "", "roots view has no parent");
  expect_int(static_cast<int>(state.remote.row_count), 3,
             "roots view lists drives");
}

}  // namespace

int main() {
  test_drawer_width();
  test_side_by_side_layout();
  test_stacked_narrow_layout();
  test_collapsed_and_degenerate_layout();
  test_navigation_stack();
  test_independent_panes_and_focus();
  test_selection_modes();
  test_action_enablement();
  test_empty_and_invalid_input_states();
  std::printf("native_file_panel_state: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
