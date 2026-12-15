// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel/desktop.h on Windows.
//
// Dialogs run on their own short-lived thread (a single-threaded COM
// apartment), so the UI thread keeps pumping its own loop and the app keeps
// painting; desktop.cpp disables the parent window meanwhile, like a modal
// dialog would. File and folder dialogs are IFileOpenDialog /
// IFileSaveDialog; message boxes are TaskDialogIndirect from comctl32 v6
// (loaded through an activation context, so the app needs no manifest),
// with MessageBoxW where comctl32 v6 is missing.
//
// The tray icon is Shell_NotifyIconW (NOTIFYICON_VERSION_4) with a hidden
// top-level window per icon on the UI thread: it receives the icon's
// callback messages and "TaskbarCreated" (Explorer restarted: add again).
// The menu is a TrackPopupMenuEx popup.
//
// Toasts use the WinRT ABI directly (no C++/WinRT, no SDK projection
// headers): combase.dll is loaded on first use, one worker thread in the
// multithreaded apartment creates and shows them and then sleeps on a
// condition variable (no timers). The app's id is registered under
// HKCU\Software\Classes\AppUserModelId so an unpackaged app can show toasts
// without a Start menu shortcut.

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>

#include "desktop_impl.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <deque>
#include <map>
#include <mutex>
#include <new>
#include <thread>

namespace vexel::window::desktop {

namespace {

std::wstring wide(const std::string &utf8) {
    if (utf8.empty()) {
        return std::wstring();
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    }
    return out;
}

std::string narrow(const wchar_t *text) {
    if (text == nullptr) {
        return std::string();
    }
    return utf16_to_utf8(reinterpret_cast<const char16_t *>(text), std::wcslen(text));
}

HWND hwnd_of(vx_window *w) {
    if (w == nullptr) {
        return nullptr;
    }
    vx_surface_desc s{};
    s.struct_size = sizeof(s);
    if (vx_window_get_surface(w, &s) != VX_OK || s.kind != VX_SURFACE_WIN32) {
        return nullptr;
    }
    return static_cast<HWND>(s.native_window);
}

// Releases a COM interface on scope exit.
template <typename T> class Com {
  public:
    Com() = default;
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    Com(Com &&o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    Com &operator=(Com &&o) noexcept {
        if (this != &o) {
            reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    ~Com() { reset(); }
    void reset() {
        if (p_ != nullptr) {
            p_->Release();
            p_ = nullptr;
        }
    }
    T *get() const { return p_; }
    T *operator->() const { return p_; }
    T **put() {
        reset();
        return &p_;
    }
    void **put_void() { return reinterpret_cast<void **>(put()); }
    explicit operator bool() const { return p_ != nullptr; }

  private:
    T *p_ = nullptr;
};

// CoInitializeEx for the calling thread's lifetime.
class ComApartment {
  public:
    explicit ComApartment(DWORD mode) : ok_(SUCCEEDED(CoInitializeEx(nullptr, mode))) {}
    ~ComApartment() {
        if (ok_) {
            CoUninitialize();
        }
    }
    ComApartment(const ComApartment &) = delete;
    ComApartment &operator=(const ComApartment &) = delete;
    bool ok() const { return ok_; }

  private:
    bool ok_;
};

// ---- file dialogs -------------------------------------------------------------

std::string item_path(IShellItem *item) {
    PWSTR path = nullptr;
    std::string out;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr) {
        out = narrow(path);
        CoTaskMemFree(path);
    }
    return out;
}

DialogOutcome run_file_dialog(const FileDialogRequest &req, HWND owner) {
    DialogOutcome out;
    out.backend = "ifiledialog";
    const bool save = req.kind == VX_FILE_DIALOG_SAVE;
    Com<IFileDialog> dialog;
    HRESULT hr = save ? CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileSaveDialog,
                                         dialog.put_void())
                      : CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                         dialog.put_void());
    if (FAILED(hr)) {
        out.status = VX_ERROR_UNSUPPORTED;
        return out;
    }
    FILEOPENDIALOGOPTIONS options = 0;
    dialog->GetOptions(&options);
    options |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR;
    if (req.kind == VX_FILE_DIALOG_FOLDER) {
        options |= FOS_PICKFOLDERS;
    } else if (save) {
        options |= FOS_OVERWRITEPROMPT;
    } else {
        options |= FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST;
        if ((req.flags & VX_FILE_DIALOG_MULTIPLE) != 0U) {
            options |= FOS_ALLOWMULTISELECT;
        }
    }
    dialog->SetOptions(options);
    if (!req.title.empty()) {
        dialog->SetTitle(wide(req.title).c_str());
    }
    if (!req.accept_label.empty()) {
        dialog->SetOkButtonLabel(wide(strip_access_keys(req.accept_label)).c_str());
    }
    std::vector<std::wstring> names;
    std::vector<std::wstring> specs;
    std::vector<COMDLG_FILTERSPEC> filters;
    if (req.kind != VX_FILE_DIALOG_FOLDER && !req.filters.empty()) {
        for (const auto &f : req.filters) {
            names.push_back(wide(f.first));
            specs.push_back(wide(f.second));
        }
        for (size_t i = 0; i < names.size(); ++i) {
            filters.push_back(COMDLG_FILTERSPEC{names[i].c_str(), specs[i].c_str()});
        }
        dialog->SetFileTypes(static_cast<UINT>(filters.size()), filters.data());
        const UINT index = std::min<UINT>(req.filter_index, static_cast<UINT>(filters.size()) - 1U);
        dialog->SetFileTypeIndex(index + 1U); // 1-based
        if (save) {
            // The extension of the first pattern ("*.png" -> "png") is added
            // when the name has none; it follows the chosen type.
            const std::wstring &spec = specs[index];
            const size_t dot = spec.find(L"*.");
            if (dot != std::wstring::npos) {
                std::wstring ext = spec.substr(dot + 2, spec.find(L';', dot) - dot - 2);
                if (!ext.empty() && ext.find(L'*') == std::wstring::npos) {
                    dialog->SetDefaultExtension(ext.c_str());
                }
            }
        }
    }
    if (!req.folder.empty()) {
        std::wstring folder = wide(req.folder);
        std::replace(folder.begin(), folder.end(), L'/', L'\\');
        Com<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_IShellItem, item.put_void()))) {
            dialog->SetFolder(item.get());
        }
    }
    if (!req.file_name.empty() && req.kind != VX_FILE_DIALOG_FOLDER) {
        dialog->SetFileName(wide(req.file_name).c_str());
    }

    hr = dialog->Show(owner);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        out.status = VX_ERROR_CANCELLED;
        return out;
    }
    if (FAILED(hr)) {
        out.status = VX_ERROR_PLATFORM;
        return out;
    }
    if (!filters.empty()) {
        UINT index = 0;
        if (SUCCEEDED(dialog->GetFileTypeIndex(&index)) && index > 0) {
            out.filter_index = index - 1U;
        }
    }
    if (!save && (options & FOS_ALLOWMULTISELECT) != 0U) {
        Com<IFileOpenDialog> open;
        Com<IShellItemArray> items;
        DWORD count = 0;
        if (SUCCEEDED(dialog->QueryInterface(IID_IFileOpenDialog, open.put_void())) &&
            SUCCEEDED(open->GetResults(items.put())) && SUCCEEDED(items->GetCount(&count))) {
            for (DWORD i = 0; i < count; ++i) {
                Com<IShellItem> item;
                if (SUCCEEDED(items->GetItemAt(i, item.put()))) {
                    std::string p = item_path(item.get());
                    if (!p.empty()) {
                        out.paths.push_back(std::move(p));
                    }
                }
            }
        }
    } else {
        Com<IShellItem> item;
        if (SUCCEEDED(dialog->GetResult(item.put()))) {
            std::string p = item_path(item.get());
            if (!p.empty()) {
                out.paths.push_back(std::move(p));
            }
        }
    }
    out.status = out.paths.empty() ? VX_ERROR_PLATFORM : VX_OK;
    return out;
}

// ---- message boxes --------------------------------------------------------------

// comctl32 v6 without an application manifest: an activation context made
// from a manifest naming Common-Controls 6.0, active while the task dialog
// is loaded and shown.
class CommonControls6 {
  public:
    CommonControls6() {
        wchar_t dir[MAX_PATH];
        const DWORD n = GetTempPathW(MAX_PATH, dir);
        if (n == 0 || n >= MAX_PATH - 40) {
            return;
        }
        const std::wstring path = std::wstring(dir) + L"vexelui-comctl6.manifest";
        static const char kManifest[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
            "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">"
            "<dependency><dependentAssembly><assemblyIdentity type=\"win32\" "
            "name=\"Microsoft.Windows.Common-Controls\" version=\"6.0.0.0\" processorArchitecture=\"*\" "
            "publicKeyToken=\"6595b64144ccf1df\" language=\"*\"/></dependentAssembly></dependency>"
            "</assembly>\r\n";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY,
                               nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            // Another dialog thread may be writing it: use what is there.
            if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                return;
            }
        } else {
            DWORD written = 0;
            WriteFile(f, kManifest, static_cast<DWORD>(sizeof(kManifest) - 1U), &written, nullptr);
            CloseHandle(f);
        }
        ACTCTXW ctx{};
        ctx.cbSize = sizeof(ctx);
        ctx.lpSource = path.c_str();
        context_ = CreateActCtxW(&ctx);
        if (context_ == INVALID_HANDLE_VALUE) {
            return;
        }
        if (ActivateActCtx(context_, &cookie_) == FALSE) {
            cookie_ = 0;
            return;
        }
        module_ = LoadLibraryW(L"comctl32.dll");
    }
    ~CommonControls6() {
        if (module_ != nullptr) {
            FreeLibrary(module_);
        }
        if (cookie_ != 0) {
            DeactivateActCtx(0, cookie_);
        }
        if (context_ != INVALID_HANDLE_VALUE) {
            ReleaseActCtx(context_);
        }
    }
    CommonControls6(const CommonControls6 &) = delete;
    CommonControls6 &operator=(const CommonControls6 &) = delete;

    using TaskDialogIndirectFn = HRESULT(WINAPI *)(const TASKDIALOGCONFIG *, int *, int *, BOOL *);
    TaskDialogIndirectFn task_dialog() const {
        if (module_ == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<TaskDialogIndirectFn>(
            reinterpret_cast<void *>(GetProcAddress(module_, "TaskDialogIndirect")));
    }

  private:
    HANDLE context_ = INVALID_HANDLE_VALUE;
    ULONG_PTR cookie_ = 0;
    HMODULE module_ = nullptr;
};

uint32_t button_from_id(int id, uint32_t buttons) {
    switch (id) {
    case IDOK: return VX_MESSAGE_BUTTON_OK;
    case IDYES: return VX_MESSAGE_BUTTON_YES;
    case IDNO: return VX_MESSAGE_BUTTON_NO;
    case IDCANCEL:
        // Escape or the close button on a box with only OK means OK.
        return buttons == VX_MESSAGE_BUTTONS_OK ? static_cast<uint32_t>(VX_MESSAGE_BUTTON_OK)
                                                : static_cast<uint32_t>(VX_MESSAGE_BUTTON_CANCEL);
    default: return VX_MESSAGE_BUTTON_NONE;
    }
}

int id_from_button(uint32_t button) {
    switch (button) {
    case VX_MESSAGE_BUTTON_OK: return IDOK;
    case VX_MESSAGE_BUTTON_CANCEL: return IDCANCEL;
    case VX_MESSAGE_BUTTON_YES: return IDYES;
    case VX_MESSAGE_BUTTON_NO: return IDNO;
    default: return 0;
    }
}

DialogOutcome run_message_box(const MessageBoxRequest &req, HWND owner) {
    DialogOutcome out;
    const std::wstring title = wide(req.title.empty() ? app_info().display_name : req.title);
    const std::wstring message = wide(req.message);
    const std::wstring detail = wide(req.detail);
    const bool has_cancel = req.buttons == VX_MESSAGE_BUTTONS_OK_CANCEL ||
                            req.buttons == VX_MESSAGE_BUTTONS_YES_NO_CANCEL || req.buttons == VX_MESSAGE_BUTTONS_OK;
    // VEXEL_TASKDIALOG=0 forces the MessageBoxW path (tests).
    if (get_env("VEXEL_TASKDIALOG") != "0") {
        const CommonControls6 cc6;
        if (auto task_dialog = cc6.task_dialog()) {
            TASKDIALOGCONFIG cfg{};
            cfg.cbSize = sizeof(cfg);
            cfg.hwndParent = owner;
            cfg.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
            if (has_cancel) {
                cfg.dwFlags |= TDF_ALLOW_DIALOG_CANCELLATION;
            }
            switch (req.buttons) {
            case VX_MESSAGE_BUTTONS_OK_CANCEL: cfg.dwCommonButtons = TDCBF_OK_BUTTON | TDCBF_CANCEL_BUTTON; break;
            case VX_MESSAGE_BUTTONS_YES_NO: cfg.dwCommonButtons = TDCBF_YES_BUTTON | TDCBF_NO_BUTTON; break;
            case VX_MESSAGE_BUTTONS_YES_NO_CANCEL:
                cfg.dwCommonButtons = TDCBF_YES_BUTTON | TDCBF_NO_BUTTON | TDCBF_CANCEL_BUTTON;
                break;
            default: cfg.dwCommonButtons = TDCBF_OK_BUTTON; break;
            }
            cfg.pszWindowTitle = title.c_str();
            cfg.pszMainInstruction = message.c_str();
            cfg.pszContent = detail.empty() ? nullptr : detail.c_str();
            switch (req.icon) {
            case VX_MESSAGE_WARNING: cfg.pszMainIcon = TD_WARNING_ICON; break;
            case VX_MESSAGE_ERROR: cfg.pszMainIcon = TD_ERROR_ICON; break;
            case VX_MESSAGE_QUESTION:
                // No stock question icon in task dialogs: the system one.
                cfg.dwFlags |= TDF_USE_HICON_MAIN;
                cfg.hMainIcon = LoadIconW(nullptr, IDI_QUESTION);
                break;
            default: cfg.pszMainIcon = TD_INFORMATION_ICON; break;
            }
            cfg.nDefaultButton = id_from_button(req.default_button);
            int pressed = 0;
            if (SUCCEEDED(task_dialog(&cfg, &pressed, nullptr, nullptr))) {
                out.backend = "taskdialog";
                out.button = button_from_id(pressed, req.buttons);
                out.status = VX_OK;
                return out;
            }
        }
    }
    UINT type = MB_SETFOREGROUND;
    switch (req.buttons) {
    case VX_MESSAGE_BUTTONS_OK_CANCEL: type |= MB_OKCANCEL; break;
    case VX_MESSAGE_BUTTONS_YES_NO: type |= MB_YESNO; break;
    case VX_MESSAGE_BUTTONS_YES_NO_CANCEL: type |= MB_YESNOCANCEL; break;
    default: type |= MB_OK; break;
    }
    switch (req.icon) {
    case VX_MESSAGE_WARNING: type |= MB_ICONWARNING; break;
    case VX_MESSAGE_ERROR: type |= MB_ICONERROR; break;
    case VX_MESSAGE_QUESTION: type |= MB_ICONQUESTION; break;
    default: type |= MB_ICONINFORMATION; break;
    }
    const int ids_ok_cancel[] = {IDOK, IDCANCEL};
    const int ids_yes_no[] = {IDYES, IDNO};
    const int ids_ync[] = {IDYES, IDNO, IDCANCEL};
    const int want = id_from_button(req.default_button);
    auto pick_default = [&](const int *ids, int count) {
        for (int i = 0; i < count; ++i) {
            if (ids[i] == want) {
                type |= static_cast<UINT>(i) * MB_DEFBUTTON2;
            }
        }
    };
    if (req.buttons == VX_MESSAGE_BUTTONS_OK_CANCEL) {
        pick_default(ids_ok_cancel, 2);
    } else if (req.buttons == VX_MESSAGE_BUTTONS_YES_NO) {
        pick_default(ids_yes_no, 2);
    } else if (req.buttons == VX_MESSAGE_BUTTONS_YES_NO_CANCEL) {
        pick_default(ids_ync, 3);
    }
    const std::wstring text = detail.empty() ? message : message + L"\n\n" + detail;
    const int pressed = MessageBoxW(owner, text.c_str(), title.c_str(), type);
    out.backend = "messagebox";
    if (pressed == 0) {
        out.status = VX_ERROR_PLATFORM;
        return out;
    }
    out.button = button_from_id(pressed, req.buttons);
    out.status = VX_OK;
    return out;
}

// One thread per open dialog: STA, per-monitor DPI aware, ends when the
// dialog is answered.
template <typename Fn> vx_result run_on_dialog_thread(Fn fn) {
    try {
        std::thread([fn = std::move(fn)]() mutable {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            const ComApartment com(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            fn(com.ok());
        }).detach();
    } catch (const std::system_error &) {
        return VX_ERROR_PLATFORM;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

} // namespace

vx_result platform_file_dialog(FileDialogRequest request, DialogDone done) {
    HWND owner = hwnd_of(request.parent);
    return run_on_dialog_thread([request = std::move(request), done = std::move(done), owner](bool com_ok) {
        DialogOutcome out;
        if (!com_ok) {
            out.status = VX_ERROR_PLATFORM;
        } else {
            try {
                out = run_file_dialog(request, owner);
            } catch (const std::bad_alloc &) {
                out = DialogOutcome{};
                out.status = VX_ERROR_OUT_OF_MEMORY;
            }
        }
        done(std::move(out));
    });
}

vx_result platform_message_box(MessageBoxRequest request, DialogDone done) {
    HWND owner = hwnd_of(request.parent);
    (void)app_info(); // fill the defaults on the UI thread
    return run_on_dialog_thread([request = std::move(request), done = std::move(done), owner](bool) {
        DialogOutcome out;
        try {
            out = run_message_box(request, owner);
        } catch (const std::bad_alloc &) {
            out = DialogOutcome{};
            out.status = VX_ERROR_OUT_OF_MEMORY;
        }
        done(std::move(out));
    });
}

void platform_dialog_parent(vx_window *parent, bool dialog_open) {
    HWND hwnd = hwnd_of(parent);
    if (hwnd == nullptr) {
        return;
    }
    EnableWindow(hwnd, dialog_open ? FALSE : TRUE);
    if (!dialog_open && GetForegroundWindow() == nullptr) {
        SetForegroundWindow(hwnd);
    }
}

// ---- icons --------------------------------------------------------------------------

namespace {

HICON make_icon(const IconData &icon) {
    if (icon.width <= 0 || icon.height <= 0 || icon.rgba.empty()) {
        return nullptr;
    }
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = icon.width;
    bi.bV5Height = -icon.height; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void *bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO *>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (color == nullptr || bits == nullptr) {
        if (color != nullptr) {
            DeleteObject(color);
        }
        return nullptr;
    }
    auto *dst = static_cast<uint8_t *>(bits);
    const size_t count = static_cast<size_t>(icon.width) * static_cast<size_t>(icon.height);
    for (size_t i = 0; i < count; ++i) {
        dst[i * 4 + 0] = icon.rgba[i * 4 + 2];
        dst[i * 4 + 1] = icon.rgba[i * 4 + 1];
        dst[i * 4 + 2] = icon.rgba[i * 4 + 0];
        dst[i * 4 + 3] = icon.rgba[i * 4 + 3];
    }
    HBITMAP mask = CreateBitmap(icon.width, icon.height, 1, 1, nullptr);
    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmColor = color;
    info.hbmMask = mask;
    HICON result = CreateIconIndirect(&info);
    DeleteObject(color);
    if (mask != nullptr) {
        DeleteObject(mask);
    }
    return result;
}

// ---- tray ---------------------------------------------------------------------------

constexpr wchar_t kTrayClass[] = L"VexelUITrayWindow";
constexpr UINT kTrayCallback = WM_APP + 1;
constexpr UINT kTraySimulateMenu = WM_APP + 2;
constexpr UINT kTrayIconId = 1;

LRESULT CALLBACK tray_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

bool register_tray_class() {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = tray_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kTrayClass;
        registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    return registered;
}

class Win32Tray final : public TrayImpl {
  public:
    explicit Win32Tray(uint64_t serial) : serial_(serial) {}
    ~Win32Tray() override {
        if (hwnd_ != nullptr) {
            NOTIFYICONDATAW nid = base();
            Shell_NotifyIconW(NIM_DELETE, &nid);
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
        }
        if (icon_ != nullptr) {
            DestroyIcon(icon_);
        }
    }

    vx_result create(const IconData &icon, const std::string &tooltip) {
        if (!register_tray_class()) {
            return VX_ERROR_PLATFORM;
        }
        taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        // A hidden top-level window (not HWND_MESSAGE): only top-level
        // windows receive the TaskbarCreated broadcast.
        hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kTrayClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                GetModuleHandleW(nullptr), nullptr);
        if (hwnd_ == nullptr) {
            return VX_ERROR_PLATFORM;
        }
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        // Explorer runs at medium integrity; let its broadcast through
        // when the app is elevated.
        ChangeWindowMessageFilterEx(hwnd_, taskbar_created_, MSGFLT_ALLOW, nullptr);
        icon_ = make_icon(icon);
        tooltip_ = wide(tooltip);
        add();
        return VX_OK;
    }

    vx_result set_icon(const IconData &icon) override {
        HICON next = make_icon(icon);
        if (next == nullptr) {
            return VX_ERROR_PLATFORM;
        }
        if (icon_ != nullptr) {
            DestroyIcon(icon_);
        }
        icon_ = next;
        NOTIFYICONDATAW nid = base();
        nid.uFlags = NIF_ICON;
        nid.hIcon = icon_;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
        return VX_OK;
    }

    vx_result set_tooltip(const std::string &tooltip) override {
        tooltip_ = wide(tooltip);
        NOTIFYICONDATAW nid = base();
        nid.uFlags = NIF_TIP | NIF_SHOWTIP;
        copy_tip(nid);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
        return VX_OK;
    }

    vx_result set_menu(const std::vector<TrayItem> &items) override {
        items_ = items;
        return VX_OK;
    }

    vx_result set_item_flags(uint32_t id, uint32_t flags) override {
        for (TrayItem &i : items_) {
            if (i.id == id) {
                i.flags = flags;
            }
        }
        return VX_OK;
    }

    vx_result simulate(uint32_t type, uint32_t item_id) override {
        switch (type) {
        case VX_TRAY_EVENT_ACTIVATE:
            SendMessageW(hwnd_, kTrayCallback, 0, MAKELPARAM(NIN_SELECT, kTrayIconId));
            return VX_OK;
        case VX_TRAY_EVENT_SECONDARY:
            if (!items_.empty()) {
                return VX_ERROR_INVALID_STATE; // a secondary click opens the menu
            }
            SendMessageW(hwnd_, kTrayCallback, 0, MAKELPARAM(WM_CONTEXTMENU, kTrayIconId));
            return VX_OK;
        case VX_TRAY_EVENT_MENU_ITEM:
            for (const TrayItem &i : items_) {
                if (i.id == item_id) {
                    if ((i.flags & (VX_TRAY_ITEM_DISABLED | VX_TRAY_ITEM_SEPARATOR)) != 0U) {
                        return VX_ERROR_INVALID_STATE;
                    }
                    SendMessageW(hwnd_, kTraySimulateMenu, item_id, 0);
                    return VX_OK;
                }
            }
            return VX_ERROR_INVALID_ARGUMENT;
        default: return VX_ERROR_INVALID_ARGUMENT;
        }
    }

    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == taskbar_created_ && taskbar_created_ != 0) {
            add(); // Explorer restarted
            return 0;
        }
        if (msg == kTraySimulateMenu) {
            choose(static_cast<uint32_t>(wp));
            return 0;
        }
        if (msg == kTrayCallback) {
            const int x = GET_X_LPARAM(wp);
            const int y = GET_Y_LPARAM(wp);
            switch (LOWORD(lp)) {
            case NIN_SELECT:
            case NIN_KEYSELECT: tray_emit(serial_, VX_TRAY_EVENT_ACTIVATE, 0, x, y); break;
            case WM_CONTEXTMENU:
                if (items_.empty()) {
                    tray_emit(serial_, VX_TRAY_EVENT_SECONDARY, 0, x, y);
                } else {
                    show_menu(x, y);
                }
                break;
            case WM_MBUTTONUP: tray_emit(serial_, VX_TRAY_EVENT_SECONDARY, 0, x, y); break;
            default: break;
            }
            return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

  private:
    NOTIFYICONDATAW base() const {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayIconId;
        return nid;
    }

    void copy_tip(NOTIFYICONDATAW &nid) const {
        const size_t n = std::min(tooltip_.size(), static_cast<size_t>(ARRAYSIZE(nid.szTip) - 1));
        std::memcpy(nid.szTip, tooltip_.data(), n * sizeof(wchar_t));
        nid.szTip[n] = L'\0';
    }

    void add() {
        NOTIFYICONDATAW nid = base();
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        nid.uCallbackMessage = kTrayCallback;
        nid.hIcon = icon_;
        copy_tip(nid);
        Shell_NotifyIconW(NIM_DELETE, &nid); // after an Explorer restart it may linger
        if (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE) {
            nid.uVersion = NOTIFYICON_VERSION_4;
            Shell_NotifyIconW(NIM_SETVERSION, &nid);
            tray_set_status(serial_, VX_TRAY_STATUS_VISIBLE);
        } else {
            tray_set_status(serial_, VX_TRAY_STATUS_UNAVAILABLE); // no taskbar (yet)
        }
    }

    HMENU build_menu(uint32_t parent) const {
        HMENU menu = CreatePopupMenu();
        if (menu == nullptr) {
            return nullptr;
        }
        for (size_t i = 0; i < items_.size(); ++i) {
            const TrayItem &item = items_[i];
            if (item.parent_id != parent) {
                continue;
            }
            if ((item.flags & VX_TRAY_ITEM_SEPARATOR) != 0U) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                continue;
            }
            UINT flags = MF_STRING;
            if ((item.flags & VX_TRAY_ITEM_DISABLED) != 0U) {
                flags |= MF_GRAYED;
            }
            if ((item.flags & VX_TRAY_ITEM_CHECKED) != 0U) {
                flags |= MF_CHECKED;
            }
            const std::wstring label = wide(item.label);
            const bool has_children = std::any_of(items_.begin(), items_.end(),
                                                  [&](const TrayItem &c) { return c.parent_id == item.id; });
            if (has_children) {
                HMENU sub = build_menu(item.id);
                AppendMenuW(menu, flags | MF_POPUP, reinterpret_cast<UINT_PTR>(sub), label.c_str());
            } else {
                // Command ids are 16-bit in menus: the index, not our id.
                AppendMenuW(menu, flags, static_cast<UINT_PTR>(i + 1U), label.c_str());
            }
        }
        return menu;
    }

    void show_menu(int x, int y) {
        HMENU menu = build_menu(0);
        if (menu == nullptr) {
            return;
        }
        // Without the foreground the menu would not close on outside clicks.
        SetForegroundWindow(hwnd_);
        UINT align = TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY;
        align |= GetSystemMetrics(SM_MENUDROPALIGNMENT) != 0 ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
        const int cmd = static_cast<int>(TrackPopupMenuEx(menu, align, x, y, hwnd_, nullptr));
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu); // destroys the submenus too
        if (cmd > 0 && static_cast<size_t>(cmd) <= items_.size()) {
            choose(items_[static_cast<size_t>(cmd) - 1U].id);
        }
    }

    void choose(uint32_t id) { tray_emit(serial_, VX_TRAY_EVENT_MENU_ITEM, id, 0, 0); }

    uint64_t serial_;
    HWND hwnd_ = nullptr;
    HICON icon_ = nullptr;
    UINT taskbar_created_ = 0;
    std::wstring tooltip_;
    std::vector<TrayItem> items_;
};

LRESULT CALLBACK tray_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto *tray = reinterpret_cast<Win32Tray *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (tray == nullptr) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    return tray->handle(msg, wp, lp);
}

} // namespace

std::unique_ptr<TrayImpl> platform_tray_create(uint64_t serial, const IconData &icon, const std::string &tooltip,
                                               vx_result *out_result) {
    std::unique_ptr<Win32Tray> tray;
    try {
        tray = std::make_unique<Win32Tray>(serial);
    } catch (const std::bad_alloc &) {
        *out_result = VX_ERROR_OUT_OF_MEMORY;
        return nullptr;
    }
    *out_result = tray->create(icon, tooltip);
    if (*out_result != VX_OK) {
        return nullptr;
    }
    return tray;
}

// ---- toasts (WinRT ABI) -------------------------------------------------------------

namespace {

// The WinRT types this file uses, declared from their ABI (vtable order and
// IIDs as in the Windows SDK metadata).
using HSTRING_ = struct HSTRING__ *;
struct EventToken {
    int64_t value;
};

struct IInspectable_ : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetIids(ULONG *count, IID **iids) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING_ *name) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTrustLevel(int *level) = 0;
};

struct IXmlDocumentIO_ : IInspectable_ {
    virtual HRESULT STDMETHODCALLTYPE LoadXml(HSTRING_ xml) = 0;
};

struct IToastNotification_ : IInspectable_ {
    virtual HRESULT STDMETHODCALLTYPE get_Content(IInspectable_ **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ExpirationTime(IInspectable_ *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ExpirationTime(IInspectable_ **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Dismissed(IUnknown *handler, EventToken *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Dismissed(EventToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Activated(IUnknown *handler, EventToken *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Activated(EventToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Failed(IUnknown *handler, EventToken *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Failed(EventToken token) = 0;
};

struct IToastNotifier_ : IInspectable_ {
    virtual HRESULT STDMETHODCALLTYPE Show(IToastNotification_ *toast) = 0;
    virtual HRESULT STDMETHODCALLTYPE Hide(IToastNotification_ *toast) = 0;
};

struct IToastNotificationFactory_ : IInspectable_ {
    virtual HRESULT STDMETHODCALLTYPE CreateToastNotification(IInspectable_ *content,
                                                              IToastNotification_ **value) = 0;
};

struct IToastNotificationManagerStatics_ : IInspectable_ {
    virtual HRESULT STDMETHODCALLTYPE CreateToastNotifier(IToastNotifier_ **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateToastNotifierWithId(HSTRING_ id, IToastNotifier_ **value) = 0;
};

struct IToastActivatedEventArgs_ : IInspectable_ {
    virtual HRESULT STDMETHODCALLTYPE get_Arguments(HSTRING_ *value) = 0;
};

struct IToastDismissedEventArgs_ : IInspectable_ {
    virtual HRESULT STDMETHODCALLTYPE get_Reason(int *value) = 0;
};

// The typed event handler delegates: IUnknown plus Invoke.
struct ITypedHandler_ : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable_ *sender, IInspectable_ *args) = 0;
};

constexpr IID kIID_IXmlDocumentIO = {0x6cd0e74e, 0xee65, 0x4489, {0x9e, 0xbf, 0xca, 0x43, 0xe8, 0x7b, 0xa6, 0x37}};
constexpr IID kIID_IXmlDocument = {0xf7f3a506, 0x1e87, 0x42d6, {0xbc, 0xfb, 0xb8, 0xc8, 0x09, 0xfa, 0x54, 0x94}};
constexpr IID kIID_IToastNotificationManagerStatics = {
    0x50ac103f, 0xd235, 0x4598, {0xbb, 0xef, 0x98, 0xfe, 0x4d, 0x1a, 0x3a, 0xd4}};
constexpr IID kIID_IToastNotificationFactory = {
    0x04124b20, 0x82c6, 0x4229, {0xb1, 0x09, 0xfd, 0x9e, 0xd4, 0x66, 0x2b, 0x53}};
constexpr IID kIID_IToastActivatedEventArgs = {
    0xe3bf92f3, 0xc197, 0x436f, {0x82, 0x65, 0x06, 0x25, 0x82, 0x4f, 0x8d, 0xac}};
constexpr IID kIID_IToastDismissedEventArgs = {
    0x3f89d935, 0xd9cb, 0x4538, {0xa0, 0xf0, 0xff, 0xe7, 0x65, 0x99, 0x38, 0xf8}};
// TypedEventHandler<ToastNotification, Object / ToastDismissedEventArgs /
// ToastFailedEventArgs>.
constexpr IID kIID_ActivatedHandler = {0xab54de2d, 0x97d9, 0x5528, {0xb6, 0xad, 0x10, 0x5a, 0xfe, 0x15, 0x65, 0x30}};
constexpr IID kIID_DismissedHandler = {0x61c2402f, 0x0ed0, 0x5a18, {0xab, 0x69, 0x59, 0xf4, 0xaa, 0x99, 0xa3, 0x68}};
constexpr IID kIID_FailedHandler = {0x95e3e803, 0xc969, 0x5e3a, {0x97, 0x53, 0xea, 0x2a, 0xd2, 0x2a, 0x9a, 0x33}};
constexpr IID kIID_IAgileObject = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

// combase.dll, loaded on first use (Windows 8+).
struct WinRt {
    using RoGetActivationFactoryFn = HRESULT(WINAPI *)(HSTRING_, REFIID, void **);
    using RoActivateInstanceFn = HRESULT(WINAPI *)(HSTRING_, IInspectable_ **);
    using WindowsCreateStringFn = HRESULT(WINAPI *)(const wchar_t *, UINT32, HSTRING_ *);
    using WindowsDeleteStringFn = HRESULT(WINAPI *)(HSTRING_);
    using WindowsGetStringRawBufferFn = const wchar_t *(WINAPI *)(HSTRING_, UINT32 *);

    HMODULE module = nullptr;
    RoGetActivationFactoryFn get_factory = nullptr;
    RoActivateInstanceFn activate = nullptr;
    WindowsCreateStringFn create_string = nullptr;
    WindowsDeleteStringFn delete_string = nullptr;
    WindowsGetStringRawBufferFn raw_buffer = nullptr;

    bool load() {
        module = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module == nullptr) {
            return false;
        }
        auto sym = [this](const char *name) { return reinterpret_cast<void *>(GetProcAddress(module, name)); };
        get_factory = reinterpret_cast<RoGetActivationFactoryFn>(sym("RoGetActivationFactory"));
        activate = reinterpret_cast<RoActivateInstanceFn>(sym("RoActivateInstance"));
        create_string = reinterpret_cast<WindowsCreateStringFn>(sym("WindowsCreateString"));
        delete_string = reinterpret_cast<WindowsDeleteStringFn>(sym("WindowsDeleteString"));
        raw_buffer = reinterpret_cast<WindowsGetStringRawBufferFn>(sym("WindowsGetStringRawBuffer"));
        return get_factory != nullptr && activate != nullptr && create_string != nullptr &&
               delete_string != nullptr && raw_buffer != nullptr;
    }
    ~WinRt() {
        if (module != nullptr) {
            FreeLibrary(module);
        }
    }
};

class HString {
  public:
    HString(const WinRt &rt, const std::wstring &s) : rt_(rt) {
        if (FAILED(rt_.create_string(s.c_str(), static_cast<UINT32>(s.size()), &h_))) {
            h_ = nullptr;
        }
    }
    ~HString() {
        if (h_ != nullptr) {
            rt_.delete_string(h_);
        }
    }
    HString(const HString &) = delete;
    HString &operator=(const HString &) = delete;
    HSTRING_ get() const { return h_; }

  private:
    const WinRt &rt_;
    HSTRING_ h_ = nullptr;
};

std::wstring xml_escape(const std::string &utf8) {
    std::wstring out;
    for (const wchar_t c : wide(utf8)) {
        switch (c) {
        case L'&': out += L"&amp;"; break;
        case L'<': out += L"&lt;"; break;
        case L'>': out += L"&gt;"; break;
        case L'"': out += L"&quot;"; break;
        case L'\'': out += L"&apos;"; break;
        default:
            if (c >= 0x20 || c == L'\t' || c == L'\n') {
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}

std::wstring toast_xml(const NotificationRequest &req) {
    std::wstring xml = L"<toast launch=\"vx:default\"";
    if (req.urgency == VX_NOTIFICATION_CRITICAL) {
        xml += L" duration=\"long\" scenario=\"urgent\"";
    }
    xml += L"><visual><binding template=\"ToastGeneric\"><text>";
    xml += xml_escape(req.title);
    xml += L"</text>";
    if (!req.body.empty()) {
        xml += L"<text>" + xml_escape(req.body) + L"</text>";
    }
    xml += L"</binding></visual>";
    if (!req.actions.empty()) {
        xml += L"<actions>";
        for (size_t i = 0; i < req.actions.size(); ++i) {
            xml += L"<action content=\"" + xml_escape(strip_access_keys(req.actions[i])) + L"\" arguments=\"vx:a" +
                   std::to_wstring(i) + L"\" activationType=\"foreground\"/>";
        }
        xml += L"</actions>";
    }
    if (req.urgency == VX_NOTIFICATION_LOW) {
        xml += L"<audio silent=\"true\"/>";
    }
    xml += L"</toast>";
    return xml;
}

void forget_toast(uint32_t id); // the worker drops its reference

// Event handler delegate; agile (called on a thread pool thread).
class ToastHandler final : public ITypedHandler_ {
  public:
    enum Kind { Activated, Dismissed, Failed };
    ToastHandler(const WinRt &rt, uint32_t id, Kind kind) : rt_(rt), id_(id), kind_(kind) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
        if (out == nullptr) {
            return E_POINTER;
        }
        const IID &mine = kind_ == Activated ? kIID_ActivatedHandler
                          : kind_ == Dismissed ? kIID_DismissedHandler
                                               : kIID_FailedHandler;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIID_IAgileObject) || IsEqualIID(riid, mine)) {
            *out = static_cast<ITypedHandler_ *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) {
            delete this;
        }
        return n;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IInspectable_ *, IInspectable_ *args) override {
        switch (kind_) {
        case Activated: {
            uint32_t type = VX_NOTIFICATION_EVENT_ACTIVATED;
            uint32_t index = 0;
            Com<IToastActivatedEventArgs_> a;
            HSTRING_ h = nullptr;
            if (args != nullptr && SUCCEEDED(args->QueryInterface(kIID_IToastActivatedEventArgs, a.put_void())) &&
                SUCCEEDED(a->get_Arguments(&h))) {
                UINT32 len = 0;
                const wchar_t *s = rt_.raw_buffer(h, &len);
                const std::wstring arg = s != nullptr ? std::wstring(s, len) : std::wstring();
                if (arg.size() == 5 && arg.compare(0, 4, L"vx:a") == 0 && arg[4] >= L'0' && arg[4] <= L'2') {
                    type = VX_NOTIFICATION_EVENT_ACTION;
                    index = static_cast<uint32_t>(arg[4] - L'0');
                }
                rt_.delete_string(h);
            }
            notification_emit(id_, type, index);
            break;
        }
        case Dismissed:
        case Failed:
            notification_emit(id_, kind_ == Dismissed ? VX_NOTIFICATION_EVENT_DISMISSED
                                                      : VX_NOTIFICATION_EVENT_FAILED,
                              0);
            forget_toast(id_);
            break;
        }
        return S_OK;
    }

  private:
    std::atomic<ULONG> refs_{1};
    const WinRt &rt_;
    uint32_t id_;
    Kind kind_;
};

// Registers the app id so toasts of an unpackaged app show its name.
void register_app_id(const AppInfo &info) {
    const std::wstring key = L"Software\\Classes\\AppUserModelId\\" + wide(info.id);
    HKEY h = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr) ==
        ERROR_SUCCESS) {
        const std::wstring name = wide(info.display_name);
        RegSetValueExW(h, L"DisplayName", 0, REG_SZ, reinterpret_cast<const BYTE *>(name.c_str()),
                       static_cast<DWORD>((name.size() + 1U) * sizeof(wchar_t)));
        RegCloseKey(h);
    }
}

// The toast worker: one thread in the multithreaded apartment, started on
// the first notification, asleep on a condition variable otherwise.
class ToastWorker {
  public:
    static ToastWorker &instance() {
        static ToastWorker w;
        return w;
    }

    void submit(std::function<void()> job) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!thread_.joinable()) {
            thread_ = std::thread([this] { run(); });
        }
        jobs_.push_back(std::move(job));
        cv_.notify_one();
    }

    // Worker thread only.
    bool ready() {
        if (!tried_) {
            tried_ = true;
            ready_ = start();
        }
        return ready_;
    }
    WinRt rt;
    Com<IToastNotifier_> notifier;
    Com<IToastNotificationFactory_> factory;
    std::map<uint32_t, Com<IToastNotification_>> shown;
    AppInfo app;

  private:
    ToastWorker() = default;
    ~ToastWorker() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            cv_.notify_one();
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool start() {
        if (!rt.load()) {
            return false;
        }
        register_app_id(app);
        Com<IToastNotificationManagerStatics_> statics;
        const HString manager_name(rt, L"Windows.UI.Notifications.ToastNotificationManager");
        const HString toast_name(rt, L"Windows.UI.Notifications.ToastNotification");
        const HString app_id(rt, wide(app.id));
        if (FAILED(rt.get_factory(manager_name.get(), kIID_IToastNotificationManagerStatics, statics.put_void())) ||
            FAILED(rt.get_factory(toast_name.get(), kIID_IToastNotificationFactory, factory.put_void())) ||
            FAILED(statics->CreateToastNotifierWithId(app_id.get(), notifier.put()))) {
            return false;
        }
        return true;
    }

    void run() {
        const ComApartment com(COINIT_MULTITHREADED);
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            cv_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
            if (stop_) {
                break;
            }
            std::function<void()> job = std::move(jobs_.front());
            jobs_.pop_front();
            lock.unlock();
            job();
            lock.lock();
        }
        lock.unlock();
        shown.clear();
        notifier.reset();
        factory.reset();
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> jobs_;
    std::thread thread_;
    bool stop_ = false;
    bool tried_ = false;
    bool ready_ = false;
};

void forget_toast(uint32_t id) {
    ToastWorker &w = ToastWorker::instance();
    try {
        w.submit([&w, id] { w.shown.erase(id); });
    } catch (const std::exception &) {
    }
}

void show_toast(ToastWorker &w, const NotificationRequest &req) {
    if (!w.ready()) {
        notification_emit(req.id, VX_NOTIFICATION_EVENT_FAILED, 0);
        return;
    }
    const HString doc_name(w.rt, L"Windows.Data.Xml.Dom.XmlDocument");
    Com<IInspectable_> doc;
    Com<IXmlDocumentIO_> io;
    Com<IInspectable_> content;
    Com<IToastNotification_> toast;
    const HString xml(w.rt, toast_xml(req));
    if (FAILED(w.rt.activate(doc_name.get(), doc.put())) ||
        FAILED(doc->QueryInterface(kIID_IXmlDocumentIO, io.put_void())) || FAILED(io->LoadXml(xml.get())) ||
        FAILED(doc->QueryInterface(kIID_IXmlDocument, content.put_void())) ||
        FAILED(w.factory->CreateToastNotification(content.get(), toast.put()))) {
        notification_emit(req.id, VX_NOTIFICATION_EVENT_FAILED, 0);
        return;
    }
    EventToken token{};
    for (auto kind : {ToastHandler::Activated, ToastHandler::Dismissed, ToastHandler::Failed}) {
        auto *handler = new (std::nothrow) ToastHandler(w.rt, req.id, kind);
        if (handler == nullptr) {
            continue;
        }
        if (kind == ToastHandler::Activated) {
            toast->add_Activated(handler, &token);
        } else if (kind == ToastHandler::Dismissed) {
            toast->add_Dismissed(handler, &token);
        } else {
            toast->add_Failed(handler, &token);
        }
        handler->Release(); // the toast holds its own reference
    }
    if (FAILED(w.notifier->Show(toast.get()))) {
        // Notifications turned off for the app or the system.
        notification_emit(req.id, VX_NOTIFICATION_EVENT_FAILED, 0);
        return;
    }
    w.shown[req.id] = std::move(toast);
}

} // namespace

vx_result platform_notification_show(const NotificationRequest &request) {
    ToastWorker &w = ToastWorker::instance();
    try {
        const AppInfo info = app_info(); // UI thread
        w.submit([&w, request, info] {
            if (w.app.id.empty()) {
                w.app = info;
            }
            try {
                show_toast(w, request);
            } catch (const std::bad_alloc &) {
                notification_emit(request.id, VX_NOTIFICATION_EVENT_FAILED, 0);
            }
        });
    } catch (const std::system_error &) {
        return VX_ERROR_PLATFORM;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

vx_result platform_notification_close(uint32_t id) {
    ToastWorker &w = ToastWorker::instance();
    try {
        w.submit([&w, id] {
            auto it = w.shown.find(id);
            if (it == w.shown.end()) {
                notification_emit(id, VX_NOTIFICATION_EVENT_DISMISSED, 0);
                return;
            }
            // Hide raises Dismissed (ApplicationHidden); report it in case
            // the toast had already left the screen.
            w.notifier->Hide(it->second.get());
            w.shown.erase(it);
            notification_emit(id, VX_NOTIFICATION_EVENT_DISMISSED, 0);
        });
    } catch (const std::system_error &) {
        return VX_ERROR_PLATFORM;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

} // namespace vexel::window::desktop

#endif // _WIN32
