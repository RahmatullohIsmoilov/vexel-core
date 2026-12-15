// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-a11y: accessibility node tree, published to Windows UI Automation
// and Linux AT-SPI through the AccessKit C bridge (accesskit-c).
//
// The tree lives here (the source of truth); AccessKit gets either a full
// snapshot when an assistive technology activates the adapter, or, on
// vx_a11y_tree_publish, only the nodes marked dirty since the last update.
// Adapter callbacks can arrive on AccessKit's own thread (Linux) or inside
// window message dispatch (Windows), so all tree state is behind one mutex,
// and no AccessKit call is made while holding it except the pure node
// builders, which never call back.

#include "vexel/a11y.h"

#if defined(VEXEL_HAVE_ACCESSKIT)
#  if defined(_WIN32)
#    include <windows.h>
#  endif
#  include <accesskit.h>
#  if defined(_WIN32) || defined(__linux__)
#    define VEXEL_A11Y_ADAPTER 1
#  endif
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kMaxRole = VX_A11Y_ROLE_MENU_ITEM_CHECKBOX;
constexpr uint32_t kMaxAction = VX_A11Y_ACTION_COLLAPSE;
constexpr uint32_t kAllStates = VX_A11Y_STATE_FOCUSABLE | VX_A11Y_STATE_DISABLED | VX_A11Y_STATE_CHECKED |
                                VX_A11Y_STATE_EXPANDED | VX_A11Y_STATE_HIDDEN | VX_A11Y_STATE_SELECTED |
                                VX_A11Y_STATE_MODAL | VX_A11Y_STATE_EXPANDABLE;

// AccessKit converts every string to a Rust &str: invalid UTF-8 must never
// reach it (a panic across the C boundary aborts the process).
bool valid_utf8(const char *s) {
    const auto *p = reinterpret_cast<const unsigned char *>(s);
    while (*p != 0U) {
        const unsigned char c = *p;
        size_t n = 0;
        uint32_t cp = 0;
        if (c < 0x80U) {
            ++p;
            continue;
        }
        if ((c & 0xE0U) == 0xC0U) {
            n = 1;
            cp = c & 0x1FU;
        } else if ((c & 0xF0U) == 0xE0U) {
            n = 2;
            cp = c & 0x0FU;
        } else if ((c & 0xF8U) == 0xF0U) {
            n = 3;
            cp = c & 0x07U;
        } else {
            return false;
        }
        for (size_t i = 1; i <= n; ++i) {
            if ((p[i] & 0xC0U) != 0x80U) {
                return false; // also stops at the NUL terminator
            }
            cp = (cp << 6U) | (p[i] & 0x3FU);
        }
        static constexpr uint32_t kMin[4] = {0, 0x80, 0x800, 0x10000};
        if (cp < kMin[n] || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
            return false;
        }
        p += n + 1;
    }
    return true;
}

bool finite_rect(const vx_rect &r) {
    return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.width) && std::isfinite(r.height) &&
           r.width >= 0.0f && r.height >= 0.0f;
}

// Copy of one vx_a11y_text_run.
struct TextRun {
    std::string text;
    vx_rect bounds{0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t direction = VX_A11Y_TEXT_LTR;
    std::vector<uint8_t> lengths;
    std::vector<float> positions; // empty or one per character
    std::vector<float> widths;    // empty or one per character
    std::vector<uint8_t> word_starts;
};

struct TextSelection {
    vx_a11y_text_position anchor{0, 0};
    vx_a11y_text_position focus{0, 0};
};

// Text runs are published as AccessKit nodes of their own (role TextRun),
// children of the text node, with ids outside the range vexel nodes use:
// the top bit set, the owner's id above bit 24, the run index below.
constexpr uint64_t kRunIdBit = 1ULL << 63U;
constexpr unsigned kRunIndexBits = 24U;
constexpr uint32_t kMaxRuns = 1U << kRunIndexBits;

uint64_t run_id(uint64_t owner, uint32_t index) { return kRunIdBit | (owner << kRunIndexBits) | index; }

bool split_run_id(uint64_t id, uint64_t &owner, uint32_t &index) {
    if ((id & kRunIdBit) == 0U) {
        return false;
    }
    owner = (id & ~kRunIdBit) >> kRunIndexBits;
    index = static_cast<uint32_t>(id & (kMaxRuns - 1U));
    return true;
}

bool valid_utf8_span(const char *s, size_t n) {
    try {
        const std::string copy(s, n);
        return copy.find('\0') == std::string::npos && valid_utf8(copy.c_str());
    } catch (const std::bad_alloc &) {
        return false;
    }
}

bool finite_floats(const float *v, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        if (!std::isfinite(v[i])) {
            return false;
        }
    }
    return true;
}

// Validates one run from the caller. Characters may not cut a UTF-8
// sequence (AccessKit slices the run's string at them).
bool valid_run(const vx_a11y_text_run &r) {
    if (r.struct_size < sizeof(vx_a11y_text_run) || r.direction > VX_A11Y_TEXT_RTL || !finite_rect(r.bounds) ||
        (r.text_length > 0 && r.text_utf8 == nullptr) || (r.char_count > 0 && r.char_lengths == nullptr) ||
        (r.word_count > 0 && r.word_starts == nullptr) || (r.word_count > 0 && r.char_count > 255U)) {
        return false;
    }
    if (r.text_length > 0 && !valid_utf8_span(r.text_utf8, r.text_length)) {
        return false;
    }
    size_t total = 0;
    for (uint32_t i = 0; i < r.char_count; ++i) {
        if (r.char_lengths[i] == 0U) {
            return false;
        }
        if (total < r.text_length && (static_cast<unsigned char>(r.text_utf8[total]) & 0xC0U) == 0x80U) {
            return false;
        }
        total += r.char_lengths[i];
    }
    if (total != r.text_length) {
        return false;
    }
    if ((r.char_positions != nullptr && !finite_floats(r.char_positions, r.char_count)) ||
        (r.char_widths != nullptr && !finite_floats(r.char_widths, r.char_count))) {
        return false;
    }
    for (uint32_t i = 0; i < r.word_count; ++i) {
        if (r.word_starts[i] >= r.char_count || (i > 0 && r.word_starts[i] <= r.word_starts[i - 1])) {
            return false;
        }
    }
    return true;
}

} // namespace

struct vx_a11y_node {
    vx_a11y_tree *tree = nullptr;   // non-owning back reference
    vx_a11y_node *parent = nullptr; // non-owning; null for the root
    vx_a11y_node_id id = 0;
    uint32_t role = VX_A11Y_ROLE_UNKNOWN;
    std::string label;
    std::string value;
    std::string description;
    vx_rect bounds{0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t state = 0;
    uint32_t actions = 0;                 // bit per enum vx_a11y_action
    bool has_numeric = false;
    double numeric[4] = {0.0, 0.0, 0.0, 0.0}; // value, min, max, step
    uint32_t position_in_set = 0;
    uint32_t set_size = 0;
    uint32_t level = 0;
    std::string keyboard_shortcut;
    std::string access_key;
    uint32_t row_count = 0;   // tables and grids
    uint32_t column_count = 0;
    uint32_t row_index = VX_A11Y_NO_INDEX;
    uint32_t column_index = VX_A11Y_NO_INDEX;
    uint32_t orientation = VX_A11Y_ORIENTATION_NONE;
    std::vector<vx_a11y_node *> children; // non-owning; the tree owns nodes
    std::vector<TextRun> runs;            // text content, if any
    TextSelection selection;
    bool has_selection = false;
    bool runs_dirty = false;              // runs changed since the last update
    bool dirty = false;                   // queued in tree->dirty

    bool fits(const vx_a11y_text_position &p) const {
        return p.run < runs.size() && p.character <= runs[p.run].lengths.size();
    }
};

struct vx_a11y_tree {
    mutable std::mutex mutex;
    std::unordered_map<vx_a11y_node_id, std::unique_ptr<vx_a11y_node>> nodes;
    vx_a11y_node *root = nullptr;
    vx_a11y_node_id next_id = 1;
    vx_a11y_node_id focus = 0;
    bool focus_dirty = false;
    std::vector<vx_a11y_node_id> dirty; // changed since the last update sent
    float scale = 1.0f;
    vx_rect outer{0.0f, 0.0f, 0.0f, 0.0f};
    vx_rect inner{0.0f, 0.0f, 0.0f, 0.0f};
    bool have_window_bounds = false;
    bool window_focused = false;
    vx_a11y_action_fn action_handler = nullptr;
    void *action_userdata = nullptr;

    std::atomic<bool> active{false};
    bool attached = false;
#if defined(VEXEL_A11Y_ADAPTER)
#  if defined(_WIN32)
    accesskit_windows_subclassing_adapter *adapter = nullptr;
#  else
    accesskit_unix_adapter *adapter = nullptr;
#  endif
#endif

    // Locked helpers.
    void mark(vx_a11y_node *n) {
        if (!n->dirty) {
            dirty.push_back(n->id); // reserved by every caller that can add
            n->dirty = true;
        }
    }
    bool reserve_dirty() {
        try {
            dirty.reserve(dirty.size() + 2);
            return true;
        } catch (const std::bad_alloc &) {
            return false;
        }
    }
    void clear_dirty() {
        for (vx_a11y_node_id id : dirty) {
            auto it = nodes.find(id);
            if (it != nodes.end()) {
                it->second->dirty = false;
                it->second->runs_dirty = false;
            }
        }
        dirty.clear();
        focus_dirty = false;
    }
    vx_a11y_node_id effective_focus() const { return focus != 0 ? focus : root->id; }
};

#if defined(VEXEL_A11Y_ADAPTER)
namespace {

accesskit_role to_accesskit(uint32_t role) {
    switch (role) {
    case VX_A11Y_ROLE_WINDOW: return ACCESSKIT_ROLE_WINDOW;
    case VX_A11Y_ROLE_GROUP: return ACCESSKIT_ROLE_GROUP;
    case VX_A11Y_ROLE_BUTTON: return ACCESSKIT_ROLE_BUTTON;
    case VX_A11Y_ROLE_LABEL: return ACCESSKIT_ROLE_LABEL;
    case VX_A11Y_ROLE_TEXT_INPUT: return ACCESSKIT_ROLE_TEXT_INPUT;
    case VX_A11Y_ROLE_CHECKBOX: return ACCESSKIT_ROLE_CHECK_BOX;
    case VX_A11Y_ROLE_SWITCH: return ACCESSKIT_ROLE_SWITCH;
    case VX_A11Y_ROLE_SLIDER: return ACCESSKIT_ROLE_SLIDER;
    case VX_A11Y_ROLE_LIST: return ACCESSKIT_ROLE_LIST;
    case VX_A11Y_ROLE_LIST_ITEM: return ACCESSKIT_ROLE_LIST_ITEM;
    case VX_A11Y_ROLE_MENU: return ACCESSKIT_ROLE_MENU;
    case VX_A11Y_ROLE_MENU_ITEM: return ACCESSKIT_ROLE_MENU_ITEM;
    case VX_A11Y_ROLE_DIALOG: return ACCESSKIT_ROLE_DIALOG;
    case VX_A11Y_ROLE_SCROLL_VIEW: return ACCESSKIT_ROLE_SCROLL_VIEW;
    case VX_A11Y_ROLE_COMBO_BOX: return ACCESSKIT_ROLE_COMBO_BOX;
    case VX_A11Y_ROLE_MULTILINE_TEXT_INPUT: return ACCESSKIT_ROLE_MULTILINE_TEXT_INPUT;
    case VX_A11Y_ROLE_DOCUMENT: return ACCESSKIT_ROLE_DOCUMENT;
    case VX_A11Y_ROLE_RADIO_BUTTON: return ACCESSKIT_ROLE_RADIO_BUTTON;
    case VX_A11Y_ROLE_RADIO_GROUP: return ACCESSKIT_ROLE_RADIO_GROUP;
    case VX_A11Y_ROLE_TAB_LIST: return ACCESSKIT_ROLE_TAB_LIST;
    case VX_A11Y_ROLE_TAB: return ACCESSKIT_ROLE_TAB;
    case VX_A11Y_ROLE_TAB_PANEL: return ACCESSKIT_ROLE_TAB_PANEL;
    case VX_A11Y_ROLE_PROGRESS_BAR: return ACCESSKIT_ROLE_PROGRESS_INDICATOR;
    case VX_A11Y_ROLE_TOOLTIP: return ACCESSKIT_ROLE_TOOLTIP;
    case VX_A11Y_ROLE_TREE: return ACCESSKIT_ROLE_TREE;
    case VX_A11Y_ROLE_TREE_ITEM: return ACCESSKIT_ROLE_TREE_ITEM;
    case VX_A11Y_ROLE_MENU_BAR: return ACCESSKIT_ROLE_MENU_BAR;
    case VX_A11Y_ROLE_SPIN_BUTTON: return ACCESSKIT_ROLE_SPIN_BUTTON;
    case VX_A11Y_ROLE_SPLITTER: return ACCESSKIT_ROLE_SPLITTER;
    case VX_A11Y_ROLE_IMAGE: return ACCESSKIT_ROLE_IMAGE;
    case VX_A11Y_ROLE_TABLE: return ACCESSKIT_ROLE_TABLE;
    case VX_A11Y_ROLE_ROW: return ACCESSKIT_ROLE_ROW;
    case VX_A11Y_ROLE_CELL: return ACCESSKIT_ROLE_CELL;
    case VX_A11Y_ROLE_COLUMN_HEADER: return ACCESSKIT_ROLE_COLUMN_HEADER;
    case VX_A11Y_ROLE_GRID: return ACCESSKIT_ROLE_GRID;
    case VX_A11Y_ROLE_GRID_CELL: return ACCESSKIT_ROLE_GRID_CELL;
    case VX_A11Y_ROLE_MENU_ITEM_CHECKBOX: return ACCESSKIT_ROLE_MENU_ITEM_CHECK_BOX;
    default: return ACCESSKIT_ROLE_UNKNOWN;
    }
}

accesskit_action to_accesskit_action(uint32_t action) {
    switch (action) {
    case VX_A11Y_ACTION_CLICK: return ACCESSKIT_ACTION_CLICK;
    case VX_A11Y_ACTION_FOCUS: return ACCESSKIT_ACTION_FOCUS;
    case VX_A11Y_ACTION_BLUR: return ACCESSKIT_ACTION_BLUR;
    case VX_A11Y_ACTION_INCREMENT: return ACCESSKIT_ACTION_INCREMENT;
    case VX_A11Y_ACTION_DECREMENT: return ACCESSKIT_ACTION_DECREMENT;
    case VX_A11Y_ACTION_SCROLL_INTO_VIEW: return ACCESSKIT_ACTION_SCROLL_INTO_VIEW;
    case VX_A11Y_ACTION_SET_VALUE: return ACCESSKIT_ACTION_SET_VALUE;
    case VX_A11Y_ACTION_SET_TEXT_SELECTION: return ACCESSKIT_ACTION_SET_TEXT_SELECTION;
    case VX_A11Y_ACTION_EXPAND: return ACCESSKIT_ACTION_EXPAND;
    case VX_A11Y_ACTION_COLLAPSE: return ACCESSKIT_ACTION_COLLAPSE;
    default: return ACCESSKIT_ACTION_SHOW_CONTEXT_MENU;
    }
}

bool from_accesskit_action(accesskit_action action, uint32_t &out) {
    switch (action) {
    case ACCESSKIT_ACTION_CLICK: out = VX_A11Y_ACTION_CLICK; return true;
    case ACCESSKIT_ACTION_FOCUS: out = VX_A11Y_ACTION_FOCUS; return true;
    case ACCESSKIT_ACTION_BLUR: out = VX_A11Y_ACTION_BLUR; return true;
    case ACCESSKIT_ACTION_INCREMENT: out = VX_A11Y_ACTION_INCREMENT; return true;
    case ACCESSKIT_ACTION_DECREMENT: out = VX_A11Y_ACTION_DECREMENT; return true;
    case ACCESSKIT_ACTION_SCROLL_INTO_VIEW: out = VX_A11Y_ACTION_SCROLL_INTO_VIEW; return true;
    case ACCESSKIT_ACTION_SET_VALUE: out = VX_A11Y_ACTION_SET_VALUE; return true;
    case ACCESSKIT_ACTION_SHOW_CONTEXT_MENU: out = VX_A11Y_ACTION_SHOW_CONTEXT_MENU; return true;
    case ACCESSKIT_ACTION_SET_TEXT_SELECTION: out = VX_A11Y_ACTION_SET_TEXT_SELECTION; return true;
    case ACCESSKIT_ACTION_EXPAND: out = VX_A11Y_ACTION_EXPAND; return true;
    case ACCESSKIT_ACTION_COLLAPSE: out = VX_A11Y_ACTION_COLLAPSE; return true;
    default: return false;
    }
}

// AccessKit's adapters (UIA and AT-SPI) read an item's set size from its
// container, not from the item ("src, 1 of 40"). A flat container whose
// items belong to different sets, such as a virtualized tree (folders of 40
// with their 50 files in between), therefore gets one synthetic Group per
// run of consecutive items of the same set and level, the way ARIA trees
// nest role=group, each carrying its own set size. Containers whose items
// share one set are published as before, without groups.
struct SetGroup {
    size_t first = 0;
    size_t count = 0;
    uint32_t set_size = 0; // 0: items outside any set, published unwrapped
};

uint64_t group_id(uint64_t owner, size_t index) {
    return run_id(owner, kMaxRuns - 1U - static_cast<uint32_t>(index));
}

std::vector<SetGroup> set_groups(const vx_a11y_node &n) {
    std::vector<SetGroup> out;
    if (!n.runs.empty() || n.children.size() < 2) {
        return out;
    }
    bool mixed = false;
    const vx_a11y_node *seen = nullptr;
    for (const vx_a11y_node *c : n.children) {
        if (c->position_in_set == 0) {
            continue;
        }
        if (seen != nullptr && (c->set_size != seen->set_size || c->level != seen->level)) {
            mixed = true;
            break;
        }
        seen = c;
    }
    if (!mixed) {
        return out;
    }
    const vx_a11y_node *prev = nullptr;
    for (size_t i = 0; i < n.children.size(); ++i) {
        const vx_a11y_node *c = n.children[i];
        const uint32_t size = c->position_in_set > 0 ? c->set_size : 0U;
        if (prev != nullptr && !out.empty() && out.back().set_size == size &&
            (size == 0U || prev->level == c->level)) {
            ++out.back().count;
        } else {
            out.push_back(SetGroup{i, 1, size});
        }
        prev = c;
    }
    return out;
}

accesskit_node *build_group(const vx_a11y_node &n, const SetGroup &g) {
    accesskit_node *node = accesskit_node_new(ACCESSKIT_ROLE_GROUP);
    bool have = false;
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
    for (size_t i = g.first; i < g.first + g.count; ++i) {
        const vx_a11y_node &c = *n.children[i];
        accesskit_node_push_child(node, c.id);
        if (c.bounds.width > 0.0f || c.bounds.height > 0.0f) {
            const double cx1 = static_cast<double>(c.bounds.x) + c.bounds.width;
            const double cy1 = static_cast<double>(c.bounds.y) + c.bounds.height;
            x0 = have ? std::min(x0, static_cast<double>(c.bounds.x)) : c.bounds.x;
            y0 = have ? std::min(y0, static_cast<double>(c.bounds.y)) : c.bounds.y;
            x1 = have ? std::max(x1, cx1) : cx1;
            y1 = have ? std::max(y1, cy1) : cy1;
            have = true;
        }
    }
    if (have) {
        accesskit_rect r{};
        r.x0 = x0;
        r.y0 = y0;
        r.x1 = x1;
        r.y1 = y1;
        accesskit_node_set_bounds(node, r);
    }
    accesskit_node_set_size_of_set(node, g.set_size);
    return node;
}

// One AccessKit node from one vexel node. Pure: no adapter callbacks.
accesskit_node *build_node(const vx_a11y_tree &t, const vx_a11y_node &n) {
    accesskit_node *node = accesskit_node_new(to_accesskit(n.role));
    if (!n.label.empty()) {
        accesskit_node_set_label(node, n.label.c_str());
    }
    if (!n.value.empty()) {
        accesskit_node_set_value(node, n.value.c_str());
    }
    if (!n.description.empty()) {
        accesskit_node_set_description(node, n.description.c_str());
    }
    if (n.bounds.width > 0.0f || n.bounds.height > 0.0f) {
        accesskit_rect r{};
        r.x0 = n.bounds.x;
        r.y0 = n.bounds.y;
        r.x1 = static_cast<double>(n.bounds.x) + n.bounds.width;
        r.y1 = static_cast<double>(n.bounds.y) + n.bounds.height;
        accesskit_node_set_bounds(node, r);
    }
    if (&n == t.root && t.scale != 1.0f) {
        // Bounds are logical pixels; the platform wants physical ones.
        const accesskit_affine scale = accesskit_affine_scale(static_cast<double>(t.scale));
        accesskit_node_set_transform(node, scale);
    }
    for (uint32_t i = 0; i < n.runs.size(); ++i) {
        accesskit_node_push_child(node, run_id(n.id, i));
    }
    uint32_t items_in_set = 0;
    const std::vector<SetGroup> groups = set_groups(n);
    for (size_t g = 0; g < groups.size(); ++g) {
        if (groups[g].set_size > 0) {
            accesskit_node_push_child(node, group_id(n.id, g));
        } else {
            for (size_t i = groups[g].first; i < groups[g].first + groups[g].count; ++i) {
                accesskit_node_push_child(node, n.children[i]->id);
            }
        }
    }
    for (const vx_a11y_node *child : n.children) {
        if (groups.empty()) {
            accesskit_node_push_child(node, child->id);
        }
        items_in_set = std::max(items_in_set, child->set_size);
    }
    if (items_in_set > 0 && n.position_in_set == 0 && groups.empty()) {
        // AccessKit's adapters read an item's set size from its container
        // ("row 5 of 10000"): give the list, menu or group the size its
        // items carry.
        accesskit_node_set_size_of_set(node, items_in_set);
    }
    if (n.has_selection && n.fits(n.selection.anchor) && n.fits(n.selection.focus)) {
        accesskit_text_selection sel{};
        sel.anchor.node = run_id(n.id, n.selection.anchor.run);
        sel.anchor.character_index = n.selection.anchor.character;
        sel.focus.node = run_id(n.id, n.selection.focus.run);
        sel.focus.character_index = n.selection.focus.character;
        accesskit_node_set_text_selection(node, sel);
    }
    for (uint32_t a = 0; a <= kMaxAction; ++a) {
        if ((n.actions & (1U << a)) != 0U) {
            accesskit_node_add_action(node, to_accesskit_action(a));
        }
    }
    if ((n.state & VX_A11Y_STATE_FOCUSABLE) != 0U && (n.actions & (1U << VX_A11Y_ACTION_FOCUS)) == 0U) {
        accesskit_node_add_action(node, ACCESSKIT_ACTION_FOCUS); // focusable == supports Focus
    }
    if ((n.state & VX_A11Y_STATE_DISABLED) != 0U) {
        accesskit_node_set_disabled(node);
    }
    if ((n.state & VX_A11Y_STATE_HIDDEN) != 0U) {
        accesskit_node_set_hidden(node);
    }
    // Items that can be selected say so even when they are not, so screen
    // readers find their SelectionItem pattern ("tab 2 of 3, not selected").
    const bool selectable = n.role == VX_A11Y_ROLE_LIST_ITEM || n.role == VX_A11Y_ROLE_TAB ||
                            n.role == VX_A11Y_ROLE_TREE_ITEM || n.role == VX_A11Y_ROLE_ROW ||
                            n.role == VX_A11Y_ROLE_GRID_CELL;
    if ((n.state & VX_A11Y_STATE_SELECTED) != 0U || selectable) {
        accesskit_node_set_selected(node, (n.state & VX_A11Y_STATE_SELECTED) != 0U);
    }
    if ((n.state & VX_A11Y_STATE_MODAL) != 0U) {
        accesskit_node_set_modal(node);
    }
    if (n.has_numeric) {
        accesskit_node_set_numeric_value(node, n.numeric[0]);
        accesskit_node_set_min_numeric_value(node, n.numeric[1]);
        accesskit_node_set_max_numeric_value(node, n.numeric[2]);
        if (n.numeric[3] > 0.0) {
            accesskit_node_set_numeric_value_step(node, n.numeric[3]);
        }
    }
    if (n.position_in_set > 0) {
        // AccessKit counts from 0 (its adapters add 1 for UIA and AT-SPI); ours from 1.
        accesskit_node_set_position_in_set(node, n.position_in_set - 1U);
        accesskit_node_set_size_of_set(node, n.set_size);
    }
    if (n.role == VX_A11Y_ROLE_CHECKBOX || n.role == VX_A11Y_ROLE_SWITCH || n.role == VX_A11Y_ROLE_RADIO_BUTTON ||
        n.role == VX_A11Y_ROLE_MENU_ITEM_CHECKBOX || (n.state & VX_A11Y_STATE_CHECKED) != 0U) {
        accesskit_node_set_toggled(node, (n.state & VX_A11Y_STATE_CHECKED) != 0U ? ACCESSKIT_TOGGLED_TRUE
                                                                                  : ACCESSKIT_TOGGLED_FALSE);
    }
    if (n.role == VX_A11Y_ROLE_COMBO_BOX || n.role == VX_A11Y_ROLE_MENU_ITEM ||
        (n.state & (VX_A11Y_STATE_EXPANDED | VX_A11Y_STATE_EXPANDABLE)) != 0U) {
        accesskit_node_set_expanded(node, (n.state & VX_A11Y_STATE_EXPANDED) != 0U);
    }
    if (n.level > 0) {
        // AccessKit's level counts from 0 (UIA adds 1); ours from 1.
        accesskit_node_set_level(node, n.level - 1U);
    }
    if (!n.keyboard_shortcut.empty()) {
        accesskit_node_set_keyboard_shortcut(node, n.keyboard_shortcut.c_str());
    }
    if (!n.access_key.empty()) {
        accesskit_node_set_access_key(node, n.access_key.c_str());
    }
    if (n.row_count > 0 || n.column_count > 0) {
        accesskit_node_set_row_count(node, n.row_count);
        accesskit_node_set_column_count(node, n.column_count);
    }
    if (n.row_index != VX_A11Y_NO_INDEX) {
        accesskit_node_set_row_index(node, n.row_index);
    }
    if (n.column_index != VX_A11Y_NO_INDEX) {
        accesskit_node_set_column_index(node, n.column_index);
    }
    if (n.orientation == VX_A11Y_ORIENTATION_HORIZONTAL) {
        accesskit_node_set_orientation(node, ACCESSKIT_ORIENTATION_HORIZONTAL);
    } else if (n.orientation == VX_A11Y_ORIENTATION_VERTICAL) {
        accesskit_node_set_orientation(node, ACCESSKIT_ORIENTATION_VERTICAL);
    }
    return node;
}

accesskit_node *build_run(const TextRun &r) {
    accesskit_node *node = accesskit_node_new(ACCESSKIT_ROLE_TEXT_RUN);
    // AccessKit wants the value even when empty: it is the run's text.
    accesskit_node_set_value(node, r.text.c_str());
    accesskit_rect b{};
    b.x0 = r.bounds.x;
    b.y0 = r.bounds.y;
    b.x1 = static_cast<double>(r.bounds.x) + r.bounds.width;
    b.y1 = static_cast<double>(r.bounds.y) + r.bounds.height;
    accesskit_node_set_bounds(node, b);
    accesskit_node_set_text_direction(node, r.direction == VX_A11Y_TEXT_RTL ? ACCESSKIT_TEXT_DIRECTION_RIGHT_TO_LEFT
                                                                           : ACCESSKIT_TEXT_DIRECTION_LEFT_TO_RIGHT);
    accesskit_node_set_character_lengths(node, r.lengths.size(), r.lengths.data());
    if (!r.positions.empty()) {
        accesskit_node_set_character_positions(node, r.positions.size(), r.positions.data());
    }
    if (!r.widths.empty()) {
        accesskit_node_set_character_widths(node, r.widths.size(), r.widths.data());
    }
    if (!r.word_starts.empty()) {
        accesskit_node_set_word_starts(node, r.word_starts.size(), r.word_starts.data());
    }
    return node;
}

void push_runs(accesskit_tree_update *update, const vx_a11y_node &n) {
    for (uint32_t i = 0; i < n.runs.size(); ++i) {
        accesskit_tree_update_push_node(update, run_id(n.id, i), build_run(n.runs[i]));
    }
}

// The synthetic set groups go out with their container, every time it does.
void push_groups(accesskit_tree_update *update, const vx_a11y_node &n) {
    const std::vector<SetGroup> groups = set_groups(n);
    for (size_t g = 0; g < groups.size(); ++g) {
        if (groups[g].set_size > 0) {
            accesskit_tree_update_push_node(update, group_id(n.id, g), build_group(n, groups[g]));
        }
    }
}

size_t run_count(const vx_a11y_tree &t) {
    size_t total = 0;
    for (const auto &entry : t.nodes) {
        total += entry.second->runs.size();
    }
    return total;
}

// Full snapshot (activation). Called with the tree unlocked. Nothing may
// unwind out of it into AccessKit (Rust), so allocation failure degrades to
// the whole map in arbitrary order, which AccessKit accepts as well.
accesskit_tree_update *full_update(void *userdata) {
    auto &t = *static_cast<vx_a11y_tree *>(userdata);
    std::lock_guard<std::mutex> lock(t.mutex);
    accesskit_tree_update *update = accesskit_tree_update_with_capacity_and_focus(t.nodes.size() + run_count(t), t.effective_focus());
    bool ordered = false;
    try {
        // Parents before children keeps the update readable in debug dumps.
        std::vector<const vx_a11y_node *> order;
        order.reserve(t.nodes.size());
        std::vector<const vx_a11y_node *> stack{t.root};
        while (!stack.empty()) {
            const vx_a11y_node *n = stack.back();
            stack.pop_back();
            order.push_back(n);
            for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) {
                stack.push_back(*it);
            }
        }
        for (const vx_a11y_node *n : order) {
            accesskit_tree_update_push_node(update, n->id, build_node(t, *n));
            push_runs(update, *n);
            push_groups(update, *n);
        }
        ordered = true;
    } catch (const std::bad_alloc &) {
    }
    if (!ordered) {
        for (const auto &entry : t.nodes) {
            if (entry.second.get() == t.root || entry.second->parent != nullptr) {
                accesskit_tree_update_push_node(update, entry.first, build_node(t, *entry.second));
                push_runs(update, *entry.second);
                push_groups(update, *entry.second);
            }
        }
    }
    accesskit_tree_info *info = accesskit_tree_info_new(t.root->id);
    accesskit_tree_info_set_toolkit_name(info, "VexelUI");
    accesskit_tree_update_set_tree_info(update, info);
    t.clear_dirty();
    t.active.store(true);
    return update;
}

struct IncrementalCall {
    vx_a11y_tree *tree;
    bool called;
};

// Only what changed since the last update. Called with the tree unlocked.
accesskit_tree_update *incremental_update(void *userdata) {
    auto &call = *static_cast<IncrementalCall *>(userdata);
    call.called = true;
    vx_a11y_tree &t = *call.tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    accesskit_tree_update *update = accesskit_tree_update_with_capacity_and_focus(t.dirty.size(), t.effective_focus());
    for (vx_a11y_node_id id : t.dirty) {
        auto it = t.nodes.find(id);
        if (it != t.nodes.end()) { // removed nodes simply vanish from their parent
            accesskit_tree_update_push_node(update, id, build_node(t, *it->second));
            if (it->second->runs_dirty) {
                push_runs(update, *it->second); // dropped runs vanish the same way
            }
            push_groups(update, *it->second);
        }
    }
    t.clear_dirty();
    return update;
}

void on_action(accesskit_action_request *request, void *userdata) {
    auto &t = *static_cast<vx_a11y_tree *>(userdata);
    vx_a11y_action_fn handler = nullptr;
    void *handler_userdata = nullptr;
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        handler = t.action_handler;
        handler_userdata = t.action_userdata;
        known = t.nodes.find(request->target_node) != t.nodes.end();
    }
    // Text positions come back as run node ids: turn them into run indices
    // of the target, and drop requests that point anywhere else.
    auto to_position = [&](const accesskit_text_position &p, vx_a11y_text_position &out) {
        uint64_t owner = 0;
        uint32_t index = 0;
        if (!split_run_id(p.node, owner, index) || owner != request->target_node ||
            p.character_index > UINT32_MAX) {
            return false;
        }
        out.run = index;
        out.character = static_cast<uint32_t>(p.character_index);
        return true;
    };
    vx_a11y_action_request req{};
    req.struct_size = sizeof(req);
    req.target = request->target_node;
    uint32_t action = 0;
    char number[64] = {};
    bool deliver = handler != nullptr && known && from_accesskit_action(request->action, action);
    if (deliver) {
        req.action = action;
        if (request->data.has_value) {
            const accesskit_action_data &data = request->data.value;
            if (data.tag == ACCESSKIT_ACTION_DATA_VALUE && data.value != nullptr) {
                req.value_utf8 = data.value;
            } else if (data.tag == ACCESSKIT_ACTION_DATA_NUMERIC_VALUE) {
                std::snprintf(number, sizeof(number), "%.17g", data.numeric_value);
                req.value_utf8 = number;
            } else if (data.tag == ACCESSKIT_ACTION_DATA_SET_TEXT_SELECTION) {
                deliver = to_position(data.set_text_selection.anchor, req.anchor) &&
                          to_position(data.set_text_selection.focus, req.focus);
            }
        }
        if (action == VX_A11Y_ACTION_SET_TEXT_SELECTION &&
            (!request->data.has_value || request->data.value.tag != ACCESSKIT_ACTION_DATA_SET_TEXT_SELECTION)) {
            deliver = false;
        }
    }
    if (deliver) {
        handler(&req, handler_userdata);
    }
    accesskit_action_request_free(request);
}

#  if !defined(_WIN32)
void on_deactivate(void *userdata) { static_cast<vx_a11y_tree *>(userdata)->active.store(false); }

accesskit_rect to_rect(const vx_rect &r) {
    accesskit_rect out{};
    out.x0 = r.x;
    out.y0 = r.y;
    out.x1 = static_cast<double>(r.x) + r.width;
    out.y1 = static_cast<double>(r.y) + r.height;
    return out;
}
#  endif

} // namespace
#endif // VEXEL_A11Y_ADAPTER

namespace {

// Frees the platform adapter. Must be called without the tree lock: the
// adapter may still be inside one of our callbacks on its thread.
void release_adapter(vx_a11y_tree *tree) {
#if defined(VEXEL_A11Y_ADAPTER)
#  if defined(_WIN32)
    accesskit_windows_subclassing_adapter *adapter = nullptr;
#  else
    accesskit_unix_adapter *adapter = nullptr;
#  endif
    {
        std::lock_guard<std::mutex> lock(tree->mutex);
        adapter = tree->adapter;
        tree->adapter = nullptr;
        tree->attached = false;
    }
    if (adapter != nullptr) {
#  if defined(_WIN32)
        accesskit_windows_subclassing_adapter_free(adapter);
#  else
        accesskit_unix_adapter_free(adapter);
#  endif
    }
#else
    std::lock_guard<std::mutex> lock(tree->mutex);
    tree->attached = false;
#endif
    tree->active.store(false);
}

vx_result set_text(vx_a11y_node *node, std::string vx_a11y_node::*field, const char *text) {
    if (node == nullptr || (text != nullptr && !valid_utf8(text))) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    try {
        std::string &dst = node->*field;
        const char *src = text != nullptr ? text : "";
        if (dst == src) {
            return VX_OK;
        }
        t.dirty.reserve(t.dirty.size() + 1);
        dst = src;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    t.mark(node);
    return VX_OK;
}

} // namespace

namespace {

// Sets one plain field under the lock; marks the node only when it changed.
template <typename T> vx_result set_field(vx_a11y_node *node, T vx_a11y_node::*field, const T &value) {
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (node->*field == value) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->*field = value;
    t.mark(node);
    return VX_OK;
}

} // namespace

extern "C" {

vx_result vx_a11y_tree_create(vx_a11y_tree **out_tree) {
    if (out_tree == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    *out_tree = nullptr;
    try {
        auto tree = std::make_unique<vx_a11y_tree>();
        auto root = std::make_unique<vx_a11y_node>();
        root->tree = tree.get();
        root->id = tree->next_id++;
        root->role = VX_A11Y_ROLE_WINDOW;
        tree->root = root.get();
        tree->nodes.emplace(root->id, std::move(root));
        *out_tree = tree.release(); // ownership passes to the caller
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

void vx_a11y_tree_destroy(vx_a11y_tree *tree) {
    if (tree == nullptr) {
        return;
    }
    release_adapter(tree);
    std::unique_ptr<vx_a11y_tree> owner(tree);
}

vx_a11y_node *vx_a11y_tree_root(vx_a11y_tree *tree) { return tree != nullptr ? tree->root : nullptr; }

vx_result vx_a11y_node_add_child(vx_a11y_node *parent, uint32_t role, vx_a11y_node **out_child) {
    if (out_child != nullptr) {
        *out_child = nullptr;
    }
    if (parent == nullptr || role > kMaxRole) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *parent->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    try {
        auto child = std::make_unique<vx_a11y_node>();
        child->tree = &t;
        child->parent = parent;
        child->id = t.next_id++;
        child->role = role;
        parent->children.reserve(parent->children.size() + 1);
        if (!t.reserve_dirty()) {
            return VX_ERROR_OUT_OF_MEMORY;
        }
        vx_a11y_node *raw = child.get();
        t.nodes.emplace(raw->id, std::move(child));
        parent->children.push_back(raw); // cannot throw after reserve
        t.mark(raw);
        t.mark(parent); // its child list changed
        if (out_child != nullptr) {
            *out_child = raw;
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

vx_result vx_a11y_node_set_text_runs(vx_a11y_node *node, const vx_a11y_text_run *runs, uint32_t count) {
    if (node == nullptr || (count > 0 && runs == nullptr) || count >= kMaxRuns) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!valid_run(runs[i])) {
            return VX_ERROR_INVALID_ARGUMENT;
        }
    }
    std::vector<TextRun> copy;
    try {
        copy.resize(count);
        for (uint32_t i = 0; i < count; ++i) {
            const vx_a11y_text_run &src = runs[i];
            TextRun &dst = copy[i];
            if (src.text_length > 0) {
                dst.text.assign(src.text_utf8, src.text_length);
            }
            dst.bounds = src.bounds;
            dst.direction = src.direction;
            if (src.char_count > 0) {
                dst.lengths.assign(src.char_lengths, src.char_lengths + src.char_count);
                if (src.char_positions != nullptr) {
                    dst.positions.assign(src.char_positions, src.char_positions + src.char_count);
                }
                if (src.char_widths != nullptr) {
                    dst.widths.assign(src.char_widths, src.char_widths + src.char_count);
                }
            }
            if (src.word_count > 0) {
                dst.word_starts.assign(src.word_starts, src.word_starts + src.word_count);
            }
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (node->id >= (1ULL << (63U - kRunIndexBits))) {
        return VX_ERROR_LIMIT_REACHED; // no room for run ids
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->runs.swap(copy); // the old runs are freed with `copy`
    if (node->has_selection && (!node->fits(node->selection.anchor) || !node->fits(node->selection.focus))) {
        node->has_selection = false;
    }
    node->runs_dirty = true;
    t.mark(node);
    return VX_OK;
}

uint32_t vx_a11y_node_get_text_run_count(const vx_a11y_node *node) {
    if (node == nullptr) {
        return 0U;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    return static_cast<uint32_t>(node->runs.size());
}

vx_result vx_a11y_node_set_text_selection(vx_a11y_node *node, vx_a11y_text_position anchor,
                                          vx_a11y_text_position focus) {
    if (node == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (!node->fits(anchor) || !node->fits(focus)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    const TextSelection &old = node->selection;
    if (node->has_selection && old.anchor.run == anchor.run && old.anchor.character == anchor.character &&
        old.focus.run == focus.run && old.focus.character == focus.character) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->selection.anchor = anchor;
    node->selection.focus = focus;
    node->has_selection = true;
    t.mark(node); // only the text node: its runs are unchanged
    return VX_OK;
}

vx_result vx_a11y_node_clear_text_selection(vx_a11y_node *node) {
    if (node == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (!node->has_selection) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->has_selection = false;
    t.mark(node);
    return VX_OK;
}

vx_result vx_a11y_node_get_text_selection(const vx_a11y_node *node, vx_a11y_text_position *out_anchor,
                                          vx_a11y_text_position *out_focus) {
    if (node == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    if (!node->has_selection) {
        return VX_ERROR_NOT_FOUND;
    }
    if (out_anchor != nullptr) {
        *out_anchor = node->selection.anchor;
    }
    if (out_focus != nullptr) {
        *out_focus = node->selection.focus;
    }
    return VX_OK;
}

vx_result vx_a11y_node_remove(vx_a11y_node *node) {
    if (node == nullptr || node->parent == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    vx_a11y_node *parent = node->parent;
    auto &siblings = parent->children;
    siblings.erase(std::remove(siblings.begin(), siblings.end(), node), siblings.end());
    t.mark(parent);
    // Erase the subtree (iteratively: no recursion depth limit).
    std::vector<vx_a11y_node *> stack;
    try {
        stack.push_back(node);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    while (!stack.empty()) {
        vx_a11y_node *n = stack.back();
        stack.pop_back();
        for (vx_a11y_node *c : n->children) {
            try {
                stack.push_back(c);
            } catch (const std::bad_alloc &) {
                c->parent = nullptr; // unreachable now; freed with the tree
            }
        }
        if (t.focus == n->id) {
            t.focus = 0;
            t.focus_dirty = true;
        }
        t.nodes.erase(n->id); // stale dirty ids are skipped when publishing
    }
    return VX_OK;
}

vx_result vx_a11y_node_move(vx_a11y_node *node, vx_a11y_node *new_parent, size_t index) {
    if (node == nullptr || new_parent == nullptr || node->parent == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &from = *node->tree;
    vx_a11y_tree &to = *new_parent->tree;
    std::unique_lock<std::mutex> lock_from(from.mutex, std::defer_lock);
    std::unique_lock<std::mutex> lock_to(to.mutex, std::defer_lock);
    if (&from == &to) {
        lock_from.lock();
    } else {
        std::lock(lock_from, lock_to);
    }
    for (const vx_a11y_node *p = new_parent; p != nullptr; p = p->parent) {
        if (p == node) {
            return VX_ERROR_INVALID_ARGUMENT; // into its own subtree
        }
    }
    // Everything that can fail first.
    std::vector<vx_a11y_node *> subtree;
    try {
        subtree.push_back(node);
        for (size_t i = 0; i < subtree.size(); ++i) {
            for (vx_a11y_node *c : subtree[i]->children) {
                subtree.push_back(c);
            }
        }
        new_parent->children.reserve(new_parent->children.size() + 1);
        from.dirty.reserve(from.dirty.size() + 2);
        to.dirty.reserve(to.dirty.size() + subtree.size() + 2);
        if (&from != &to) {
            to.nodes.reserve(to.nodes.size() + subtree.size());
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    vx_a11y_node *old_parent = node->parent;
    auto &siblings = old_parent->children;
    siblings.erase(std::remove(siblings.begin(), siblings.end(), node), siblings.end());
    from.mark(old_parent);
    if (&from != &to) {
        for (vx_a11y_node *n : subtree) {
            auto it = from.nodes.find(n->id);
            std::unique_ptr<vx_a11y_node> owned = std::move(it->second);
            from.nodes.erase(it); // its stale dirty id is skipped when publishing
            if (from.focus == n->id) {
                from.focus = 0;
                from.focus_dirty = true;
            }
            n->tree = &to;
            n->id = to.next_id++;
            n->dirty = false;
            to.nodes.emplace(n->id, std::move(owned)); // reserved: cannot throw
            to.mark(n);
        }
    } else {
        to.mark(node);
    }
    node->parent = new_parent;
    auto &kids = new_parent->children;
    kids.insert(kids.begin() + static_cast<std::ptrdiff_t>(std::min(index, kids.size())), node);
    to.mark(new_parent);
    return VX_OK;
}

vx_a11y_node_id vx_a11y_node_get_id(const vx_a11y_node *node) { return node != nullptr ? node->id : 0; }

uint32_t vx_a11y_node_get_role(const vx_a11y_node *node) {
    return node != nullptr ? node->role : static_cast<uint32_t>(VX_A11Y_ROLE_UNKNOWN);
}

vx_result vx_a11y_node_set_label(vx_a11y_node *node, const char *label_utf8) {
    return set_text(node, &vx_a11y_node::label, label_utf8);
}

vx_result vx_a11y_node_set_value(vx_a11y_node *node, const char *value_utf8) {
    return set_text(node, &vx_a11y_node::value, value_utf8);
}

vx_result vx_a11y_node_set_description(vx_a11y_node *node, const char *description_utf8) {
    return set_text(node, &vx_a11y_node::description, description_utf8);
}

namespace {

size_t get_text(const vx_a11y_node *node, std::string vx_a11y_node::*field, char *buffer, size_t buffer_size) {
    if (node == nullptr) {
        if (buffer != nullptr && buffer_size > 0) {
            buffer[0] = '\0';
        }
        return 0;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    const std::string &text = node->*field;
    if (buffer != nullptr && buffer_size > 0) {
        size_t n = std::min(text.size(), buffer_size - 1);
        while (n > 0 && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xC0U) == 0x80U) {
            --n; // never cut a UTF-8 sequence in half
        }
        std::memcpy(buffer, text.data(), n);
        buffer[n] = '\0';
    }
    return text.size();
}

} // namespace

size_t vx_a11y_node_get_label(const vx_a11y_node *node, char *buffer, size_t buffer_size) {
    return get_text(node, &vx_a11y_node::label, buffer, buffer_size);
}

size_t vx_a11y_node_get_value(const vx_a11y_node *node, char *buffer, size_t buffer_size) {
    return get_text(node, &vx_a11y_node::value, buffer, buffer_size);
}

size_t vx_a11y_node_get_description(const vx_a11y_node *node, char *buffer, size_t buffer_size) {
    return get_text(node, &vx_a11y_node::description, buffer, buffer_size);
}

vx_result vx_a11y_node_set_bounds(vx_a11y_node *node, const vx_rect *bounds) {
    if (node == nullptr || bounds == nullptr || !finite_rect(*bounds)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (std::memcmp(&node->bounds, bounds, sizeof(vx_rect)) == 0) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->bounds = *bounds;
    t.mark(node);
    if (node->position_in_set > 0 && node->parent != nullptr) {
        t.mark(node->parent); // its set group's bounds
    }
    return VX_OK;
}

vx_result vx_a11y_node_set_state(vx_a11y_node *node, uint32_t state_flags) {
    if (node == nullptr || (state_flags & ~kAllStates) != 0U) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (node->state == state_flags) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->state = state_flags;
    t.mark(node);
    return VX_OK;
}

vx_result vx_a11y_node_set_numeric_value(vx_a11y_node *node, double value, double min, double max,
                                         double step) {
    if (node == nullptr || !std::isfinite(value) || !std::isfinite(min) || !std::isfinite(max) ||
        !std::isfinite(step) || min > max || step < 0.0) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    const double next[4] = {value, min, max, step};
    if (node->has_numeric && std::memcmp(node->numeric, next, sizeof(next)) == 0) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    std::memcpy(node->numeric, next, sizeof(next));
    node->has_numeric = true;
    t.mark(node);
    return VX_OK;
}

vx_result vx_a11y_node_clear_numeric_value(vx_a11y_node *node) {
    if (node == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (!node->has_numeric) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->has_numeric = false;
    t.mark(node);
    return VX_OK;
}

vx_result vx_a11y_node_get_numeric_value(const vx_a11y_node *node, double *out_value) {
    if (node == nullptr || out_value == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    if (!node->has_numeric) {
        return VX_ERROR_NOT_FOUND;
    }
    *out_value = node->numeric[0];
    return VX_OK;
}

vx_result vx_a11y_node_set_position_in_set(vx_a11y_node *node, uint32_t position, uint32_t set_size) {
    if (node == nullptr || position > set_size || (position == 0) != (set_size == 0)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (node->position_in_set == position && node->set_size == set_size) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    const bool size_changed = node->set_size != set_size || (node->position_in_set == 0) != (position == 0);
    node->position_in_set = position;
    node->set_size = set_size;
    t.mark(node);
    if (size_changed && node->parent != nullptr) {
        t.mark(node->parent); // the container carries the set size (below)
    }
    return VX_OK;
}

vx_result vx_a11y_node_set_level(vx_a11y_node *node, uint32_t level) {
    if (node == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (node->level == level) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->level = level;
    t.mark(node);
    if (node->parent != nullptr) {
        t.mark(node->parent); // set groups split by level
    }
    return VX_OK;
}

uint32_t vx_a11y_node_get_level(const vx_a11y_node *node) {
    if (node == nullptr) {
        return 0U;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    return node->level;
}

vx_result vx_a11y_node_set_keyboard_shortcut(vx_a11y_node *node, const char *shortcut_utf8) {
    return set_text(node, &vx_a11y_node::keyboard_shortcut, shortcut_utf8);
}

vx_result vx_a11y_node_set_access_key(vx_a11y_node *node, const char *key_utf8) {
    return set_text(node, &vx_a11y_node::access_key, key_utf8);
}

size_t vx_a11y_node_get_keyboard_shortcut(const vx_a11y_node *node, char *buffer, size_t buffer_size) {
    return get_text(node, &vx_a11y_node::keyboard_shortcut, buffer, buffer_size);
}

size_t vx_a11y_node_get_access_key(const vx_a11y_node *node, char *buffer, size_t buffer_size) {
    return get_text(node, &vx_a11y_node::access_key, buffer, buffer_size);
}

vx_result vx_a11y_node_set_table_size(vx_a11y_node *node, uint32_t row_count, uint32_t column_count) {
    if (node == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (node->row_count == row_count && node->column_count == column_count) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->row_count = row_count;
    node->column_count = column_count;
    t.mark(node);
    return VX_OK;
}

vx_result vx_a11y_node_set_table_index(vx_a11y_node *node, uint32_t row_index, uint32_t column_index) {
    if (node == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if (node->row_index == row_index && node->column_index == column_index) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->row_index = row_index;
    node->column_index = column_index;
    t.mark(node);
    return VX_OK;
}

vx_result vx_a11y_node_get_table_index(const vx_a11y_node *node, uint32_t *out_row_index,
                                       uint32_t *out_column_index) {
    if (node == nullptr || out_row_index == nullptr || out_column_index == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    *out_row_index = node->row_index;
    *out_column_index = node->column_index;
    return node->row_index == VX_A11Y_NO_INDEX && node->column_index == VX_A11Y_NO_INDEX ? VX_ERROR_NOT_FOUND
                                                                                          : VX_OK;
}

vx_result vx_a11y_node_set_orientation(vx_a11y_node *node, uint32_t orientation) {
    if (node == nullptr || orientation > VX_A11Y_ORIENTATION_VERTICAL) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return set_field(node, &vx_a11y_node::orientation, orientation);
}

uint32_t vx_a11y_node_get_state(const vx_a11y_node *node) {
    if (node == nullptr) {
        return 0U;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    return node->state;
}

size_t vx_a11y_tree_node_count(const vx_a11y_tree *tree) {
    if (tree == nullptr) {
        return 0U;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    return tree->nodes.size();
}

vx_a11y_node *vx_a11y_tree_find(const vx_a11y_tree *tree, vx_a11y_node_id id) {
    if (tree == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    const auto it = tree->nodes.find(id);
    return it != tree->nodes.end() ? it->second.get() : nullptr;
}

vx_a11y_node *vx_a11y_node_parent(const vx_a11y_node *node) {
    if (node == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    return node->parent;
}

size_t vx_a11y_node_child_count(const vx_a11y_node *node) {
    if (node == nullptr) {
        return 0U;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    return node->children.size();
}

vx_a11y_node *vx_a11y_node_child_at(const vx_a11y_node *node, size_t index) {
    if (node == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    return index < node->children.size() ? node->children[index] : nullptr;
}

vx_result vx_a11y_node_add_action(vx_a11y_node *node, uint32_t action) {
    if (node == nullptr || action > kMaxAction) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_tree &t = *node->tree;
    std::lock_guard<std::mutex> lock(t.mutex);
    if ((node->actions & (1U << action)) != 0U) {
        return VX_OK;
    }
    if (!t.reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    node->actions |= 1U << action;
    t.mark(node);
    return VX_OK;
}

bool vx_a11y_node_supports_action(const vx_a11y_node *node, uint32_t action) {
    if (node == nullptr || action > kMaxAction) {
        return false;
    }
    std::lock_guard<std::mutex> lock(node->tree->mutex);
    return (node->actions & (1U << action)) != 0U;
}

vx_result vx_a11y_tree_set_focus(vx_a11y_tree *tree, vx_a11y_node_id node_id) {
    if (tree == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    if (node_id != 0 && tree->nodes.find(node_id) == tree->nodes.end()) {
        return VX_ERROR_NOT_FOUND;
    }
    if (tree->focus != node_id) {
        tree->focus = node_id;
        tree->focus_dirty = true;
    }
    return VX_OK;
}

vx_a11y_node_id vx_a11y_tree_get_focus(const vx_a11y_tree *tree) {
    if (tree == nullptr) {
        return 0U;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    return tree->focus;
}

vx_result vx_a11y_tree_dispatch_action(vx_a11y_tree *tree, const vx_a11y_action_request *request) {
    if (tree == nullptr || request == nullptr || request->struct_size < sizeof(vx_a11y_action_request) ||
        request->action > kMaxAction) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_a11y_action_fn handler = nullptr;
    void *userdata = nullptr;
    {
        std::lock_guard<std::mutex> lock(tree->mutex);
        if (tree->nodes.find(request->target) == tree->nodes.end()) {
            return VX_ERROR_NOT_FOUND;
        }
        handler = tree->action_handler;
        userdata = tree->action_userdata;
    }
    if (handler == nullptr) {
        return VX_ERROR_INVALID_STATE;
    }
    handler(request, userdata); // outside the lock, as from AccessKit
    return VX_OK;
}

vx_result vx_a11y_tree_set_action_handler(vx_a11y_tree *tree, vx_a11y_action_fn handler, void *userdata) {
    if (tree == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    tree->action_handler = handler;
    tree->action_userdata = userdata;
    return VX_OK;
}

vx_result vx_a11y_tree_set_scale(vx_a11y_tree *tree, float dpi_scale) {
    if (tree == nullptr || !std::isfinite(dpi_scale) || dpi_scale <= 0.0f || dpi_scale > 64.0f) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    if (tree->scale == dpi_scale) {
        return VX_OK;
    }
    if (!tree->reserve_dirty()) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    tree->scale = dpi_scale;
    tree->mark(tree->root); // the root carries the scale transform
    return VX_OK;
}

vx_result vx_a11y_tree_set_window_bounds(vx_a11y_tree *tree, const vx_rect *outer, const vx_rect *inner) {
    if (tree == nullptr || outer == nullptr || inner == nullptr || !finite_rect(*outer) || !finite_rect(*inner)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::unique_lock<std::mutex> lock(tree->mutex);
    tree->outer = *outer;
    tree->inner = *inner;
    tree->have_window_bounds = true;
#if defined(VEXEL_A11Y_ADAPTER) && !defined(_WIN32)
    accesskit_unix_adapter *adapter = tree->adapter;
    lock.unlock();
    if (adapter != nullptr) {
        accesskit_unix_adapter_set_root_window_bounds(adapter, to_rect(*outer), to_rect(*inner));
    }
#endif
    return VX_OK;
}

vx_result vx_a11y_tree_set_window_focused(vx_a11y_tree *tree, bool focused) {
    if (tree == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::unique_lock<std::mutex> lock(tree->mutex);
    tree->window_focused = focused;
#if defined(VEXEL_A11Y_ADAPTER) && !defined(_WIN32)
    accesskit_unix_adapter *adapter = tree->adapter;
    lock.unlock();
    if (adapter != nullptr) {
        accesskit_unix_adapter_update_window_focus_state(adapter, focused);
    }
#endif
    return VX_OK;
}

#if defined(VEXEL_A11Y_ADAPTER) && defined(_WIN32)
namespace {
// AccessKit's UI Automation provider is free-threaded: UI Automation calls
// it on its own worker threads (or on the client's thread in process), and
// it converts node bounds to screen pixels with ClientToScreen there. Those
// threads take the process DPI awareness, so in a process without one the
// result is virtualized to 96 DPI while UI Automation expects physical
// pixels from a per-monitor window: rectangles come out shrunk and shifted
// at any scale but 100%. Make the process per-monitor v2, like every
// VexelUI window, unless the application already chose (manifest or API).
void ensure_per_monitor_process() {
    using GetForProcess = DPI_AWARENESS_CONTEXT(WINAPI *)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 == nullptr) {
        return;
    }
    // GetDpiAwarenessContextForProcess needs Windows 10 1803.
    const auto get_for_process = reinterpret_cast<GetForProcess>(
        reinterpret_cast<void *>(GetProcAddress(user32, "GetDpiAwarenessContextForProcess")));
    if (get_for_process != nullptr) {
        const DPI_AWARENESS_CONTEXT current = get_for_process(GetCurrentProcess());
        if (current != nullptr && GetAwarenessFromDpiAwarenessContext(current) == DPI_AWARENESS_PER_MONITOR_AWARE) {
            return;
        }
    }
    // Fails harmlessly (ERROR_ACCESS_DENIED) if the application set it.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
}
} // namespace
#endif

vx_result vx_a11y_tree_attach(vx_a11y_tree *tree, const vx_surface_desc *surface) {
    if (tree == nullptr || surface == nullptr || surface->struct_size < sizeof(vx_surface_desc)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    {
        std::lock_guard<std::mutex> lock(tree->mutex);
        if (tree->attached) {
            return VX_ERROR_ALREADY_EXISTS;
        }
        if (std::isfinite(surface->dpi_scale) && surface->dpi_scale > 0.0f && surface->dpi_scale <= 64.0f &&
            surface->dpi_scale != tree->scale && tree->reserve_dirty()) {
            tree->scale = surface->dpi_scale;
            tree->mark(tree->root);
        }
    }
#if defined(VEXEL_A11Y_ADAPTER) && defined(_WIN32)
    if (surface->kind != VX_SURFACE_WIN32) {
        return VX_ERROR_UNSUPPORTED;
    }
    HWND hwnd = static_cast<HWND>(surface->native_window);
    if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (IsWindowVisible(hwnd) != FALSE) {
        return VX_ERROR_INVALID_STATE; // AccessKit requires attaching before the first show
    }
    DWORD pid = 0;
    if (GetWindowThreadProcessId(hwnd, &pid) != GetCurrentThreadId()) {
        return VX_ERROR_INVALID_STATE; // must run on the window's thread
    }
    ensure_per_monitor_process();
    accesskit_windows_subclassing_adapter *adapter =
        accesskit_windows_subclassing_adapter_new(hwnd, full_update, tree, on_action, tree);
    if (adapter == nullptr) {
        return VX_ERROR_PLATFORM;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    tree->adapter = adapter;
    tree->attached = true;
    return VX_OK;
#elif defined(VEXEL_A11Y_ADAPTER)
    if (surface->kind != VX_SURFACE_X11 && surface->kind != VX_SURFACE_WAYLAND) {
        return VX_ERROR_UNSUPPORTED;
    }
    accesskit_unix_adapter *adapter =
        accesskit_unix_adapter_new(full_update, tree, on_action, tree, on_deactivate, tree);
    if (adapter == nullptr) {
        return VX_ERROR_PLATFORM;
    }
    bool focused = false;
    bool have_bounds = false;
    vx_rect outer{};
    vx_rect inner{};
    {
        std::lock_guard<std::mutex> lock(tree->mutex);
        tree->adapter = adapter;
        tree->attached = true;
        focused = tree->window_focused;
        have_bounds = tree->have_window_bounds;
        outer = tree->outer;
        inner = tree->inner;
    }
    if (have_bounds) {
        accesskit_unix_adapter_set_root_window_bounds(adapter, to_rect(outer), to_rect(inner));
    }
    if (focused) {
        accesskit_unix_adapter_update_window_focus_state(adapter, true);
    }
    return VX_OK;
#else
    return VX_ERROR_UNSUPPORTED; // built without AccessKit (VEXEL_WITH_ACCESSKIT=OFF)
#endif
}

vx_result vx_a11y_tree_detach(vx_a11y_tree *tree) {
    if (tree == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    release_adapter(tree);
    return VX_OK;
}

bool vx_a11y_tree_is_active(const vx_a11y_tree *tree) { return tree != nullptr && tree->active.load(); }

size_t vx_a11y_tree_pending_count(const vx_a11y_tree *tree) {
    if (tree == nullptr) {
        return 0U;
    }
    std::lock_guard<std::mutex> lock(tree->mutex);
    return tree->dirty.size();
}

vx_result vx_a11y_tree_publish(vx_a11y_tree *tree) {
    if (tree == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
#if defined(VEXEL_A11Y_ADAPTER)
#  if defined(_WIN32)
    accesskit_windows_subclassing_adapter *adapter = nullptr;
#  else
    accesskit_unix_adapter *adapter = nullptr;
#  endif
    {
        std::lock_guard<std::mutex> lock(tree->mutex);
        if (tree->dirty.empty() && !tree->focus_dirty) {
            return VX_OK;
        }
        adapter = tree->adapter;
        if (adapter == nullptr || !tree->active.load()) {
            tree->clear_dirty(); // activation sends a full snapshot anyway
            return VX_OK;
        }
    }
    IncrementalCall call{tree, false};
#  if defined(_WIN32)
    accesskit_windows_queued_events *events =
        accesskit_windows_subclassing_adapter_update_if_active(adapter, incremental_update, &call);
    if (events != nullptr) {
        accesskit_windows_queued_events_raise(events);
    }
#  else
    accesskit_unix_adapter_update_if_active(adapter, incremental_update, &call);
#  endif
    if (!call.called) {
        tree->active.store(false); // nobody listening any more
        std::lock_guard<std::mutex> lock(tree->mutex);
        tree->clear_dirty();
    }
    return VX_OK;
#else
    std::lock_guard<std::mutex> lock(tree->mutex);
    tree->clear_dirty();
    return VX_OK;
#endif
}

} // extern "C"
