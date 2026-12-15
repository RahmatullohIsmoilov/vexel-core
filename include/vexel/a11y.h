/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 The VexelUI Authors
 *
 * vexel/a11y.h -- Layer 1 accessibility tree (vexel-a11y).
 *
 * The shape of this API follows the AccessKit C bridge that Phase 2
 * integrates (accesskit-c), so the Phase 2 implementation is a direct
 * translation:
 *
 *   vx_a11y_node_id            -> accesskit_node_id (uint64_t)
 *   enum vx_a11y_role          -> accesskit_role
 *   enum vx_a11y_action        -> accesskit_action
 *   vx_a11y_action_request     -> accesskit_action_request
 *   vx_a11y_action_fn          -> the adapter's action handler callback
 *   vx_a11y_tree_set_focus     -> accesskit_tree_update focus
 *   vx_a11y_tree_publish       -> build an accesskit_tree_update and push it
 *                                 to the platform adapter
 *   vx_a11y_tree_attach        -> Windows subclassing adapter (HWND) or the
 *                                 Unix AT-SPI adapter
 *
 * Threading: build and change the tree on one thread (normally the UI
 * thread). Platform adapters read it from their own threads (AT-SPI on
 * Linux; on Windows, UI Automation calls arrive on the window's thread),
 * so every function takes the tree's internal lock; none of them calls back
 * into your code while holding it.
 *
 * Typical use:
 *
 *   vx_a11y_tree_create(&tree);              before the window is shown
 *   ... add nodes, labels, bounds ...
 *   vx_a11y_tree_attach(tree, &surface);     Windows: create the window with
 *                                            VX_WINDOW_HIDDEN, attach, then
 *                                            vx_window_show
 *   loop: change nodes, then vx_a11y_tree_publish(tree) once per frame
 *
 * Publishing sends only the nodes changed since the last publish, and does
 * nothing (no allocation, no IPC) while no assistive technology is
 * listening. Without AccessKit in the build, attach returns
 * VX_ERROR_UNSUPPORTED and the in-memory tree keeps working.
 */
#ifndef VEXEL_A11Y_H
#define VEXEL_A11Y_H

#include "vexel/base.h"

#if defined(VX_STATIC)
#  define VX_A11Y_API
#elif defined(VX_BUILDING_A11Y)
#  define VX_A11Y_API VX_DLL_EXPORT
#else
#  define VX_A11Y_API VX_DLL_IMPORT
#endif

typedef struct vx_a11y_tree vx_a11y_tree;
typedef struct vx_a11y_node vx_a11y_node;

/* Stable node identifier, unique within a tree. 0 is invalid.
 * Same width and meaning as accesskit_node_id. */
typedef uint64_t vx_a11y_node_id;

/* Subset of accesskit_role used by the core widgets. */
enum vx_a11y_role {
    VX_A11Y_ROLE_UNKNOWN = 0,      /* accesskit: Unknown */
    VX_A11Y_ROLE_WINDOW = 1,       /* accesskit: Window */
    VX_A11Y_ROLE_GROUP = 2,        /* accesskit: Group */
    VX_A11Y_ROLE_BUTTON = 3,       /* accesskit: Button */
    VX_A11Y_ROLE_LABEL = 4,        /* accesskit: Label */
    VX_A11Y_ROLE_TEXT_INPUT = 5,   /* accesskit: TextInput */
    VX_A11Y_ROLE_CHECKBOX = 6,     /* accesskit: CheckBox */
    VX_A11Y_ROLE_SWITCH = 7,       /* accesskit: Switch */
    VX_A11Y_ROLE_SLIDER = 8,       /* accesskit: Slider */
    VX_A11Y_ROLE_LIST = 9,         /* accesskit: List */
    VX_A11Y_ROLE_LIST_ITEM = 10,   /* accesskit: ListItem */
    VX_A11Y_ROLE_MENU = 11,        /* accesskit: Menu */
    VX_A11Y_ROLE_MENU_ITEM = 12,   /* accesskit: MenuItem */
    VX_A11Y_ROLE_DIALOG = 13,      /* accesskit: Dialog */
    VX_A11Y_ROLE_SCROLL_VIEW = 14, /* accesskit: ScrollView */
    VX_A11Y_ROLE_COMBO_BOX = 15,   /* accesskit: ComboBox */
    VX_A11Y_ROLE_MULTILINE_TEXT_INPUT = 16, /* accesskit: MultilineTextInput */
    VX_A11Y_ROLE_DOCUMENT = 17,    /* accesskit: Document */
    VX_A11Y_ROLE_RADIO_BUTTON = 18, /* accesskit: RadioButton (CHECKED = selected) */
    VX_A11Y_ROLE_RADIO_GROUP = 19,  /* accesskit: RadioGroup */
    VX_A11Y_ROLE_TAB_LIST = 20,     /* accesskit: TabList */
    VX_A11Y_ROLE_TAB = 21,          /* accesskit: Tab (SELECTED = the current tab) */
    VX_A11Y_ROLE_TAB_PANEL = 22,    /* accesskit: TabPanel */
    VX_A11Y_ROLE_PROGRESS_BAR = 23, /* accesskit: ProgressIndicator (numeric value) */
    VX_A11Y_ROLE_TOOLTIP = 24,      /* accesskit: Tooltip */
    VX_A11Y_ROLE_TREE = 25,         /* accesskit: Tree */
    VX_A11Y_ROLE_TREE_ITEM = 26,    /* accesskit: TreeItem (level; EXPANDABLE) */
    VX_A11Y_ROLE_MENU_BAR = 27,     /* accesskit: MenuBar */
    VX_A11Y_ROLE_SPIN_BUTTON = 28,  /* accesskit: SpinButton (numeric value) */
    VX_A11Y_ROLE_SPLITTER = 29,     /* accesskit: Splitter (numeric value) */
    VX_A11Y_ROLE_IMAGE = 30,        /* accesskit: Image (label = alternative text) */
    VX_A11Y_ROLE_TABLE = 31,        /* accesskit: Table (table size) */
    VX_A11Y_ROLE_ROW = 32,          /* accesskit: Row (table index) */
    VX_A11Y_ROLE_CELL = 33,         /* accesskit: Cell (table index) */
    VX_A11Y_ROLE_COLUMN_HEADER = 34,/* accesskit: ColumnHeader (table index) */
    VX_A11Y_ROLE_GRID = 35,         /* accesskit: Grid (table size) */
    VX_A11Y_ROLE_GRID_CELL = 36,    /* accesskit: GridCell (table index) */
    VX_A11Y_ROLE_MENU_ITEM_CHECKBOX = 37 /* accesskit: MenuItemCheckBox (CHECKED) */
};

/* Actions assistive technology can request (subset of accesskit_action). */
enum vx_a11y_action {
    VX_A11Y_ACTION_CLICK = 0,
    VX_A11Y_ACTION_FOCUS = 1,
    VX_A11Y_ACTION_BLUR = 2,
    VX_A11Y_ACTION_INCREMENT = 3,
    VX_A11Y_ACTION_DECREMENT = 4,
    VX_A11Y_ACTION_SCROLL_INTO_VIEW = 5,
    VX_A11Y_ACTION_SET_VALUE = 6,
    VX_A11Y_ACTION_SHOW_CONTEXT_MENU = 7,
    VX_A11Y_ACTION_SET_TEXT_SELECTION = 8, /* request.anchor / request.focus */
    VX_A11Y_ACTION_EXPAND = 9,  /* open a tree item, menu or popup */
    VX_A11Y_ACTION_COLLAPSE = 10
};

/* Layout direction of a tab list, menu bar, splitter or slider
 * (vx_a11y_node_set_orientation). */
enum vx_a11y_orientation {
    VX_A11Y_ORIENTATION_NONE = 0,
    VX_A11Y_ORIENTATION_HORIZONTAL = 1,
    VX_A11Y_ORIENTATION_VERTICAL = 2
};

/* vx_a11y_node_set_table_index: no row or no column. */
#define VX_A11Y_NO_INDEX 0xFFFFFFFFU

/* Reading direction of a text run (accesskit_text_direction). */
enum vx_a11y_text_direction {
    VX_A11Y_TEXT_LTR = 0,
    VX_A11Y_TEXT_RTL = 1
};

/* A caret position inside the text runs of one node: `character` counts
 * characters (vx_a11y_text_run.char_lengths entries) from the start of
 * run `run`, and may equal the run's char_count (after its last one). */
typedef struct vx_a11y_text_position {
    uint32_t run;
    uint32_t character;
} vx_a11y_text_position;

/*
 * Text content of a text input, document or label, the way screen readers
 * and UI Automation's TextPattern (AT-SPI Text on Linux) walk it: a list of
 * runs, normally one per visual line, each split into "characters", the
 * steps a caret makes (grapheme clusters). Maps to AccessKit TextRun nodes.
 */
typedef struct vx_a11y_text_run {
    uint32_t struct_size;        /* sizeof(vx_a11y_text_run) */
    uint32_t direction;          /* enum vx_a11y_text_direction */
    const char *text_utf8;       /* the run's text; ends with "\n" when the
                                    line ends a paragraph (not when it wraps) */
    size_t text_length;          /* bytes */
    vx_rect bounds;              /* logical pixels relative to the window
                                    client area, like node bounds */
    const uint8_t *char_lengths; /* bytes of each character; char_count
                                    entries, each >= 1, summing to
                                    text_length */
    const float *char_positions; /* NULL, or the start of each character
                                    measured from the run's leading edge
                                    (left for LTR, right for RTL) */
    const float *char_widths;    /* NULL, or the advance of each character */
    const uint8_t *word_starts;  /* NULL, or the character index at which
                                    each word starts, ascending */
    uint32_t char_count;         /* at most 255 when word_starts is used */
    uint32_t word_count;
} vx_a11y_text_run;

/* Node state. Keyboard focus is tree-level (vx_a11y_tree_set_focus), as in
 * AccessKit, so it is not a node flag. */
enum vx_a11y_state_flags {
    VX_A11Y_STATE_FOCUSABLE = 1U << 0,
    VX_A11Y_STATE_DISABLED = 1U << 1,
    VX_A11Y_STATE_CHECKED = 1U << 2,
    VX_A11Y_STATE_EXPANDED = 1U << 3,
    VX_A11Y_STATE_HIDDEN = 1U << 4,
    VX_A11Y_STATE_SELECTED = 1U << 5, /* list item / option selected */
    VX_A11Y_STATE_MODAL = 1U << 6,    /* dialog that blocks the rest */
    /* Has an expanded/collapsed state (tree items with children, menu bar
     * items, popup buttons); EXPANDED says which. Combo boxes and menu
     * items always have one. */
    VX_A11Y_STATE_EXPANDABLE = 1U << 7
};

typedef struct vx_a11y_action_request {
    uint32_t struct_size;   /* sizeof(vx_a11y_action_request) */
    uint32_t action;        /* enum vx_a11y_action */
    vx_a11y_node_id target;
    const char *value_utf8; /* VX_A11Y_ACTION_SET_VALUE only, else NULL */
    /* VX_A11Y_ACTION_SET_TEXT_SELECTION only: the selection to make in the
     * target's text runs (anchor == focus for a caret). */
    vx_a11y_text_position anchor;
    vx_a11y_text_position focus;
} vx_a11y_action_request;

/* Called by the platform adapter when assistive technology requests an
 * action (Narrator "invoke", Orca activating a button, ...). It may run on a
 * thread other than the UI thread: post the request to your event loop
 * (your own queue, then vx_wake_event_loop) rather than touching UI
 * state directly. `request` and its strings are valid only during the call. */
typedef void (*vx_a11y_action_fn)(const vx_a11y_action_request *request,
                                  void *userdata);

VX_EXTERN_C_BEGIN

VX_A11Y_API vx_result vx_a11y_tree_create(vx_a11y_tree **out_tree);
VX_A11Y_API void vx_a11y_tree_destroy(vx_a11y_tree *tree);

/* Root node (role WINDOW), owned by the tree. */
VX_A11Y_API vx_a11y_node *vx_a11y_tree_root(vx_a11y_tree *tree);
VX_A11Y_API size_t vx_a11y_tree_node_count(const vx_a11y_tree *tree);

/* Read-only navigation (tests, inspection tools): the node with `id` (NULL
 * if none), a node's parent (NULL for the root) and its children in order.
 * Handles stay valid until the node is removed. */
VX_A11Y_API vx_a11y_node *vx_a11y_tree_find(const vx_a11y_tree *tree, vx_a11y_node_id id);
VX_A11Y_API vx_a11y_node *vx_a11y_node_parent(const vx_a11y_node *node);
VX_A11Y_API size_t vx_a11y_node_child_count(const vx_a11y_node *node);
VX_A11Y_API vx_a11y_node *vx_a11y_node_child_at(const vx_a11y_node *node, size_t index);

/* Creates a child owned by the tree. */
VX_A11Y_API vx_result vx_a11y_node_add_child(vx_a11y_node *parent,
                                             uint32_t role,
                                             vx_a11y_node **out_child);

VX_A11Y_API vx_a11y_node_id vx_a11y_node_get_id(const vx_a11y_node *node);
VX_A11Y_API uint32_t vx_a11y_node_get_role(const vx_a11y_node *node);
VX_A11Y_API vx_result vx_a11y_node_set_label(vx_a11y_node *node,
                                             const char *label_utf8);
/* Copies the label into `buffer` (NUL-terminated, truncated). Returns the
 * full label length in bytes. */
VX_A11Y_API size_t vx_a11y_node_get_label(const vx_a11y_node *node,
                                          char *buffer, size_t buffer_size);
/* Logical pixels relative to the window client area. */
VX_A11Y_API vx_result vx_a11y_node_set_bounds(vx_a11y_node *node,
                                              const vx_rect *bounds);
VX_A11Y_API vx_result vx_a11y_node_set_state(vx_a11y_node *node,
                                             uint32_t state_flags);
VX_A11Y_API uint32_t vx_a11y_node_get_state(const vx_a11y_node *node);
/* Declare that `node` supports `action` (enum vx_a11y_action). */
VX_A11Y_API vx_result vx_a11y_node_add_action(vx_a11y_node *node,
                                              uint32_t action);
VX_A11Y_API bool vx_a11y_node_supports_action(const vx_a11y_node *node,
                                              uint32_t action);

/* Keyboard focus for the whole tree; 0 clears it. */
VX_A11Y_API vx_result vx_a11y_tree_set_focus(vx_a11y_tree *tree,
                                             vx_a11y_node_id node_id);
VX_A11Y_API vx_a11y_node_id vx_a11y_tree_get_focus(const vx_a11y_tree *tree);

VX_A11Y_API vx_result vx_a11y_tree_set_action_handler(vx_a11y_tree *tree,
                                                      vx_a11y_action_fn handler,
                                                      void *userdata);
/* Deliver `request` to the action handler on the calling thread, as an
 * assistive technology request would arrive (tests and UI automation).
 * VX_ERROR_NOT_FOUND if the target node does not exist, INVALID_STATE if
 * no handler is set. */
VX_A11Y_API vx_result vx_a11y_tree_dispatch_action(vx_a11y_tree *tree,
                                                  const vx_a11y_action_request *request);

/* Optional text of the node: the current value of an input, slider or
 * combo box (VALUE), and a longer description read after the label
 * (DESCRIPTION). NULL or "" clears it. */
VX_A11Y_API vx_result vx_a11y_node_set_value(vx_a11y_node *node,
                                             const char *value_utf8);
VX_A11Y_API vx_result vx_a11y_node_set_description(vx_a11y_node *node,
                                                   const char *description_utf8);
/* Copies the VALUE text like vx_a11y_node_get_label. */
VX_A11Y_API size_t vx_a11y_node_get_value(const vx_a11y_node *node,
                                          char *buffer, size_t buffer_size);
VX_A11Y_API size_t vx_a11y_node_get_description(const vx_a11y_node *node,
                                                char *buffer, size_t buffer_size);

/* Numeric value of a slider (or progress, scroll position): UI Automation's
 * RangeValue pattern and AT-SPI's Value interface. `step` 0 means none.
 * Non-finite numbers or min > max: VX_ERROR_INVALID_ARGUMENT. */
VX_A11Y_API vx_result vx_a11y_node_set_numeric_value(vx_a11y_node *node,
                                                     double value, double min,
                                                     double max, double step);
VX_A11Y_API vx_result vx_a11y_node_clear_numeric_value(vx_a11y_node *node);
/* VX_ERROR_NOT_FOUND when the node has no numeric value. */
VX_A11Y_API vx_result vx_a11y_node_get_numeric_value(const vx_a11y_node *node,
                                                     double *out_value);

/* Place of a list item, option or radio button among its siblings, for
 * lists that publish only their visible rows (virtualized): "5 of 10000".
 * `position` counts from 1; both 0 clears it. */
VX_A11Y_API vx_result vx_a11y_node_set_position_in_set(vx_a11y_node *node,
                                                       uint32_t position,
                                                       uint32_t set_size);

/* Depth of a tree item, counting from 1 for top-level items; 0 clears it.
 * Lets a virtualized tree publish its visible rows as siblings. */
VX_A11Y_API vx_result vx_a11y_node_set_level(vx_a11y_node *node, uint32_t level);
VX_A11Y_API uint32_t vx_a11y_node_get_level(const vx_a11y_node *node);

/* The key combination that runs a menu item or button from anywhere in
 * the window, as screen readers announce it ("Ctrl+S"; UI Automation
 * AcceleratorKey), and the mnemonic key that picks it while its menu is
 * open ("F" for "&File"; AccessKey). NULL or "" clears it. */
VX_A11Y_API vx_result vx_a11y_node_set_keyboard_shortcut(vx_a11y_node *node,
                                                         const char *shortcut_utf8);
VX_A11Y_API vx_result vx_a11y_node_set_access_key(vx_a11y_node *node,
                                                  const char *key_utf8);
/* Copy like vx_a11y_node_get_label. */
VX_A11Y_API size_t vx_a11y_node_get_keyboard_shortcut(const vx_a11y_node *node,
                                                      char *buffer, size_t buffer_size);
VX_A11Y_API size_t vx_a11y_node_get_access_key(const vx_a11y_node *node,
                                               char *buffer, size_t buffer_size);

/* Tables and grids (UI Automation Table/Grid, AT-SPI Table): the TABLE or
 * GRID node gives the whole size, which a virtualized table can publish
 * while it has nodes only for the rows on screen; 0 x 0 clears it. Rows,
 * cells and column headers give their place from 0 (VX_A11Y_NO_INDEX:
 * none, e.g. the column of a row). */
VX_A11Y_API vx_result vx_a11y_node_set_table_size(vx_a11y_node *node, uint32_t row_count,
                                                  uint32_t column_count);
VX_A11Y_API vx_result vx_a11y_node_set_table_index(vx_a11y_node *node, uint32_t row_index,
                                                   uint32_t column_index);
/* VX_ERROR_NOT_FOUND when the node has no index. */
VX_A11Y_API vx_result vx_a11y_node_get_table_index(const vx_a11y_node *node,
                                                   uint32_t *out_row_index,
                                                   uint32_t *out_column_index);

/* enum vx_a11y_orientation. */
VX_A11Y_API vx_result vx_a11y_node_set_orientation(vx_a11y_node *node, uint32_t orientation);

/* Replaces the node's text runs (copied); count 0 removes them. Give runs
 * to every TEXT_INPUT, MULTILINE_TEXT_INPUT and DOCUMENT node: without
 * them it has no text pattern, so screen readers cannot read it by
 * character, word or line, and Accessibility Insights reports
 * ControlShouldSupportTextPattern. Returns VX_ERROR_INVALID_ARGUMENT for
 * invalid UTF-8, lengths that do not add up, a character cut in the middle
 * of a UTF-8 sequence, or word starts out of order. A selection that no
 * longer fits is cleared. */
VX_A11Y_API vx_result vx_a11y_node_set_text_runs(vx_a11y_node *node,
                                                 const vx_a11y_text_run *runs,
                                                 uint32_t count);
VX_A11Y_API uint32_t vx_a11y_node_get_text_run_count(const vx_a11y_node *node);

/* The caret (anchor == focus) or selection inside the node's text runs;
 * VX_ERROR_INVALID_ARGUMENT if a position is past them. clear removes it. */
VX_A11Y_API vx_result vx_a11y_node_set_text_selection(vx_a11y_node *node,
                                                      vx_a11y_text_position anchor,
                                                      vx_a11y_text_position focus);
VX_A11Y_API vx_result vx_a11y_node_clear_text_selection(vx_a11y_node *node);
/* VX_ERROR_NOT_FOUND when the node has no selection. */
VX_A11Y_API vx_result vx_a11y_node_get_text_selection(const vx_a11y_node *node,
                                                      vx_a11y_text_position *out_anchor,
                                                      vx_a11y_text_position *out_focus);

/* Removes `node` and all its descendants from the tree (the root cannot be
 * removed). The handles become invalid. If the focus was inside, it moves
 * to the root. */
VX_A11Y_API vx_result vx_a11y_node_remove(vx_a11y_node *node);

/* Moves `node` and its descendants under `new_parent`, before child
 * position `index` (SIZE_MAX: last), in the same tree or another one (a
 * widget moved to another window). The handles stay valid; in another tree
 * the moved nodes get new ids (read them again with vx_a11y_node_get_id).
 * `new_parent` must not be inside the moved subtree; the root cannot move.
 * If the focus was inside and the tree changes, it moves to the old tree's
 * root. */
VX_A11Y_API vx_result vx_a11y_node_move(vx_a11y_node *node, vx_a11y_node *new_parent, size_t index);

/* Physical pixels per logical pixel (vx_surface_desc.dpi_scale); node
 * bounds are logical and scaled by this when published. attach takes the
 * initial value from the surface; call again on VX_EVENT_DPI_CHANGED. */
VX_A11Y_API vx_result vx_a11y_tree_set_scale(vx_a11y_tree *tree, float dpi_scale);

/* Linux (X11) only, ignored elsewhere: the window's position on screen in
 * physical pixels, outer = frame included, inner = client area. AT-SPI
 * reports node positions relative to it. Take both from
 * vx_window_get_screen_bounds() (outer = frame, inner = client) after
 * attaching and on every VX_EVENT_MOVE. Without it (Wayland, where window
 * positions are unknown to clients) AT-SPI positions are window-relative. */
VX_A11Y_API vx_result vx_a11y_tree_set_window_bounds(vx_a11y_tree *tree,
                                                     const vx_rect *outer,
                                                     const vx_rect *inner);

/* Linux only, ignored on Windows (the adapter sees WM_SETFOCUS itself):
 * whether the window has keyboard focus (VX_EVENT_FOCUS). */
VX_A11Y_API vx_result vx_a11y_tree_set_window_focused(vx_a11y_tree *tree,
                                                      bool focused);

/* Binds the tree to a native window through the AccessKit platform adapter:
 *   VX_SURFACE_WIN32    UI Automation provider for the HWND (subclasses
 *                       its window procedure). Call on the window's thread
 *                       BEFORE the window is first shown (create it with
 *                       VX_WINDOW_HIDDEN, then vx_window_show); returns
 *                       VX_ERROR_INVALID_STATE if it is already visible.
 *                       UI Automation calls the provider on its own
 *                       threads, which take the process DPI awareness, so
 *                       if the process has none yet (no manifest entry)
 *                       attach makes it per-monitor v2, like the window;
 *                       otherwise bounds come out virtualized (scaled
 *                       down) at display scales other than 100%.
 *   VX_SURFACE_X11,
 *   VX_SURFACE_WAYLAND  AT-SPI over D-Bus (one adapter thread that sleeps
 *                       until a screen reader talks to it).
 * Returns VX_ERROR_UNSUPPORTED for other kinds or when built without
 * AccessKit, VX_ERROR_ALREADY_EXISTS if already attached. */
VX_A11Y_API vx_result vx_a11y_tree_attach(vx_a11y_tree *tree,
                                          const vx_surface_desc *surface);
/* Unbinds the platform adapter (also done by vx_a11y_tree_destroy). */
VX_A11Y_API vx_result vx_a11y_tree_detach(vx_a11y_tree *tree);

/* True while an assistive technology is reading the tree. */
VX_A11Y_API bool vx_a11y_tree_is_active(const vx_a11y_tree *tree);

/* Pushes the nodes changed since the last publish (and focus changes) to
 * the platform adapter as one AccessKit tree update. Cheap when nothing
 * changed or nobody listens. VX_OK when not attached. */
VX_A11Y_API vx_result vx_a11y_tree_publish(vx_a11y_tree *tree);

/* Number of nodes waiting for the next publish (for tests and tooling). */
VX_A11Y_API size_t vx_a11y_tree_pending_count(const vx_a11y_tree *tree);

VX_EXTERN_C_END

#endif /* VEXEL_A11Y_H */
