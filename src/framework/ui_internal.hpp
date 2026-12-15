// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-ui (Layer 2) internal declarations. Private to src/framework.
//
// Layering rule: this file and everything under src/framework/ include only
// public headers from include/vexel/ plus the C++ standard library. Layer 1
// is used exclusively through its C11 ABI (the `layering` test enforces it).
//
// Structure:
//   app.cpp               vx_app, the run loop, posted tasks, timers, shortcuts
//   theme.cpp             built-in themes, token resolution
//   signal.cpp            reactive signals and widget bindings
//   paint.cpp             Painter (canvas + theme + text), icons, text blocks
//   ui_window.cpp         vx_ui_window: chrome presets, event routing, focus
//                         ring, layout and dirty-rect passes, accessibility
//   widget.cpp            vx_widget base class and the widget C API
//   widgets_basic.cpp     containers, Label, Button, Checkbox, Toggle,
//                         RadioGroup, Slider, custom (plugin) widgets
//   widget_text_input.cpp TextInput
//   widgets_scroll.cpp    ScrollView, ListView
//   widgets_popup.cpp     Dropdown, Modal, ContextMenu
//
// Phase 4 widget pack:
//   widgets_pack.cpp      ProgressBar, Tooltip, Image, Splitter, TabView
//   widget_tree_view.cpp  TreeView
//   widget_table.cpp      Table
//   widgets_menu.cpp      MenuBar, Menu
//   widget_spin_box.cpp   SpinBox (NumberInput)
//   widget_text_area.cpp  TextArea
//   widgets_pickers.cpp   DatePicker, ColorPicker
//
// Phase 5 desktop integration:
//   desktop_ui.cpp        owned windows, moving widgets between windows,
//                         pop-out windows, widget drag and drop (pointer,
//                         OS hand-off, keyboard alternative)
//   dialogs_ui.cpp        native dialogs with built-in fallbacks

#pragma once

#include <vexel/vexel.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vexel::ui {

class UiWindow;
class Painter;
struct App;

using Clock = std::chrono::steady_clock;
uint64_t now_ns();

// Start-up trace (VEXEL_STARTUP_TRACE=1): each mark records the time since the
// OS created the process; the list goes to stderr when the first frame is
// presented. Off (one cached flag test) unless the variable is set.
void startup_mark(const char *what);

// ---- small helpers ----------------------------------------------------------

inline bool contains(const vx_rect &r, vx_point p) {
    return p.x >= r.x && p.y >= r.y && p.x < r.x + r.width && p.y < r.y + r.height;
}
inline bool empty(const vx_rect &r) { return !(r.width > 0.0f) || !(r.height > 0.0f); }
vx_rect intersect(const vx_rect &a, const vx_rect &b);
vx_rect unite(const vx_rect &a, const vx_rect &b);
inline vx_rect inset(const vx_rect &r, float dx, float dy) {
    return vx_rect{r.x + dx, r.y + dy, r.width - 2.0f * dx, r.height - 2.0f * dy};
}
inline bool same_rect(const vx_rect &a, const vx_rect &b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}
inline vx_color with_alpha(vx_color c, float a) { return vx_color{c.r, c.g, c.b, c.a * a}; }
vx_color mix(vx_color a, vx_color b, float t);
std::string utf8_copy(const char *s);
// Copy into a C buffer (NUL-terminated, cut at a code point), snprintf style.
size_t copy_out(const std::string &s, char *buffer, size_t size);

// ---- RAII wrappers for Layer 1 handles ----------------------------------------

struct LayoutDeleter {
    void operator()(vx_layout_node *n) const { vx_layout_node_destroy(n); }
};
struct TextLayoutDeleter {
    void operator()(vx_text_layout *l) const { vx_text_layout_destroy(l); }
};
using LayoutPtr = std::unique_ptr<vx_layout_node, LayoutDeleter>;
using TextLayoutPtr = std::unique_ptr<vx_text_layout, TextLayoutDeleter>;

// ---- themes -------------------------------------------------------------------

struct Theme {
    std::string name;
    vx_color window_bg{}, surface{}, surface_border{}, text{}, text_secondary{}, text_disabled{};
    vx_color accent{}, accent_text{}, control_bg{}, control_hover{}, control_pressed{}, control_border{};
    vx_color focus_ring{}, selection{}, selection_text{};
    vx_color titlebar_bg{}, titlebar_text{}, titlebar_inactive{}, caption_hover{}, caption_close_hover{};
    vx_color overlay{}, shadow{};
    float control_radius = 4.0f;
    float titlebar_height = 32.0f;
    float font_size = 14.0f;
};

void register_builtin_themes();
const char *builtin_theme_name(uint32_t chrome, uint32_t scheme);
// Resolve every token of `name` through vx_theme_lookup (plugins included);
// tokens it lacks come from `fallback` (a built-in theme).
void resolve_theme(const std::string &name, const char *fallback, Theme &out);
const char *preset_font_family(uint32_t chrome);

// ---- fonts and text -------------------------------------------------------------

// Fonts are cached per (family, size, weight) for the app's lifetime, so
// text layouts never outlive their font.
struct FontKey {
    std::string family;
    float size = 0.0f;
    uint32_t weight = 0;
    bool operator<(const FontKey &o) const {
        if (family != o.family) {
            return family < o.family;
        }
        if (size != o.size) {
            return size < o.size;
        }
        return weight < o.weight;
    }
};

// A piece of text and its shaped layout, rebuilt when the text, font or
// wrap width changes.
class TextBlock {
  public:
    // Returns true if the layout was rebuilt.
    bool update(vx_text_context *ctx, vx_font *font, const std::string &text, float max_width,
                uint32_t align = VX_TEXT_ALIGN_START);
    const vx_text_layout *layout() const { return layout_.get(); }
    const vx_font *font() const { return font_; }
    const std::string &text() const { return text_; }
    vx_size size() const { return size_; }
    float baseline() const { return baseline_; }
    void reset() {
        layout_.reset();
        font_ = nullptr;
    }

  private:
    TextLayoutPtr layout_;
    vx_font *font_ = nullptr;
    std::string text_;
    float max_width_ = -2.0f;
    uint32_t align_ = 0;
    vx_size size_{0.0f, 0.0f};
    float baseline_ = 0.0f;
};

// ---- drawing ---------------------------------------------------------------------

enum class Icon : int {
    Check = 0,
    ChevronDown,
    Close,
    Minimize,
    Maximize,
    Restore,
    ChevronRight,
    ChevronLeft,
    ChevronUp,
    Count
};

// Procedural line icons rasterized at the window's scale into one A8 strip.
class IconStrip {
  public:
    void build(float scale, float logical_size);
    void draw(vx_canvas *canvas, Icon icon, vx_point center, float scale, vx_color color) const;

  private:
    std::vector<uint8_t> pixels_;
    vx_image_view view_{};
    int32_t cell_ = 0;
    float built_scale_ = 0.0f;
    float built_size_ = 0.0f;
};

class Painter {
  public:
    Painter(vx_canvas *canvas_, float scale_, const Theme &theme_, IconStrip &icons_, IconStrip &small_icons_,
            vx_rect damage_)
        : canvas(canvas_), scale(scale_), theme(theme_), icons(icons_), small_icons(small_icons_), damage(damage_),
          bg(theme_.window_bg) {}

    vx_canvas *canvas;
    float scale;
    const Theme &theme;
    IconStrip &icons;       // caption buttons (10 px)
    IconStrip &small_icons; // checkmarks, chevrons (12 px)
    vx_rect damage;         // logical
    vx_color bg;            // what is behind the widget being painted
    uint32_t widgets_painted = 0;

    void fill(const vx_rect &r, vx_color c) const;
    void round(const vx_rect &r, float radius, vx_color c) const;
    // A rounded rectangle with a 1 px border: border color, then the fill inset.
    void bordered(const vx_rect &r, float radius, vx_color fill, vx_color border, float width = 1.0f) const;
    // Keyboard focus indicator around `r` (outside it).
    void focus_ring(const vx_rect &r, float radius) const;
    void shadow(const vx_rect &r, float radius, float blur, vx_point offset, vx_color c) const;
    void text(const TextBlock &block, vx_point at, vx_color color, const vx_rect *clip = nullptr) const;
    void icon(Icon i, vx_point center, vx_color color) const;
    // A 1 px outline of `r` (inside it).
    void outline(const vx_rect &r, vx_color c, float width = 1.0f) const;
    void push_clip(const vx_rect &r) const { vx_canvas_push_clip(canvas, &r); }
    void pop_clip() const { vx_canvas_pop_clip(canvas); }
};

// ---- widgets ------------------------------------------------------------------

struct Connection {
    uint32_t id = 0;
    uint32_t signal = 0;
    vx_widget_fn fn = nullptr;
    void *userdata = nullptr;
};

// A pending request from assistive technology, applied on the UI thread.
struct A11yAction {
    uint32_t action = 0;
    vx_a11y_node_id target = 0;
    std::string value;
    vx_a11y_text_position anchor{0, 0};
    vx_a11y_text_position focus{0, 0};
};

struct MouseEvent {
    vx_point pos{0.0f, 0.0f}; // logical window coordinates
    uint32_t button = 0;
    uint32_t clicks = 1;
    uint32_t modifiers = 0;
};

constexpr uint32_t kModMask = VX_MOD_SHIFT | VX_MOD_CTRL | VX_MOD_ALT | VX_MOD_SUPER;
constexpr float kWheelStep = 48.0f;
constexpr float kScrollBarWidth = 6.0f;
constexpr float kScrollBarHit = 12.0f;

// Vertical scroll state and the overlay scroll bar of scrolling widgets
// (ScrollView, ListView, TreeView, Table, TextArea).
class Scroller {
  public:
    float offset = 0.0f;
    float content = 0.0f;  // total height
    float viewport = 0.0f; // visible height
    bool dragging = false;
    float drag_start_y = 0.0f;
    float drag_start_offset = 0.0f;

    float max_offset() const { return content > viewport ? content - viewport : 0.0f; }
    bool clamp() {
        float c = offset < 0.0f ? 0.0f : offset;
        c = c > max_offset() ? max_offset() : c;
        const bool changed = c != offset;
        offset = c;
        return changed;
    }
    bool can_scroll() const { return content > viewport + 0.5f; }
    vx_rect thumb(const vx_rect &frame) const;
    bool over_bar(const vx_rect &frame, vx_point p) const {
        return can_scroll() && p.x >= frame.x + frame.width - kScrollBarHit && contains(frame, p);
    }
    void paint(Painter &p, const vx_rect &frame, bool hot) const;
    // Pointer y -> offset while dragging the thumb.
    void drag(const vx_rect &frame, float y);
    // Mouse down on the bar: starts a thumb drag (true) or pages toward the
    // pointer (false, offset changed).
    bool press(const vx_rect &frame, vx_point p, float page);
};

// Calendar helpers (DatePicker): days since 1970-01-01 <-> civil dates.
int64_t days_from_civil(int32_t year, uint32_t month, uint32_t day);
void civil_from_days(int64_t days, int32_t &year, uint32_t &month, uint32_t &day);
bool valid_date(int32_t year, uint32_t month, uint32_t day);
uint32_t days_in_month(int32_t year, uint32_t month);

// "Ctrl+Shift+S" for a key and modifiers (menu shortcuts, a11y).
std::string shortcut_text(uint32_t key, uint32_t modifiers);
// "&File" -> "File", the mnemonic's key (VX_KEY_F, or 0) and the byte of
// the underlined letter in the result. "&&" is a literal "&".
std::string strip_mnemonic(const std::string &text, uint32_t *out_key, size_t *out_underline_byte);

} // namespace vexel::ui

// The widget base class. The C API's vx_widget handle is this object; each
// kind of widget derives from it.
struct vx_widget {
    vx_widget(uint32_t kind, vexel::ui::UiWindow *window);
    vx_widget(const vx_widget &) = delete;
    vx_widget &operator=(const vx_widget &) = delete;
    virtual ~vx_widget();

    // ---- identity and tree --------------------------------------------------
    uint32_t kind;
    vexel::ui::UiWindow *window; // non-owning; the window outlives its widgets
    vx_widget *parent = nullptr; // non-owning
    std::vector<std::unique_ptr<vx_widget>> children;
    bool overlay = false; // MODAL / CONTEXT_MENU: own layout root, drawn on top

    // ---- layout -------------------------------------------------------------
    vx_layout_node *node = nullptr; // owned (destroyed in ~vx_widget after detaching)
    vx_rect frame{0.0f, 0.0f, 0.0f, 0.0f};   // absolute logical window coordinates
    vx_rect visible{0.0f, 0.0f, 0.0f, 0.0f}; // frame clipped by scrolling ancestors
    bool placed = false;
    // Layout node that receives in-flow children (scroll views and dialogs
    // keep their content in a separate root).
    virtual vx_layout_node *content_node() { return node; }

    // ---- state --------------------------------------------------------------
    std::string text;
    std::string placeholder;
    std::string a11y_label_override;
    bool has_label_override = false;
    bool enabled = true;
    bool shown = true;
    bool hovered = false;
    bool pressed = false;
    std::vector<std::string> items;
    std::vector<vexel::ui::Connection> connections;
    vx_signal *bindings[4] = {nullptr, nullptr, nullptr, nullptr};
    uint32_t binding_subs[4] = {0, 0, 0, 0};
    vx_widget *context_menu = nullptr; // non-owning

    // ---- drag and drop (desktop_ui.cpp) -------------------------------------
    vx_drag_source_desc drag_source{}; // provide == nullptr: not a source
    uint32_t drop_formats = 0;         // 0: not a drop target
    vx_drop_fn drop_fn = nullptr;
    void *drop_userdata = nullptr;

    // ---- accessibility ------------------------------------------------------
    vx_a11y_node *a11y = nullptr; // owned by the window's tree
    virtual uint32_t a11y_role() const { return VX_A11Y_ROLE_GROUP; }
    // Label, value, state and actions; called after any change.
    virtual void update_a11y();
    // The node screen readers should see focused while this widget has focus.
    virtual vx_a11y_node *a11y_focus_node() { return a11y; }
    // A request whose target is this widget's node or one of its own extra
    // nodes (list rows, menu items). Returns true if handled.
    virtual bool on_a11y_action(const vexel::ui::A11yAction &action);
    // Extra node ids this widget answers for.
    virtual bool owns_a11y_node(vx_a11y_node_id id) const;

    // ---- behavior -----------------------------------------------------------
    virtual bool focusable() const { return false; }
    bool can_focus() const;
    virtual void paint(vexel::ui::Painter &p);
    virtual void paint_overlay(vexel::ui::Painter &p) { (void)p; }
    virtual bool measures() const { return false; }
    virtual vx_size measure(vx_size available) {
        (void)available;
        return vx_size{0.0f, 0.0f};
    }
    // After this widget's frame is final, before its children are placed:
    // scroll views lay out their content here. Returns the origin offset for
    // children (scrolling) through `child_offset`.
    virtual void placed_self(vx_point &child_offset) { (void)child_offset; }
    // Clip that children are confined to (scroll views); default none.
    virtual bool clips_children() const { return false; }
    virtual vx_widget *hit_test(vx_point p);
    virtual bool on_key(const vx_event_key &key) {
        (void)key;
        return false;
    }
    virtual bool on_text(const char *utf8) {
        (void)utf8;
        return false;
    }
    virtual void on_composition() {}
    virtual bool on_mouse_down(const vexel::ui::MouseEvent &e) {
        (void)e;
        return false;
    }
    virtual void on_mouse_up(const vexel::ui::MouseEvent &e) { (void)e; }
    virtual void on_mouse_drag(const vexel::ui::MouseEvent &e) { (void)e; }
    virtual void on_mouse_move(vx_point p) { (void)p; }
    virtual bool on_wheel(const vx_event_wheel &w, vx_point p) {
        (void)w;
        (void)p;
        return false;
    }
    virtual void on_hover(bool inside);
    virtual void on_focus(bool focused);
    virtual void on_theme_changed() {}
    // Initial layout style of a new widget (after the kind's defaults).
    virtual void default_style(vx_layout_style &style) { (void)style; }
    virtual void activate() {} // Space / Enter / a11y click

    // Value (see vx_widget_set_value).
    virtual bool has_value() const { return false; }
    virtual double get_value() const { return 0.0; }
    // Clamps; notifies ON_CHANGE and bound signals when it changed.
    virtual void set_value(double v, bool from_user) {
        (void)v;
        (void)from_user;
    }
    virtual void set_range(double min, double max, double step) {
        (void)min;
        (void)max;
        (void)step;
    }
    virtual void text_changed(bool from_user);
    virtual void items_changed() { relayout(); }
    // Overlay widgets.
    virtual bool open(const vx_point *at) {
        (void)at;
        return false;
    }
    virtual bool close() { return false; }
    virtual bool is_open() const { return false; }
    // Called when ancestors scroll so it is visible.
    virtual void scroll_to_show(const vx_rect &r) { (void)r; }
    virtual bool is_scroller() const { return false; }
    // An in-flow widget whose popup (dropdown list, calendar, palette) it
    // paints and hit-tests itself while it is an open overlay.
    virtual bool popup_in_self() const { return false; }
    // Context menus and menus: while open, screen readers follow their
    // highlighted item, and closing returns focus.
    virtual bool is_menu() const { return false; }
    // A key the focused descendant did not handle (Ctrl+Tab in a TabView).
    virtual bool on_ancestor_key(const vx_event_key &key) {
        (void)key;
        return false;
    }
    // Window-wide keys for registered widgets (UiWindow::key_hooks): menu
    // shortcuts, F10 and Alt+mnemonic for menu bars.
    virtual bool on_window_key(const vx_event_key &key) {
        (void)key;
        return false;
    }
    // Alt pressed and released alone (menu bars).
    virtual bool on_alt_tap() { return false; }

    // ---- helpers ------------------------------------------------------------
    void invalidate();           // repaint this widget's visible area
    void invalidate(const vx_rect &r);
    void relayout();             // size or content changed
    void emit(uint32_t signal);  // ON_* callbacks
    void notify_value_binding(); // two-way VALUE binding
    void notify_text_binding();  // two-way TEXT binding
    bool is_shown_in_tree() const;
    bool is_enabled_in_tree() const;
    bool has_focus() const;
    const std::string &a11y_label() const { return has_label_override ? a11y_label_override : text; }
    vexel::ui::App &app() const;
    const vexel::ui::Theme &theme() const;
    vx_font *font(float scale_size = 1.0f, uint32_t weight = VX_FONT_WEIGHT_REGULAR) const;
    vx_text_context *text_context() const;
    float control_height() const;
    void apply_style_defaults();
    void apply_binding(uint32_t property);
    void unbind_all();
};

// Custom (plugin) widgets need their own instance pointer for the C API.
namespace vexel::ui {

std::unique_ptr<vx_widget> make_widget(uint32_t kind, UiWindow *window);
std::unique_ptr<vx_widget> make_text_input(UiWindow *window);
std::unique_ptr<vx_widget> make_scroll_view(UiWindow *window);
std::unique_ptr<vx_widget> make_list_view(UiWindow *window);
std::unique_ptr<vx_widget> make_dropdown(UiWindow *window);
std::unique_ptr<vx_widget> make_modal(UiWindow *window);
std::unique_ptr<vx_widget> make_context_menu(UiWindow *window);
// Phase 4 widget pack.
std::unique_ptr<vx_widget> make_tab_view(UiWindow *window);
std::unique_ptr<vx_widget> make_tab_page(UiWindow *window);
std::unique_ptr<vx_widget> make_progress_bar(UiWindow *window);
std::unique_ptr<vx_widget> make_tooltip(UiWindow *window);
std::unique_ptr<vx_widget> make_image(UiWindow *window);
std::unique_ptr<vx_widget> make_splitter(UiWindow *window);
std::unique_ptr<vx_widget> make_tree_view(UiWindow *window);
std::unique_ptr<vx_widget> make_table(UiWindow *window);
std::unique_ptr<vx_widget> make_menu_bar(UiWindow *window);
std::unique_ptr<vx_widget> make_menu(UiWindow *window);
std::unique_ptr<vx_widget> make_spin_box(UiWindow *window);
std::unique_ptr<vx_widget> make_text_area(UiWindow *window);
std::unique_ptr<vx_widget> make_date_picker(UiWindow *window);
std::unique_ptr<vx_widget> make_color_picker(UiWindow *window);
// Attach a new widget under `parent` (layout node, a11y node, theme).
vx_result attach_widget(vx_widget *parent, std::unique_ptr<vx_widget> w, vx_widget **out);
// Widget pack APIs (each in its widget's file).
vx_result tab_view_add_page(vx_widget *tabs, const char *title, vx_widget **out_page);
vx_result tree_view_add_node(vx_widget *tree, uint32_t parent, const char *text, uint32_t *out_id);
vx_result tree_view_remove_node(vx_widget *tree, uint32_t id);
vx_result tree_view_clear(vx_widget *tree);
vx_result tree_view_set_node_text(vx_widget *tree, uint32_t id, const char *text);
size_t tree_view_get_node_text(const vx_widget *tree, uint32_t id, char *buffer, size_t size);
vx_result tree_view_set_expanded(vx_widget *tree, uint32_t id, bool expanded);
bool tree_view_is_expanded(const vx_widget *tree, uint32_t id);
size_t tree_view_node_count(const vx_widget *tree);
vx_result tree_view_scroll_to(vx_widget *tree, uint32_t id);
vx_result menu_bar_add_menu(vx_widget *bar, const char *title, vx_widget **out_menu);
vx_result menu_add_item(vx_widget *menu, const char *text, uint32_t key, uint32_t mods, uint32_t flags,
                        bool separator, uint32_t *out_index);
vx_result menu_set_item_flag(vx_widget *menu, uint32_t index, uint32_t flag, bool on);
bool menu_item_has_flag(const vx_widget *menu, uint32_t index, uint32_t flag);
vx_result splitter_set_vertical(vx_widget *splitter, bool vertical);
vx_result image_set_pixels(vx_widget *image, int32_t width, int32_t height, int32_t stride, const void *pixels,
                           bool premultiplied);
vx_result image_set_fit(vx_widget *image, uint32_t fit);
vx_result table_add_column(vx_widget *table, const char *title, float width);
size_t table_column_count(const vx_widget *table);
vx_result table_set_source(vx_widget *table, size_t rows, vx_table_text_fn fn, void *userdata);
vx_result table_scroll_to(vx_widget *table, size_t row);
size_t table_current_column(const vx_widget *table);
vx_result color_picker_set(vx_widget *picker, vx_color color);
vx_result color_picker_get(const vx_widget *picker, vx_color *out);
// ListView API (widgets_scroll.cpp).
vx_result list_view_set_source(vx_widget *list, size_t count, vx_list_text_fn fn, void *userdata);
vx_result list_view_scroll_to(vx_widget *list, size_t row);
std::unique_ptr<vx_widget> make_custom_widget(const vx_widget_class_vtable &vtable, UiWindow *window);
void *custom_instance(const vx_widget *w);
bool widget_class_vtable(vx_widget_class_id id, vx_widget_class_vtable &out);

// Measure trampoline for layout leaves.
vx_size measure_widget(vx_layout_node *node, vx_size available, void *userdata);

// ---- the framework window ----------------------------------------------------

struct Shortcut {
    uint32_t id = 0;
    uint32_t key = 0;
    uint32_t modifiers = 0;
    vx_shortcut_fn fn = nullptr;
    void *userdata = nullptr;
};

class UiWindow {
  public:
    UiWindow(App &app);
    ~UiWindow();
    UiWindow(const UiWindow &) = delete;
    UiWindow &operator=(const UiWindow &) = delete;

    vx_result init(const vx_ui_window_desc &desc);
    vx_result show();
    vx_result show_native(); // a11y attach and the OS show
    void finish_show();      // bounds, focus, first damage
    void destroy_resources(); // OS window closed
    void release_native();    // after close: drop the OS window and canvas; widgets stay valid

    App &app;
    vx_window *window = nullptr;
    vx_canvas *canvas = nullptr;
    vx_a11y_tree *a11y_tree = nullptr;
    std::unique_ptr<vx_widget> root;
    LayoutPtr root_node; // root->node, owned here as the layout root
    bool closed = false;

    // Geometry.
    float width = 0.0f;
    float height = 0.0f;
    float scale = 1.0f;
    bool active = true;
    bool maximized = false;
    uint32_t chrome = VX_CHROME_NATIVE;
    bool borderless = false;
    std::string title;

    // Theme in effect.
    Theme theme;
    uint64_t theme_generation = 0;
    vx_font *last_font_ = nullptr; // font of the last theme refresh
    void refresh_theme();
    std::string font_family() const;

    // Focus and input.
    vx_widget *focus = nullptr;
    bool focus_visible = false; // focus moved by keyboard: draw the ring
    vx_widget *hover = nullptr;
    vx_widget *capture = nullptr; // receives drags until the button is released
    std::vector<vx_widget *> overlays; // open overlays, topmost last
    std::vector<vx_widget *> focus_before_overlay;
    void set_focus(vx_widget *w, bool visible);
    void focus_next(bool backward);
    void collect_focusable(vx_widget *w, std::vector<vx_widget *> &out);
    void widget_destroyed(vx_widget *w);
    void open_overlay(vx_widget *w);
    void close_overlay(vx_widget *w);
    vx_widget *top_overlay() const { return overlays.empty() ? nullptr : overlays.back(); }

    std::vector<Shortcut> shortcuts;
    uint32_t next_shortcut_id = 1;

    // Widgets that see window-wide keys (menu bars, menus).
    std::vector<vx_widget *> key_hooks;
    bool alt_armed = false; // Alt is down and nothing else happened since

    // Access-key underlines in menu bars and menus, drawn the native way:
    // hidden until Alt is held or a menu is used from the keyboard, always
    // on when the OS says so (Windows "Underline access keys").
    bool alt_held = false;
    bool keyboard_cues = false; // menus opened or driven from the keyboard
    bool show_access_keys() const;
    void set_access_key_cues(bool alt, bool cues); // repaints menus on change
    bool menu_open() const;

    // Tooltips: at most one is shown; one may wait for its hover delay.
    vx_widget *tooltip_shown = nullptr;
    vx_widget *tooltip_pending = nullptr;
    uint32_t tooltip_timer = 0;
    vx_widget *tooltip_of(vx_widget *w) const; // nearest TOOLTIP child of w or its ancestors
    void hover_tooltip(vx_widget *hovered);
    void show_tooltip(vx_widget *tip);
    void hide_tooltip();
    void cancel_tooltip_timer();

    // Desktop integration (desktop_ui.cpp).
    UiWindow *owner = nullptr;     // owned window: stays above it
    vx_widget *drop_highlight = nullptr; // outlined drop target
    vx_widget *os_drop_widget = nullptr; // target under an OS drag
    uint32_t os_drop_answer = 0;
    uint32_t native_drop_formats = 0; // vx_window_set_drop_target
    vx_widget *drag_press = nullptr;  // drag source under a held button
    vx_point drag_press_at{0.0f, 0.0f};
    void set_drop_highlight(vx_widget *w);
    void paint_drop_highlight(Painter &p);
    void update_drop_formats();
    bool handle_drag_event(const vx_event &ev); // VX_EVENT_DRAG_*, DROP, DRAG_FINISHED
    bool drag_mouse_move(vx_point p);           // true: consumed by a widget drag
    bool drag_mouse_button(const vx_event_mouse &m);
    bool drag_key(const vx_event_key &k);
    bool close_requested(); // docks pop-outs, runs on_close
    std::function<void()> on_close;  // built-in dialogs: the close button answers
    std::shared_ptr<void> attachment; // state that lives as long as the window
    int input_blocked = 0;            // a built-in dialog owned by it is open

    // Event handling.
    bool handle_event(const vx_event &ev);
    bool handle_key(const vx_event_key &key);
    bool route_key(const vx_event_key &key); // focus, overlays, hooks, shortcuts
    void handle_mouse_move(vx_point p);
    void handle_mouse_button(const vx_event_mouse &m);
    void handle_wheel(const vx_event_wheel &w);
    vx_widget *hit(vx_point p);

    // Layout, damage and painting.
    bool layout_dirty = true;
    vx_rect pending_damage{0.0f, 0.0f, 0.0f, 0.0f}; // logical, since the last flush
    vx_rect flushed_damage{0.0f, 0.0f, 0.0f, 0.0f}; // sent to the OS, not painted yet
    // A modal just opened: the next frame dims what is already on screen
    // instead of repainting every widget under it (only the parts that
    // changed are repainted, then the overlays are drawn over all of it).
    bool dim_pending = false;
    void request_dim();
    void request_layout();
    void damage(const vx_rect &r);
    void flush(); // layout if needed, then push damage to vexel-window
    void layout_now();
    void place(vx_widget *w, vx_point origin, const vx_rect &clip);
    void layout_overlay(vx_widget *w);
    void paint(const vx_irect &damage);
    void paint_widget(vx_widget *w, Painter &p);
    vx_ui_frame_stats stats{};
    uint64_t input_pending_ns = 0;
    double unpainted_layout_ms = 0.0;

    // Chrome presets.
    struct CaptionButton {
        vx_rect rect{};
        uint32_t region = VX_HIT_CLIENT;
        vx_a11y_node *a11y = nullptr;
    };
    CaptionButton caption[3]; // minimize, maximize, close
    int caption_hover = -1;
    float titlebar_height() const;
    vx_rect content_rect() const;
    void layout_chrome();
    void paint_chrome(Painter &p);
    uint32_t chrome_hit_test(vx_point p);
    vx_result set_chrome(uint32_t preset);
    TextBlock title_text;
    IconStrip icons;
    IconStrip small_icons;

    // Accessibility.
    std::unordered_map<vx_a11y_node_id, vx_widget *> node_owner;
    std::mutex a11y_mutex;
    std::vector<A11yAction> a11y_queue; // guarded by a11y_mutex
    void register_node(vx_widget *w, vx_a11y_node *n);
    void unregister_node(vx_a11y_node *n);
    void process_a11y_actions();
    void sync_a11y_focus();
    void update_a11y_window_bounds();
    bool a11y_dirty = false;
    void publish_a11y();
};

// ---- the application ---------------------------------------------------------

struct Timer {
    uint32_t id = 0;
    Clock::time_point due{};
    uint32_t interval_ms = 0;
    vx_app_task_fn fn = nullptr;
    void *userdata = nullptr;
};

struct Task {
    vx_app_task_fn fn = nullptr;
    void *userdata = nullptr;
};

struct App {
    std::string name;
    uint32_t chrome = VX_CHROME_NATIVE;
    std::string theme; // explicit theme, or empty for automatic
    uint32_t scheme = VX_COLOR_SCHEME_LIGHT;
    std::string font_family; // empty = per preset
    std::atomic<bool> quit_requested{false};
    std::atomic<int32_t> exit_code{0};

    vx_text_context *text = nullptr;
    std::map<FontKey, vx_font *> fonts;      // requested chain -> font (aliases allowed)
    std::map<FontKey, vx_font *> faces;      // resolved primary face -> font
    std::vector<vx_font *> owned_fonts;      // each font once
    vx_font *font(const std::string &family, float size, uint32_t weight);

    // Desktop integration (desktop_ui.cpp). Declared before `windows` so
    // they outlive the widgets that report to them while windows close.
    struct PopOut {
        vx_widget *widget = nullptr;   // the widget that moved
        UiWindow *window = nullptr;    // the pop-out window
        UiWindow *home_window = nullptr;
        vx_widget *home_parent = nullptr; // where it docks back
        size_t home_index = 0;
        vx_rect home_size{0.0f, 0.0f, 0.0f, 0.0f};
    };
    std::vector<PopOut> popouts;
    struct WidgetDrag {
        bool active = false;
        bool keyboard = false;
        bool os = false;              // handed to the OS (vx_window_start_drag)
        vx_widget *source = nullptr;
        UiWindow *source_window = nullptr;
        std::string text;
        bool has_text = false;
        std::vector<std::string> files;
        uint32_t actions = 0;
        uint32_t formats = 0;
        // Pointer drags: the target under the pointer and its answer.
        vx_widget *target = nullptr;
        uint32_t answer = 0;
        // Keyboard drags: accepting targets in focus order, and the current one.
        std::vector<vx_widget *> candidates;
        size_t current = 0;
    };
    WidgetDrag drag;
    std::shared_ptr<int> life = std::make_shared<int>(0); // expires with the app
    bool quit_on_last_window = true;
    bool loop_retained = false;
    std::vector<UiWindow *> closing_popouts; // destroyed after the event
    void widget_gone(vx_widget *w);
    void forget_in_drag(vx_widget *w);
    void window_gone(UiWindow *w);
    void end_drag(uint32_t action);
    void destroy_closed_popouts();

    std::vector<std::unique_ptr<vx_ui_window>> windows;
    std::vector<std::unique_ptr<vx_signal>> signals;

    std::mutex task_mutex;
    std::vector<Task> tasks; // guarded by task_mutex
    std::vector<Timer> timers;
    uint32_t next_timer_id = 1;
    std::vector<Shortcut> shortcuts;
    uint32_t next_shortcut_id = 1;

    int batch_depth = 0;
    std::vector<vx_signal *> batch_pending;
    int notify_depth = 0;

    // Idle trims (see vx_canvas_trim): one second after the last frame, and
    // after VEXEL_GPU_IDLE_RELEASE_SECONDS (default 10) so Direct2D can
    // release the GPU device.
    bool trim_pending = false;
    Clock::time_point trim_at{};
    bool long_trim_pending = false;
    bool first_frame_presented = false; // for the start-up trace
    Clock::time_point long_trim_at{};
    double gpu_release_after = 10.0;
    void frame_presented();
    void trim_soon();

    void run_tasks();
    void run_timers();
    void run_trims();
    void flush_windows();
    uint32_t next_wait_ms() const;
    void themes_changed();
    ~App();
};


// Signals (signal.cpp).
void signal_bind(vx_widget *w, uint32_t property, vx_signal *s);
void signal_unbind(vx_widget *w, uint32_t property);
void destroy_all_signals(App &app);

} // namespace vexel::ui

// The C handles are the C++ objects themselves.
struct vx_app : vexel::ui::App {};

struct vx_ui_window : vexel::ui::UiWindow {
    explicit vx_ui_window(vexel::ui::App &a) : UiWindow(a) {}
};

struct vx_signal {
    vexel::ui::App *app = nullptr;
    uint32_t kind = VX_SIGNAL_NUMBER;
    double number = 0.0;
    std::string text;
    struct Subscriber {
        uint32_t id = 0;
        vx_signal_fn fn = nullptr;
        void *userdata = nullptr;
    };
    std::vector<Subscriber> subscribers;
    uint32_t next_subscription = 1;
    struct Binding {
        vx_widget *widget = nullptr;
        uint32_t property = 0;
        uint32_t id = 0;
    };
    std::vector<Binding> bound;
    std::vector<vx_signal *> deps;       // computed: what it reads
    std::vector<vx_signal *> dependents; // computed signals that read it
    vx_signal_compute_fn compute = nullptr;
    void *compute_userdata = nullptr;
    bool batch_pending = false;
};
