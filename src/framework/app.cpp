// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-ui (Layer 2): application lifecycle and the framework loop.
//
// Layering rule: files under src/framework/ include ONLY public headers from
// include/vexel/. This is enforced by the `layering` test.
//
// vx_app_run() is a vx_wait_events() loop: between frames it blocks in the
// OS until input, damage, a posted task, a due timer or an idle trim. With
// nothing changing it makes no wakeups at all once the trims are done.

#include <ui_internal.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace vexel::ui {

namespace {

// Fixed storage: start-up marks allocate nothing and are not thread-safe
// (they all run on the UI thread before the first frame).
struct StartupTrace {
    struct Mark {
        const char *what;
        double ms;
    };
    static constexpr int kMax = 48;
    Mark marks[kMax] = {};
    int count = 0;
    int enabled = -1; // -1: not read yet
    bool reported = false;
};

StartupTrace &startup_trace() {
    static StartupTrace t;
    return t;
}

bool startup_trace_on() {
    StartupTrace &t = startup_trace();
    if (t.enabled < 0) {
        char *env = nullptr;
#if defined(_MSC_VER)
        size_t len = 0;
        if (_dupenv_s(&env, &len, "VEXEL_STARTUP_TRACE") != 0) {
            env = nullptr;
        }
#else
        env = std::getenv("VEXEL_STARTUP_TRACE");
#endif
        t.enabled = env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0 ? 1 : 0;
#if defined(_MSC_VER)
        std::free(env);
#endif
    }
    return t.enabled == 1;
}

void startup_report() {
    StartupTrace &t = startup_trace();
    if (t.reported || !startup_trace_on()) {
        return;
    }
    t.reported = true;
    std::fprintf(stderr, "startup trace (ms since the process was created):\n");
    double prev = 0.0;
    for (int i = 0; i < t.count; ++i) {
        const StartupTrace::Mark &m = t.marks[i];
        std::fprintf(stderr, "  %8.1f  +%6.1f  %s\n", m.ms, m.ms - prev, m.what);
        prev = m.ms;
    }
    std::fflush(stderr);
}

} // namespace

void startup_mark(const char *what) {
    StartupTrace &t = startup_trace();
    if (t.reported || !startup_trace_on() || t.count >= StartupTrace::kMax) {
        return;
    }
    t.marks[t.count++] = StartupTrace::Mark{what, vx_process_uptime_ms()};
}

vx_font *App::font(const std::string &family, float size, uint32_t weight) {
    FontKey key{family, size, weight};
    auto it = fonts.find(key);
    if (it != fonts.end()) {
        return it->second;
    }
    vx_font_desc d{};
    d.struct_size = sizeof(d);
    d.family = family.c_str();
    d.size = size;
    d.weight = weight;
    vx_font *f = nullptr;
    if (vx_font_create(text, &d, &f) != VX_OK) {
        // The chain had nothing usable: the generic family always resolves
        // when any font is installed.
        d.family = "sans-serif";
        if (vx_font_create(text, &d, &f) != VX_OK) {
            return nullptr;
        }
    }
    // Chains that resolve to the same face share one font, so switching
    // chrome presets reuses every shaped text layout when the installed
    // fonts make the presets look alike (e.g. Segoe UI on Windows).
    char face[128] = {0};
    vx_font_get_face_family(f, 0, face, sizeof(face));
    FontKey face_key{face, size, weight};
    try {
        if (face[0] != '\0') {
            if (auto same = faces.find(face_key); same != faces.end()) {
                vx_font_destroy(f);
                fonts.emplace(std::move(key), same->second);
                return same->second;
            }
        }
        owned_fonts.push_back(f);
        if (face[0] != '\0') {
            faces.emplace(std::move(face_key), f);
        }
        fonts.emplace(std::move(key), f);
    } catch (const std::bad_alloc &) {
        if (owned_fonts.empty() || owned_fonts.back() != f) {
            vx_font_destroy(f);
        }
        return nullptr;
    }
    return f;
}

void App::frame_presented() {
    if (!first_frame_presented) {
        first_frame_presented = true;
        startup_mark("first frame presented");
        startup_report();
    }
    const auto now = Clock::now();
    trim_pending = true;
    trim_at = now + std::chrono::seconds(1);
    if (gpu_release_after >= 0.0) {
        long_trim_pending = true;
        long_trim_at = now + std::chrono::duration_cast<Clock::duration>(
                                 std::chrono::duration<double>(gpu_release_after + 0.5));
    }
}

void App::trim_soon() {
    const auto at = Clock::now() + std::chrono::seconds(1);
    if (!trim_pending || at < trim_at) {
        trim_pending = true;
        trim_at = at;
    }
}

void App::run_tasks() {
    std::vector<Task> now;
    {
        std::lock_guard<std::mutex> lock(task_mutex);
        now.swap(tasks);
    }
    for (const Task &t : now) {
        t.fn(static_cast<vx_app *>(this), t.userdata);
    }
}

void App::run_timers() {
    const auto now = Clock::now();
    // Collect first: a timer may add or remove timers.
    std::vector<Timer> due;
    for (Timer &t : timers) {
        if (t.due <= now) {
            due.push_back(t);
            if (t.interval_ms > 0) {
                t.due = now + std::chrono::milliseconds(t.interval_ms);
            }
        }
    }
    timers.erase(std::remove_if(timers.begin(), timers.end(),
                                [now](const Timer &t) { return t.interval_ms == 0 && t.due <= now; }),
                 timers.end());
    for (const Timer &t : due) {
        t.fn(static_cast<vx_app *>(this), t.userdata);
    }
}

void App::run_trims() {
    const auto now = Clock::now();
    const bool short_due = trim_pending && now >= trim_at;
    const bool long_due = long_trim_pending && now >= long_trim_at;
    if (!short_due && !long_due) {
        return;
    }
    if (short_due) {
        trim_pending = false;
    }
    if (long_due) {
        long_trim_pending = false;
    }
    for (auto &w : windows) {
        if (w->canvas != nullptr) {
            vx_canvas_trim(w->canvas);
        }
    }
    vx_text_context_trim(text);
}

void App::flush_windows() {
    for (auto &w : windows) {
        if (!w->closed) {
            w->process_a11y_actions();
            w->flush();
        } else {
            // Outside event dispatch: the OS window can go now, so the loop
            // ends once every window is closed.
            w->release_native();
        }
    }
}

uint32_t App::next_wait_ms() const {
    const auto now = Clock::now();
    Clock::time_point next = Clock::time_point::max();
    for (const Timer &t : timers) {
        next = std::min(next, t.due);
    }
    if (trim_pending) {
        next = std::min(next, trim_at);
    }
    if (long_trim_pending) {
        next = std::min(next, long_trim_at);
    }
    if (next == Clock::time_point::max()) {
        return VX_WAIT_FOREVER;
    }
    if (next <= now) {
        return 0;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(next - now).count() + 1;
    return static_cast<uint32_t>(std::min<long long>(ms, 0x7FFFFFFF));
}

void App::themes_changed() {
    for (auto &w : windows) {
        w->refresh_theme();
        w->flush();
    }
}

App::~App() {
    drag = WidgetDrag{};
    popouts.clear();
    // Built-in dialogs still open are dismissed (file dialogs report
    // VX_ERROR_CANCELLED, message boxes what Escape answers): every dialog
    // callback runs exactly once. (Index loop: a callback may open windows.)
    for (size_t i = 0; i < windows.size(); ++i) {
        if (windows[i]->on_close) {
            const std::function<void()> fn = std::move(windows[i]->on_close);
            windows[i]->on_close = nullptr;
            fn();
        }
    }
    closing_popouts.clear();
    for (auto &w : windows) {
        w->closed = true;
    }
    windows.clear(); // widgets unbind from signals as they go
    destroy_all_signals(*this);
    fonts.clear();
    faces.clear();
    for (vx_font *f : owned_fonts) {
        vx_font_destroy(f);
    }
    owned_fonts.clear();
    if (loop_retained) {
        vx_loop_release();
        loop_retained = false;
    }
    if (text != nullptr) {
        vx_text_context_destroy(text);
        text = nullptr;
    }
}

} // namespace vexel::ui

using vexel::ui::App;

extern "C" {

vx_result vx_app_create(const vx_app_desc *desc, vx_app **out_app) {
    if (out_app == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    *out_app = nullptr;
    if (desc == nullptr || desc->struct_size < sizeof(vx_app_desc) || desc->chrome > VX_CHROME_LINUX) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vexel::ui::startup_mark("vx_app_create");
    // The GPU device (30-40 ms on Windows) is made on a thread while the
    // first window is created and shown; that window's canvas adopts it.
    vx_render_prewarm(VX_RENDER_BACKEND_AUTO);
    vexel::ui::register_builtin_themes();
    std::unique_ptr<vx_app> app(new (std::nothrow) vx_app());
    if (!app) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    try {
        app->name = desc->name != nullptr ? desc->name : "";
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    app->chrome = desc->chrome;
    if (desc->theme != nullptr && desc->theme[0] != '\0') {
        if (const vx_result r = vx_app_set_theme(app.get(), desc->theme); VX_FAILED(r)) {
            return r;
        }
    }
    if (const vx_result r = vx_text_context_create(&app->text); VX_FAILED(r)) {
        return r;
    }
    vexel::ui::startup_mark("  text context created");
    char *env = nullptr;
#if defined(_MSC_VER)
    size_t len = 0;
    if (_dupenv_s(&env, &len, "VEXEL_GPU_IDLE_RELEASE_SECONDS") != 0) {
        env = nullptr;
    }
#else
    env = std::getenv("VEXEL_GPU_IDLE_RELEASE_SECONDS");
#endif
    if (env != nullptr) {
        if (std::strcmp(env, "off") == 0) {
            app->gpu_release_after = -1.0;
        } else {
            const double v = std::strtod(env, nullptr);
            if (v >= 0.0 && std::isfinite(v)) {
                app->gpu_release_after = v;
            }
        }
#if defined(_MSC_VER)
        std::free(env);
#endif
    }
    vexel::ui::startup_mark("vx_app_create done");
    *out_app = app.release(); // ownership passes to the caller
    return VX_OK;
}

void vx_app_destroy(vx_app *app) { std::unique_ptr<vx_app> owner(app); }

int32_t vx_app_run(vx_app *app) {
    if (app == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vexel::ui::startup_mark("vx_app_run");
    while (!app->quit_requested.load(std::memory_order_acquire)) {
        app->run_tasks();
        app->run_timers();
        app->run_trims();
        app->flush_windows();
        app->destroy_closed_popouts();
        if (app->quit_requested.load(std::memory_order_acquire)) {
            break;
        }
        // Blocks until input, damage, a wake (task, quit, a11y request) or
        // the next timer/trim; dispatches events into the windows.
        if (!vx_wait_events(app->next_wait_ms())) {
            break; // all windows closed
        }
    }
    app->quit_requested.store(false, std::memory_order_release);
    return app->exit_code.exchange(0, std::memory_order_acq_rel);
}

void vx_app_quit(vx_app *app, int32_t exit_code) {
    if (app == nullptr) {
        return;
    }
    app->exit_code.store(exit_code, std::memory_order_release);
    app->quit_requested.store(true, std::memory_order_release);
    vx_wake_event_loop();
}

vx_result vx_app_set_theme(vx_app *app, const char *theme_name) {
    if (app == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vexel::ui::register_builtin_themes();
    if (theme_name == nullptr || theme_name[0] == '\0') {
        app->theme.clear();
    } else {
        vx_theme_id id = 0;
        if (const vx_result r = vx_find_theme(theme_name, &id); VX_FAILED(r)) {
            return r;
        }
        try {
            app->theme = theme_name;
        } catch (const std::bad_alloc &) {
            return VX_ERROR_OUT_OF_MEMORY;
        }
    }
    app->themes_changed();
    return VX_OK;
}

const char *vx_app_get_theme(const vx_app *app) { return app != nullptr ? app->theme.c_str() : ""; }

vx_result vx_app_set_color_scheme(vx_app *app, uint32_t scheme) {
    if (app == nullptr || scheme > VX_COLOR_SCHEME_DARK) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (app->scheme != scheme) {
        app->scheme = scheme;
        app->themes_changed();
    }
    return VX_OK;
}

uint32_t vx_app_get_color_scheme(const vx_app *app) {
    return app != nullptr ? app->scheme : static_cast<uint32_t>(VX_COLOR_SCHEME_LIGHT);
}

vx_text_context *vx_app_text_context(vx_app *app) { return app != nullptr ? app->text : nullptr; }

vx_result vx_app_set_font_family(vx_app *app, const char *family_chain) {
    if (app == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        app->font_family = vexel::ui::utf8_copy(family_chain);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    app->themes_changed();
    return VX_OK;
}

vx_result vx_app_post(vx_app *app, vx_app_task_fn task, void *userdata) {
    if (app == nullptr || task == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        std::lock_guard<std::mutex> lock(app->task_mutex);
        app->tasks.push_back(vexel::ui::Task{task, userdata});
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    vx_wake_event_loop();
    return VX_OK;
}

vx_result vx_app_add_timer(vx_app *app, uint32_t delay_ms, uint32_t interval_ms, vx_app_task_fn task,
                           void *userdata, uint32_t *out_timer_id) {
    if (app == nullptr || task == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        vexel::ui::Timer t;
        t.id = app->next_timer_id++;
        t.due = vexel::ui::Clock::now() + std::chrono::milliseconds(delay_ms);
        t.interval_ms = interval_ms;
        t.fn = task;
        t.userdata = userdata;
        app->timers.push_back(t);
        if (out_timer_id != nullptr) {
            *out_timer_id = t.id;
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

vx_result vx_app_remove_timer(vx_app *app, uint32_t timer_id) {
    if (app == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    auto it = std::find_if(app->timers.begin(), app->timers.end(),
                           [timer_id](const vexel::ui::Timer &t) { return t.id == timer_id; });
    if (it == app->timers.end()) {
        return VX_ERROR_NOT_FOUND;
    }
    app->timers.erase(it);
    return VX_OK;
}

vx_result vx_app_add_shortcut(vx_app *app, uint32_t key, uint32_t modifiers, vx_shortcut_fn callback, void *userdata,
                              uint32_t *out_shortcut_id) {
    if (app == nullptr || callback == nullptr || key == VX_KEY_UNKNOWN) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        const uint32_t id = app->next_shortcut_id++;
        app->shortcuts.push_back(vexel::ui::Shortcut{id, key, modifiers, callback, userdata});
        if (out_shortcut_id != nullptr) {
            *out_shortcut_id = id;
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

vx_result vx_app_remove_shortcut(vx_app *app, uint32_t shortcut_id) {
    if (app == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    auto it = std::find_if(app->shortcuts.begin(), app->shortcuts.end(),
                           [shortcut_id](const vexel::ui::Shortcut &s) { return s.id == shortcut_id; });
    if (it == app->shortcuts.end()) {
        return VX_ERROR_NOT_FOUND;
    }
    app->shortcuts.erase(it);
    return VX_OK;
}

} // extern "C"
