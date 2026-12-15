// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-window Win32 backend.
//
// Borderless windows keep WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX |
// WS_MAXIMIZEBOX so the shell still treats them as normal top-level windows:
// Aero Snap (drag to edges, Win+arrows, snap layouts on the maximize button),
// minimize/maximize animations and the system menu all keep working.
// WM_NCCALCSIZE returning 0 removes the visible frame so the whole window is
// client area, and WM_NCHITTEST maps the app's hit regions (drag regions,
// 8 resize edges, caption buttons) back to HT* codes.
//
// DWM: DWMWA_WINDOW_CORNER_PREFERENCE gives Windows 11 rounded corners;
// DwmExtendFrameIntoClientArea with a 1px bottom margin keeps the DWM drop
// shadow on a frameless window (not the top: it hides snap layouts); transparent windows extend the frame over the whole
// client and request an acrylic system backdrop (Windows 11 22H2+). On
// Windows 10 the unsupported attributes are ignored (square corners).
//
// DPI: each window runs with per-monitor v2 awareness (set on the creating
// thread only). WM_DPICHANGED applies the suggested rect, updates the
// physical/logical scale and repaints, so hit regions stay accurate when the
// window moves between 100% and 150% monitors.

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <imm.h>

#include "window_impl.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>

namespace vexel::window {
namespace {

// Defined locally so older SDK / MinGW headers still build.
constexpr DWORD kDwmaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmaWindowCornerPreference = 33;
constexpr DWORD kDwmaSystemBackdropType = 38;
constexpr int kDwmCornerDoNotRound = 1;
constexpr int kDwmCornerRound = 2;
constexpr int kDwmBackdropTransientWindow = 3; // acrylic

// Switches the calling thread to per-monitor v2 DPI awareness for its
// lifetime. Window creation and sizing outside the window procedure must
// run under it, or Windows virtualizes the coordinates.
class PerMonitorDpiScope {
  public:
    PerMonitorDpiScope()
        : previous_(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~PerMonitorDpiScope() {
        if (previous_ != nullptr) {
            SetThreadDpiAwarenessContext(previous_);
        }
    }
    PerMonitorDpiScope(const PerMonitorDpiScope &) = delete;
    PerMonitorDpiScope &operator=(const PerMonitorDpiScope &) = delete;

  private:
    DPI_AWARENESS_CONTEXT previous_;
};

constexpr wchar_t kClassName[] = L"VexelUIWindow";
constexpr int kMinLogicalWidth = 160;
constexpr int kMinLogicalHeight = 100;

std::wstring widen(const std::string &utf8) {
    if (utf8.empty()) {
        return std::wstring();
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                      nullptr, 0);
    if (n <= 0) {
        return std::wstring();
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

uint32_t current_modifiers() {
    uint32_t m = 0;
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        m |= VX_MOD_SHIFT;
    }
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
        m |= VX_MOD_CTRL;
    }
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
        m |= VX_MOD_ALT;
    }
    if (((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0) {
        m |= VX_MOD_SUPER;
    }
    return m;
}

LRESULT to_ht(uint32_t region) {
    switch (region) {
    case VX_HIT_CAPTION: return HTCAPTION;
    case VX_HIT_LEFT: return HTLEFT;
    case VX_HIT_RIGHT: return HTRIGHT;
    case VX_HIT_TOP: return HTTOP;
    case VX_HIT_BOTTOM: return HTBOTTOM;
    case VX_HIT_TOP_LEFT: return HTTOPLEFT;
    case VX_HIT_TOP_RIGHT: return HTTOPRIGHT;
    case VX_HIT_BOTTOM_LEFT: return HTBOTTOMLEFT;
    case VX_HIT_BOTTOM_RIGHT: return HTBOTTOMRIGHT;
    case VX_HIT_MINIMIZE: return HTMINBUTTON;
    case VX_HIT_MAXIMIZE: return HTMAXBUTTON;
    case VX_HIT_CLOSE: return HTCLOSE;
    default: return HTCLIENT;
    }
}

bool is_caption_button(WPARAM ht) { return ht == HTMINBUTTON || ht == HTMAXBUTTON || ht == HTCLOSE; }

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

class Win32Window final : public NativeWindow {
  public:
    explicit Win32Window(vx_window *w) : window_(w) {}

    ~Win32Window() override {
        if (hwnd_ != nullptr) {
            if (drop_registered_) {
                win32_set_drop_target(hwnd_, window_, false);
            }
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
        }
    }

    vx_result create(const vx_window_desc &desc) {
        borderless_ = (window_->flags & VX_WINDOW_BORDERLESS) != 0U;
        const bool resizable = (window_->flags & VX_WINDOW_RESIZABLE) != 0U;
        style_ = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
        if (borderless_ && (window_->flags & VX_WINDOW_TRANSPARENT) != 0U) {
            // A transparent window extends the DWM frame over the whole
            // client ("sheet of glass"), and DWM then draws the classic
            // minimize/maximize/close glyphs wherever the app's pixels are
            // translucent. Without WS_SYSMENU DWM draws no caption buttons;
            // the window menu (Alt+Space, right-click on the title bar) and
            // Alt+F4 are handled below instead.
            style_ &= ~static_cast<DWORD>(WS_SYSMENU);
        }
        if (resizable) {
            style_ |= WS_THICKFRAME | WS_MAXIMIZEBOX;
        }
        DWORD ex_style = WS_EX_APPWINDOW;
        if ((window_->flags & VX_WINDOW_TRANSPARENT) != 0U) {
            // DirectComposition draws the content either way. The system
            // backdrop (build 22621+) works without a redirection bitmap and
            // saves its memory; the accent-policy blur of older builds only
            // shows through where the redirection bitmap is transparent, so
            // keep it there (measured on Windows 11 22000 and Server 2022 by
            // the backdrop matrix in tests/native/test_chrome_win32.cpp).
            // VEXEL_WIN32_REDIRECTION=1/0 overrides, for diagnostics.
            const std::string force = get_env("VEXEL_WIN32_REDIRECTION");
            keep_redirection_ = force == "1" || (force != "0" && windows_build() < 22621);
            if (!keep_redirection_) {
                ex_style |= WS_EX_NOREDIRECTIONBITMAP;
            }
        }

        // Per-monitor v2 for the whole setup, restored on return. Every
        // call below must run in this context: from a DPI-unaware thread,
        // SetWindowPos and GetClientRect are virtualized (scaled by the
        // monitor DPI), which created windows 1.25x too large at 125%.
        // Messages dispatched to the window later run in its own context.
        const PerMonitorDpiScope dpi_scope;

        const std::wstring title = widen(window_->title);
        hwnd_ = CreateWindowExW(ex_style, kClassName, title.c_str(), style_, CW_USEDEFAULT,
                                CW_USEDEFAULT, desc.width, desc.height, nullptr, nullptr,
                                GetModuleHandleW(nullptr), this);
        if (hwnd_ == nullptr) {
            return VX_ERROR_PLATFORM;
        }

        // Size the window for the monitor it landed on.
        const UINT dpi = GetDpiForWindow(hwnd_);
        const float scale = static_cast<float>(dpi) / 96.0f;
        RECT rect{0, 0, to_physical(desc.width, scale), to_physical(desc.height, scale)};
        if (!borderless_) {
            AdjustWindowRectExForDpi(&rect, style_, FALSE, ex_style, dpi);
        }
        apply_dwm_attributes();
        if (window_->owner != nullptr) {
            apply_owner();
        }
        // Composing input methods stay off until an editable field enables
        // text input (vx_window_set_text_input_enabled). WM_CHAR still flows.
        ImmAssociateContextEx(hwnd_, nullptr, 0);
        window_->dpi_scale = scale; // before WM_SIZE converts to logical
        SetWindowPos(hwnd_, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        RECT client{};
        GetClientRect(hwnd_, &client);
        window_->pixel_width = std::max<int32_t>(1, client.right - client.left);
        window_->pixel_height = std::max<int32_t>(1, client.bottom - client.top);
        window_->width = to_logical(window_->pixel_width, scale);
        window_->height = to_logical(window_->pixel_height, scale);

        if ((window_->flags & VX_WINDOW_HIDDEN) == 0U) {
            ShowWindow(hwnd_, SW_SHOWNORMAL);
            UpdateWindow(hwnd_);
        }
        return VX_OK;
    }

    void set_text_input(bool enabled, const vx_rect &caret) override {
        if (enabled != ime_enabled_) {
            ime_enabled_ = enabled;
            if (enabled) {
                ImmAssociateContextEx(hwnd_, nullptr, IACE_DEFAULT);
            } else {
                // End any composition before detaching the context.
                if (HIMC imc = ImmGetContext(hwnd_); imc != nullptr) {
                    ImmNotifyIME(imc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
                    ImmReleaseContext(hwnd_, imc);
                }
                ImmAssociateContextEx(hwnd_, nullptr, 0);
            }
        }
        caret_ = caret;
        if (enabled) {
            place_ime_windows();
        }
    }

    void set_title(const std::string &title) override {
        SetWindowTextW(hwnd_, widen(title).c_str());
    }

    void apply_chrome() override {
        const bool borderless =
            window_->chrome != VX_CHROME_NATIVE || (window_->flags & VX_WINDOW_BORDERLESS) != 0U;
        if (borderless != borderless_) {
            borderless_ = borderless;
            if (borderless) {
                window_->flags |= VX_WINDOW_BORDERLESS;
            } else {
                window_->flags &= ~static_cast<uint32_t>(VX_WINDOW_BORDERLESS);
            }
        }
        apply_dwm_attributes();
        const PerMonitorDpiScope dpi_scope;
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    // An owned window stays above its owner, minimizes with it and has no
    // taskbar button of its own (GWLP_HWNDPARENT sets the owner of a
    // top-level window; it is not a child window).
    void apply_owner() override {
        HWND owner = nullptr;
        if (window_->owner != nullptr && window_->owner->native) {
            owner = static_cast<Win32Window *>(window_->owner->native.get())->hwnd_;
        }
        SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
        LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
        ex = owner != nullptr ? (ex & ~static_cast<LONG_PTR>(WS_EX_APPWINDOW)) : (ex | WS_EX_APPWINDOW);
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    vx_result set_drop_target(uint32_t formats) override {
        const bool want = formats != 0U;
        if (want == drop_registered_) {
            return VX_OK;
        }
        const vx_result r = win32_set_drop_target(hwnd_, window_, want);
        if (r == VX_OK) {
            drop_registered_ = want;
        }
        return r;
    }

    vx_result start_drag(const DragPayload &payload, uint32_t actions) override {
        uint32_t action = VX_DRAG_ACTION_NONE;
        const vx_result r = win32_do_drag(payload, actions, action);
        if (r != VX_OK) {
            return r;
        }
        // OLE swallowed the button release: end the press for the app.
        if (buttons_down_ > 0) {
            buttons_down_ = 0;
            ReleaseCapture();
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd_, &pt);
            post_button(client_logical(pt), VX_MOUSE_LEFT, false, 0U);
        }
        finish_self_drag(action);
        return VX_OK;
    }

    void cancel_drag() override { win32_cancel_drag(); }

    void show() override { ShowWindow(hwnd_, SW_SHOW); }
    void minimize() override { ShowWindow(hwnd_, SW_MINIMIZE); }
    void maximize() override { ShowWindow(hwnd_, SW_MAXIMIZE); }
    void restore() override { ShowWindow(hwnd_, SW_RESTORE); }

    void describe_surface(vx_surface_desc &surface) const override {
        surface.kind = VX_SURFACE_WIN32;
        surface.native_display = nullptr;
        surface.native_window = hwnd_;
    }

    float default_resize_border() const override {
        const UINT dpi = GetDpiForWindow(hwnd_);
        const int px = GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) +
                       GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        return static_cast<float>(px) * 96.0f / static_cast<float>(dpi);
    }

    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    bool has_blur_backdrop() const override { return backdrop_ != Backdrop::None && transparency_effects_on(); }
    bool access_keys_always_underlined() const override {
        BOOL cues = FALSE;
        return SystemParametersInfoW(SPI_GETKEYBOARDCUES, 0, &cues, 0) != FALSE && cues != FALSE;
    }
    std::string backdrop_description() const override {
        if (backdrop_ != Backdrop::None && !transparency_effects_on()) {
            return "none (Transparency effects are off in Settings > Personalization > Colors)";
        }
        return backdrop_description_;
    }

    HWND hwnd_ = nullptr;

  private:
    // Settings > Personalization > Colors > Transparency effects. Without
    // it DWM draws a solid color instead of the acrylic blur.
    static bool transparency_effects_on() {
        DWORD value = 1;
        DWORD size = sizeof(value);
        const LSTATUS status =
            RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                         L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &value, &size);
        return status != ERROR_SUCCESS || value != 0;
    }

    enum class Backdrop { None, SystemAcrylic, AccentAcrylic, AccentBlur, Mica };
    static constexpr int kAccentBlurBehind = 3;
    static constexpr int kAccentAcrylic = 4;
    Backdrop backdrop_ = Backdrop::None;
    bool keep_redirection_ = false;
    DWORD build_ = 0;
    std::string backdrop_description_ = "none (opaque window)";

    // The real Windows build. GetVersionEx reports what the manifest claims
    // to support, so ask ntdll directly.
    static DWORD windows_build() {
        using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        auto fn = ntdll != nullptr
                      ? reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlGetVersion")))
                      : nullptr;
        OSVERSIONINFOW info{};
        info.dwOSVersionInfoSize = sizeof(info);
        return fn != nullptr && fn(&info) == 0 ? info.dwBuildNumber : 0;
    }

    // Undocumented but stable since Windows 10 1803: the acrylic blur used
    // before the documented system backdrop existed (Windows 11 build 22000
    // and Windows 10). Loaded at run time; absent means no fallback.
    bool apply_accent(int state) {
        struct AccentPolicy {
            int state;
            int flags;
            DWORD gradient_color; // AABBGGRR tint; the app draws its own
            int animation_id;
        };
        struct CompositionData {
            int attribute;
            void *data;
            SIZE_T size;
        };
        using SetWcaFn = BOOL(WINAPI *)(HWND, CompositionData *);
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        auto fn = user32 != nullptr ? reinterpret_cast<SetWcaFn>(reinterpret_cast<void *>(
                                          GetProcAddress(user32, "SetWindowCompositionAttribute")))
                                    : nullptr;
        if (fn == nullptr) {
            return false;
        }
        AccentPolicy accent{state, 2, 0x01FFFFFFu, 0};
        CompositionData data{19 /* WCA_ACCENT_POLICY */, &accent, sizeof(accent)};
        return fn(hwnd_, &data) != FALSE;
    }

    // Backdrop tiers for VX_WINDOW_TRANSPARENT, best first:
    //   build 22621+ (Windows 11 22H2): documented system backdrop (acrylic)
    //   build 17134+ (Windows 10 1803, Windows 11 21H2): accent acrylic
    //   anything else, or a refused call: none; the app draws a dense tint.
    // Accent blur-behind (Windows 10 before 1803) showed black instead of a
    // blur in the backdrop matrix, so it is only used when forced. Accent
    // acrylic can lag behind the window while dragging on Windows 10; a
    // plain-blur switch during moves was dropped for the same reason.

    void apply_dwm_attributes() {
        const bool transparent = (window_->flags & VX_WINDOW_TRANSPARENT) != 0U;
        const int corner = (window_->flags & VX_WINDOW_ROUNDED) != 0U ? kDwmCornerRound
                                                                      : kDwmCornerDoNotRound;
        DwmSetWindowAttribute(hwnd_, kDwmaWindowCornerPreference, &corner, sizeof(corner));
        MARGINS margins{0, 0, 0, 0};
        if (borderless_ && (window_->flags & VX_WINDOW_SHADOW) != 0U) {
            // Keeps the DWM shadow without a frame. Bottom edge only: a frame
            // extended along the top (where the caption buttons are) stops
            // Windows 11 from showing the snap layouts flyout over the
            // HTMAXBUTTON button (measured on build 22000 by
            // native.gallery.win32 step 2b).
            margins = MARGINS{0, 0, 0, 1};
        }
        backdrop_ = Backdrop::None;
        if (transparent) {
            build_ = windows_build();
            const BOOL dark = FALSE;
            DwmSetWindowAttribute(hwnd_, kDwmaUseImmersiveDarkMode, &dark, sizeof(dark));
            // VEXEL_BACKDROP forces one tier (diagnostics): system,
            // accent-acrylic, accent-blur, mica or none.
            const std::string force = get_env("VEXEL_BACKDROP");
            const bool any = force.empty() || force == "auto";
            HRESULT hr = E_NOTIMPL;
            if (force == "mica" && build_ >= 22000) {
                // Mica: the blurred wallpaper (not the windows behind).
                const BOOL on = TRUE;
                hr = build_ >= 22621
                         ? [&] {
                               const int mica = 2; // DWMSBT_MAINWINDOW
                               return DwmSetWindowAttribute(hwnd_, kDwmaSystemBackdropType, &mica, sizeof(mica));
                           }()
                         : DwmSetWindowAttribute(hwnd_, 1029 /* DWMWA_MICA_EFFECT, build 22000 */, &on, sizeof(on));
                if (SUCCEEDED(hr)) {
                    backdrop_ = Backdrop::Mica;
                    margins = MARGINS{-1, -1, -1, -1};
                }
            }
            if ((any || force == "system") && backdrop_ == Backdrop::None && build_ >= 22621) {
                const int backdrop = kDwmBackdropTransientWindow;
                hr = DwmSetWindowAttribute(hwnd_, kDwmaSystemBackdropType, &backdrop, sizeof(backdrop));
                if (SUCCEEDED(hr)) {
                    backdrop_ = Backdrop::SystemAcrylic;
                    margins = MARGINS{-1, -1, -1, -1}; // the backdrop fills the extended frame
                }
            }
            // The accent tiers keep a small frame: an extended frame would
            // paint a solid color over the blur. Which accent state shows
            // through depends on the build (backdrop matrix runs):
            //   10240..17133  blur-behind (acrylic does not exist yet)
            //   17134..21999  acrylic (blur-behind reads black on 20348)
            //   22000..22620  blur-behind (acrylic reads solid grey on 22000)
            const bool blur_build = (build_ >= 10240 && build_ < 17134) || (build_ >= 22000 && build_ < 22621);
            const bool acrylic_build = build_ >= 17134 && build_ < 22000;
            if (((any && blur_build) || force == "accent-blur") && backdrop_ == Backdrop::None &&
                build_ >= 10240 && apply_accent(kAccentBlurBehind)) {
                backdrop_ = Backdrop::AccentBlur;
            }
            if (((any && acrylic_build) || force == "accent-acrylic") && backdrop_ == Backdrop::None &&
                build_ >= 17134 && apply_accent(kAccentAcrylic)) {
                backdrop_ = Backdrop::AccentAcrylic;
            }
            // Last resort when the preferred state was refused.
            if (any && backdrop_ == Backdrop::None && build_ >= 17134 && apply_accent(kAccentAcrylic)) {
                backdrop_ = Backdrop::AccentAcrylic;
            }
            char text[160];
            switch (backdrop_) {
            case Backdrop::SystemAcrylic:
                std::snprintf(text, sizeof(text), "acrylic (system backdrop, Windows build %lu)",
                              static_cast<unsigned long>(build_));
                break;
            case Backdrop::AccentAcrylic:
                std::snprintf(text, sizeof(text), "acrylic (accent policy, Windows build %lu%s)",
                              static_cast<unsigned long>(build_),
                              build_ < 22000 ? "; may lag behind the window while dragging" : "");
                break;
            case Backdrop::AccentBlur:
                std::snprintf(text, sizeof(text), "blur (accent policy, Windows build %lu)",
                              static_cast<unsigned long>(build_));
                break;
            case Backdrop::Mica:
                std::snprintf(text, sizeof(text), "mica (wallpaper blur, Windows build %lu)",
                              static_cast<unsigned long>(build_));
                break;
            case Backdrop::None:
                std::snprintf(text, sizeof(text), "none (no blur API accepted, Windows build %lu, last error 0x%08lX)",
                              static_cast<unsigned long>(build_), static_cast<unsigned long>(hr));
                break;
            }
            backdrop_description_ = text;
            if (!any) {
                backdrop_description_ += " [forced by VEXEL_BACKDROP=" + force + "]";
            }
            if (keep_redirection_) {
                backdrop_description_ += ", with redirection bitmap";
            }
        }
        DwmExtendFrameIntoClientArea(hwnd_, &margins);
    }

    vx_point client_logical(POINT pt) const {
        const float s = window_->dpi_scale;
        return vx_point{static_cast<float>(pt.x) / s, static_cast<float>(pt.y) / s};
    }

    vx_point screen_to_logical(LPARAM lp) const {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd_, &pt);
        return client_logical(pt);
    }

    void post_mouse_move(vx_point p) {
        vx_event ev = make_event(window_, VX_EVENT_MOUSE_MOVE);
        ev.data.mouse.position = p;
        ev.data.mouse.modifiers = current_modifiers();
        post_event(window_, ev);
    }

    void post_button(vx_point p, uint32_t button, bool pressed, uint32_t clicks) {
        vx_event ev = make_event(window_, VX_EVENT_MOUSE_BUTTON);
        ev.data.mouse.position = p;
        ev.data.mouse.button = button;
        ev.data.mouse.pressed = pressed;
        ev.data.mouse.clicks = clicks;
        ev.data.mouse.modifiers = current_modifiers();
        post_event(window_, ev);
    }

    void post_leave() { post_event(window_, make_event(window_, VX_EVENT_MOUSE_LEAVE)); }

    void track_leave(bool nonclient) {
        bool &tracking = nonclient ? tracking_nc_leave_ : tracking_leave_;
        if (tracking) {
            return;
        }
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE | (nonclient ? TME_NONCLIENT : 0U);
        tme.hwndTrack = hwnd_;
        tracking = TrackMouseEvent(&tme) != FALSE;
    }

    void after_state_change() {
        if (in_size_move_) {
            dispatch_now();
        }
    }

    LRESULT on_button(UINT msg, LPARAM lp) {
        uint32_t button = VX_MOUSE_LEFT;
        bool pressed = true;
        uint32_t clicks = 1;
        switch (msg) {
        case WM_LBUTTONDBLCLK: clicks = 2; [[fallthrough]];
        case WM_LBUTTONDOWN: button = VX_MOUSE_LEFT; break;
        case WM_LBUTTONUP: button = VX_MOUSE_LEFT; pressed = false; break;
        case WM_RBUTTONDBLCLK: clicks = 2; [[fallthrough]];
        case WM_RBUTTONDOWN: button = VX_MOUSE_RIGHT; break;
        case WM_RBUTTONUP: button = VX_MOUSE_RIGHT; pressed = false; break;
        case WM_MBUTTONDBLCLK: clicks = 2; [[fallthrough]];
        case WM_MBUTTONDOWN: button = VX_MOUSE_MIDDLE; break;
        case WM_MBUTTONUP: button = VX_MOUSE_MIDDLE; pressed = false; break;
        default: break;
        }
        if (pressed) {
            if (buttons_down_++ == 0) {
                SetCapture(hwnd_);
            }
        } else if (buttons_down_ > 0 && --buttons_down_ == 0) {
            ReleaseCapture();
        }
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        post_button(client_logical(pt), button, pressed, pressed ? clicks : 0U);
        return 0;
    }

    // Candidate and composition windows next to the caret (physical pixels).
    void place_ime_windows() {
        HIMC imc = ImmGetContext(hwnd_);
        if (imc == nullptr) {
            return;
        }
        const float s = window_->dpi_scale;
        const LONG x = static_cast<LONG>(std::lround(caret_.x * s));
        const LONG y = static_cast<LONG>(std::lround(caret_.y * s));
        const LONG h = static_cast<LONG>(std::lround(std::max(caret_.height, 1.0f) * s));
        const LONG w = static_cast<LONG>(std::lround(std::max(caret_.width, 1.0f) * s));
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = POINT{x, y};
        ImmSetCompositionWindow(imc, &cf);
        CANDIDATEFORM cand{};
        cand.dwIndex = 0;
        cand.dwStyle = CFS_EXCLUDE; // below the caret, never covering it
        cand.ptCurrentPos = POINT{x, y + h};
        cand.rcArea = RECT{x, y, x + w, y + h};
        ImmSetCandidateWindow(imc, &cand);
        ImmReleaseContext(hwnd_, imc);
    }

    static std::string ime_string(HIMC imc, DWORD kind) {
        const LONG bytes = ImmGetCompositionStringW(imc, kind, nullptr, 0);
        if (bytes <= 0) {
            return std::string();
        }
        std::u16string text(static_cast<size_t>(bytes) / sizeof(char16_t), u'\0');
        ImmGetCompositionStringW(imc, kind, text.data(), static_cast<DWORD>(bytes));
        return utf16_to_utf8(text.data(), text.size());
    }

    LRESULT on_ime_composition(WPARAM wp, LPARAM lp) {
        HIMC imc = ImmGetContext(hwnd_);
        if (imc == nullptr) {
            return DefWindowProcW(hwnd_, WM_IME_COMPOSITION, wp, lp);
        }
        if ((lp & GCS_RESULTSTR) != 0) {
            const std::string result = ime_string(imc, GCS_RESULTSTR);
            post_composition(window_, std::string(), -1);
            post_text(window_, result.data(), result.size());
        }
        if ((lp & GCS_COMPSTR) != 0) {
            const LONG bytes = ImmGetCompositionStringW(imc, GCS_COMPSTR, nullptr, 0);
            std::u16string text(bytes > 0 ? static_cast<size_t>(bytes) / sizeof(char16_t) : 0U, u'\0');
            if (bytes > 0) {
                ImmGetCompositionStringW(imc, GCS_COMPSTR, text.data(), static_cast<DWORD>(bytes));
            }
            int32_t cursor = -1;
            if ((lp & CS_NOMOVECARET) == 0) {
                const LONG units = ImmGetCompositionStringW(imc, GCS_CURSORPOS, nullptr, 0);
                const size_t prefix = units >= 0 ? std::min(static_cast<size_t>(units), text.size()) : 0U;
                cursor = static_cast<int32_t>(utf16_to_utf8(text.data(), prefix).size());
            }
            post_composition(window_, utf16_to_utf8(text.data(), text.size()), cursor);
        } else if ((lp & GCS_RESULTSTR) == 0) {
            post_composition(window_, std::string(), -1); // cancelled
        }
        ImmReleaseContext(hwnd_, imc);
        place_ime_windows();
        return 0; // handled: no WM_IME_CHAR copies of the result
    }

    LRESULT on_char(WPARAM wp) {
        const auto unit = static_cast<char16_t>(wp);
        if (unit >= 0xD800U && unit <= 0xDBFFU) {
            high_surrogate_ = unit; // wait for the low half
            return 0;
        }
        char16_t buffer[2] = {unit, 0};
        size_t count = 1;
        if (unit >= 0xDC00U && unit <= 0xDFFFU && high_surrogate_ != 0) {
            buffer[0] = high_surrogate_;
            buffer[1] = unit;
            count = 2;
        }
        high_surrogate_ = 0;
        const std::string text = utf16_to_utf8(buffer, count);
        post_text(window_, text.data(), text.size());
        return 0;
    }

    LRESULT on_key(UINT msg, WPARAM wp, LPARAM lp) {
        const bool pressed = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        const auto scancode = static_cast<uint32_t>((static_cast<uint64_t>(lp) >> 16U) & 0xFFU);
        const bool extended = (static_cast<uint64_t>(lp) & (1ULL << 24U)) != 0U;
        vx_event ev = make_event(window_, VX_EVENT_KEY);
        ev.data.key.keycode = key_from_win32(scancode, extended, static_cast<uint32_t>(wp));
        ev.data.key.scancode = scancode | (extended ? 0xE000U : 0U);
        ev.data.key.pressed = pressed;
        ev.data.key.repeat = pressed && (static_cast<uint64_t>(lp) & (1ULL << 30U)) != 0U;
        ev.data.key.modifiers = current_modifiers();
        post_event(window_, ev);
        if (msg == WM_SYSKEYDOWN && wp == VK_F4 && !has_sysmenu_style()) {
            post_close_request(window_); // Alt+F4 without a system menu
            return 0;
        }
        if (wp == VK_F10) {
            // F10 and Shift+F10 arrive as system keys, and DefWindowProc
            // would answer the release with SC_KEYMENU: a modal menu-bar
            // loop (this window has no menu bar) that holds the thread
            // until Escape, so the app's own Shift+F10 context menu only
            // appeared after it. F10 belongs to the app.
            return 0;
        }
        if (msg == WM_SYSKEYUP && (wp == VK_MENU || wp == VK_LMENU || wp == VK_RMENU)) {
            // Alt pressed and released alone: DefWindowProc would start the
            // same modal menu loop as F10 (SC_KEYMENU). The app's menu bar
            // takes Alt (vexel-ui focuses its MenuBar), Alt+Space still
            // opens the window menu.
            return 0;
        }
        if (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
            return DefWindowProcW(hwnd_, msg, wp, lp); // Alt+F4, Alt+Space
        }
        return 0;
    }

    bool has_sysmenu_style() const {
        return (static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE)) & WS_SYSMENU) != 0U;
    }

    // The standard window menu for windows created without WS_SYSMENU.
    void show_window_menu(int x, int y) {
        HMENU menu = GetSystemMenu(hwnd_, FALSE);
        if (menu == nullptr) {
            return;
        }
        const bool zoomed = IsZoomed(hwnd_) != FALSE;
        const bool resizable = (window_->flags & VX_WINDOW_RESIZABLE) != 0U;
        auto enable = [menu](UINT item, bool on) {
            EnableMenuItem(menu, item, static_cast<UINT>(MF_BYCOMMAND | (on ? MF_ENABLED : MF_GRAYED)));
        };
        enable(SC_RESTORE, zoomed);
        enable(SC_MOVE, !zoomed);
        enable(SC_SIZE, !zoomed && resizable);
        enable(SC_MINIMIZE, true);
        enable(SC_MAXIMIZE, !zoomed && resizable);
        enable(SC_CLOSE, true);
        const BOOL cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, hwnd_, nullptr);
        if (cmd != 0) {
            PostMessageW(hwnd_, WM_SYSCOMMAND, static_cast<WPARAM>(cmd), 0);
        }
    }

    vx_window *window_;
    DWORD style_ = 0;
    bool borderless_ = true;
    bool tracking_leave_ = false;
    bool tracking_nc_leave_ = false;
    bool ime_enabled_ = false;
    bool drop_registered_ = false;
    vx_rect caret_{0.0f, 0.0f, 0.0f, 0.0f};
    char16_t high_surrogate_ = 0;
    bool in_size_move_ = false;
    int buttons_down_ = 0;
    WPARAM pressed_caption_button_ = HTNOWHERE;
};

LRESULT Win32Window::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCCALCSIZE:
        if (borderless_ && wp == TRUE) {
            auto *params = reinterpret_cast<NCCALCSIZE_PARAMS *>(lp);
            if (IsZoomed(hwnd_)) {
                // A maximized window extends past the monitor by its frame;
                // pull the client back inside the work area.
                const UINT dpi = GetDpiForWindow(hwnd_);
                const int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) +
                               GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                const int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) +
                               GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                params->rgrc[0].left += fx;
                params->rgrc[0].right -= fx;
                params->rgrc[0].top += fy;
                params->rgrc[0].bottom -= fy;
            }
            return 0;
        }
        break;

    case WM_NCHITTEST:
        if (borderless_) {
            return to_ht(hit_test(window_, screen_to_logical(lp)));
        }
        break;

    case WM_NCACTIVATE:
        if (borderless_) {
            // lParam -1: update activation state without repainting a frame
            // that does not exist.
            return DefWindowProcW(hwnd_, msg, wp, -1);
        }
        break;

    case WM_NCMOUSEMOVE:
        if (borderless_) {
            track_leave(true);
            post_mouse_move(screen_to_logical(lp));
        }
        break;

    case WM_NCMOUSELEAVE:
        tracking_nc_leave_ = false;
        post_leave();
        break;

    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
        if (borderless_ && is_caption_button(wp)) {
            pressed_caption_button_ = wp;
            post_button(screen_to_logical(lp), VX_MOUSE_LEFT, true, 1);
            return 0; // no classic caption-button tracking
        }
        break;

    case WM_NCLBUTTONUP:
        if (borderless_ && is_caption_button(wp)) {
            const WPARAM pressed = pressed_caption_button_;
            pressed_caption_button_ = HTNOWHERE;
            post_button(screen_to_logical(lp), VX_MOUSE_LEFT, false, 0);
            if (pressed == wp) {
                if (wp == HTMINBUTTON) {
                    ShowWindow(hwnd_, SW_MINIMIZE);
                } else if (wp == HTMAXBUTTON) {
                    ShowWindow(hwnd_, IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
                } else {
                    post_close_request(window_);
                }
            }
            return 0;
        }
        break;

    case WM_NCRBUTTONUP:
        if (wp == HTCAPTION && !has_sysmenu_style()) {
            show_window_menu(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        }
        break;

    case WM_SYSCHAR:
        if (wp == VK_SPACE && !has_sysmenu_style()) { // Alt+Space
            RECT wr{};
            GetWindowRect(hwnd_, &wr);
            show_window_menu(wr.left, wr.top + static_cast<int>(52.0f * window_->dpi_scale));
            return 0;
        }
        if (wp != VK_SPACE) {
            // Alt+letter is a menu mnemonic for the app (VX_EVENT_KEY with
            // VX_MOD_ALT, sent from WM_SYSKEYDOWN). DefWindowProc would look
            // for a native menu, find none and beep.
            return 0;
        }
        break;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd_, &ps);
        const RECT &r = ps.rcPaint;
        EndPaint(hwnd_, &ps);
        // An empty update region (spurious WM_PAINT, e.g. during a modal
        // resize pinned at the minimum size) repaints nothing.
        if (r.right > r.left && r.bottom > r.top) {
            post_damage(window_, vx_irect{r.left, r.top, r.right - r.left, r.bottom - r.top});
        }
        after_state_change();
        return 0;
    }

    case WM_SIZE: {
        const bool minimized = wp == SIZE_MINIMIZED;
        const bool maximized = wp == SIZE_MAXIMIZED;
        post_window_state(window_, maximized, minimized);
        if (!minimized) {
            post_resize(window_, static_cast<int32_t>(LOWORD(lp)), static_cast<int32_t>(HIWORD(lp)));
        }
        after_state_change();
        return 0;
    }

    case WM_ENTERSIZEMOVE:
        in_size_move_ = true;
        break;
    case WM_EXITSIZEMOVE:
        in_size_move_ = false;
        break;

    case WM_SETTINGCHANGE:
        // Transparency effects or the theme changed: repaint so the app can
        // re-read vx_window_has_blur_backdrop().
        if (lp != 0 && std::wcscmp(reinterpret_cast<const wchar_t *>(lp), L"ImmersiveColorSet") == 0) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        // "Underline access keys" changed: repaint so menus re-read
        // vx_window_access_keys_always_underlined().
        if (wp == SPI_SETKEYBOARDCUES) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        break;

    case WM_DPICHANGED: {
        const float scale = static_cast<float>(HIWORD(wp)) / 96.0f;
        const auto *suggested = reinterpret_cast<const RECT *>(lp);
        // Update the scale before the resize so logical sizes stay stable.
        post_scale(window_, scale, suggested->right - suggested->left,
                   suggested->bottom - suggested->top);
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        RECT client{};
        GetClientRect(hwnd_, &client);
        post_resize(window_, client.right - client.left, client.bottom - client.top);
        after_state_change();
        return 0;
    }

    case WM_GETMINMAXINFO: {
        auto *info = reinterpret_cast<MINMAXINFO *>(lp);
        const float s = window_->dpi_scale;
        info->ptMinTrackSize.x = to_physical(kMinLogicalWidth, s);
        info->ptMinTrackSize.y = to_physical(kMinLogicalHeight, s);
        return 0;
    }

    case WM_ACTIVATE:
        post_focus(window_, LOWORD(wp) != WA_INACTIVE);
        break;

    case WM_CLOSE:
        post_close_request(window_);
        return 0;

    case WM_MOUSEMOVE: {
        track_leave(false);
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        post_mouse_move(client_logical(pt));
        return 0;
    }

    case WM_MOUSELEAVE:
        tracking_leave_ = false;
        post_leave();
        return 0;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
        return on_button(msg, lp);

    case WM_CAPTURECHANGED:
        buttons_down_ = 0;
        break;

    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
        vx_event ev = make_event(window_, VX_EVENT_MOUSE_WHEEL);
        if (msg == WM_MOUSEWHEEL) {
            ev.data.wheel.delta_y = delta;
        } else {
            ev.data.wheel.delta_x = delta;
        }
        ev.data.wheel.modifiers = current_modifiers();
        post_event(window_, ev);
        return 0;
    }

    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        return on_key(msg, wp, lp);

    case WM_CHAR:
        return on_char(wp);

    // IME: the app draws the composition inline (VX_EVENT_IME_COMPOSITION),
    // so the IME's own composition window is hidden; its candidate list is
    // placed next to the caret.
    case WM_IME_SETCONTEXT:
        lp &= ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW);
        return DefWindowProcW(hwnd_, msg, wp, lp);
    case WM_IME_STARTCOMPOSITION:
        place_ime_windows();
        return 0;
    case WM_IME_COMPOSITION:
        return on_ime_composition(wp, lp);
    case WM_IME_ENDCOMPOSITION:
        post_composition(window_, std::string(), -1);
        return DefWindowProcW(hwnd_, msg, wp, lp);

    default:
        break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        const auto *cs = reinterpret_cast<const CREATESTRUCTW *>(lp);
        auto *self = static_cast<Win32Window *>(cs->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto *self = reinterpret_cast<Win32Window *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    return self->handle(msg, wp, lp);
}

class Win32Platform final : public Platform {
  public:
    Win32Platform() = default;
    ~Win32Platform() override {
        win32_ole_shutdown();
        if (wake_event_ != nullptr) {
            CloseHandle(wake_event_);
        }
        if (class_registered_) {
            UnregisterClassW(kClassName, GetModuleHandleW(nullptr));
        }
    }

    bool init() {
        wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (wake_event_ == nullptr) {
            return false;
        }
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = window_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.lpszClassName = kClassName;
        class_registered_ = RegisterClassExW(&wc) != 0;
        return class_registered_ || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    const char *name() const override { return "win32"; }

    vx_result create_window(vx_window &window, const vx_window_desc &desc) override {
        auto native = std::make_unique<Win32Window>(&window);
        Win32Window *raw = native.get();
        window.native = std::move(native);
        const vx_result r = raw->create(desc);
        if (r != VX_OK) {
            window.native.reset();
        }
        return r;
    }

    void pump() override {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            if (msg.message == WM_QUIT) {
                continue; // the caller owns the loop; WM_QUIT has no meaning here
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    void wait(uint32_t timeout_ms) override {
        const DWORD timeout = timeout_ms == VX_WAIT_FOREVER ? INFINITE : static_cast<DWORD>(timeout_ms);
        MsgWaitForMultipleObjectsEx(1, &wake_event_, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }

    void wake() override { SetEvent(wake_event_); }

  private:
    HANDLE wake_event_ = nullptr;
    bool class_registered_ = false;
};

} // namespace

std::unique_ptr<Platform> create_win32_platform() {
    auto platform = std::make_unique<Win32Platform>();
    if (!platform->init()) {
        return nullptr;
    }
    return platform;
}

} // namespace vexel::window

#else // !_WIN32

#include "window_impl.hpp"

namespace vexel::window {
std::unique_ptr<Platform> create_win32_platform() { return nullptr; }
} // namespace vexel::window

#endif
