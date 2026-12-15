// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Phase 5 on a real Windows desktop (vexel-window only, Layer 1):
//
//   - Owned windows: GWLP_HWNDPARENT follows vx_window_set_owner.
//   - Dialogs: IFileOpenDialog / IFileSaveDialog / folder picker shown on
//     their own thread, found by title and cancelled; TaskDialogIndirect and
//     the MessageBoxW fallback answered by button id. The parent window is
//     disabled while a dialog is open.
//   - Tray: Shell_NotifyIconW; activation and a menu choice through the
//     icon's real window messages (vx_tray_simulate).
//   - Toasts: shown and closed (the outcome depends on the machine's
//     notification settings, so it is reported, not gated).
//   - OLE drag and drop with real mouse input (SendInput from a helper
//     thread while DoDragDrop runs): between two windows of the app (copy,
//     refused); out of the app to a window of a "foreign app" (a separate
//     thread with its own raw IDropTarget that reads CF_HDROP and
//     CF_UNICODETEXT); into the app from that foreign app's own DoDragDrop.
//
// Input only ever goes to this test's own windows: every press is checked
// against WindowFromPoint first.

#include <vexel/desktop.h>
#include <vexel/window.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const std::string &what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok) {
        ++g_failures;
    }
}

void note(const std::string &what) {
    std::printf("NOTE  %s\n", what.c_str());
    std::fflush(stdout);
}

std::wstring wide(const std::string &s) {
    if (s.empty()) {
        return std::wstring();
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(const wchar_t *s, size_t n) {
    if (n == 0) {
        return std::string();
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), out.data(), len, nullptr, nullptr);
    return out;
}

// ---- the app's windows ----------------------------------------------------------

struct Recorder {
    std::vector<vx_event> events;
    uint32_t answer = VX_DRAG_ACTION_COPY;
    std::string text;
    std::vector<std::string> files;
    std::function<void(const vx_event &)> on_press; // runs inside the callback
};

bool on_event(const vx_event *ev, void *userdata) {
    auto *r = static_cast<Recorder *>(userdata);
    r->events.push_back(*ev);
    if (ev->type == VX_EVENT_DRAG_ENTER || ev->type == VX_EVENT_DRAG_OVER) {
        vx_window_set_drop_action(ev->window, r->answer);
    }
    if (ev->type == VX_EVENT_DROP) {
        char buf[512];
        vx_drag_get_text(ev->window, buf, sizeof(buf));
        r->text = buf;
        r->files.clear();
        for (uint32_t i = 0; i < vx_drag_get_file_count(ev->window); ++i) {
            vx_drag_get_file(ev->window, i, buf, sizeof(buf));
            r->files.emplace_back(buf);
        }
    }
    if (ev->type == VX_EVENT_MOUSE_BUTTON && ev->data.mouse.pressed && r->on_press) {
        auto fn = std::move(r->on_press);
        r->on_press = nullptr;
        fn(*ev);
    }
    return true;
}

size_t count(const Recorder &r, uint32_t type) {
    size_t n = 0;
    for (const vx_event &e : r.events) {
        n += e.type == type ? 1U : 0U;
    }
    return n;
}

const vx_event *last(const Recorder &r, uint32_t type) {
    for (auto it = r.events.rbegin(); it != r.events.rend(); ++it) {
        if (it->type == type) {
            return &*it;
        }
    }
    return nullptr;
}

HWND hwnd_of(vx_window *w) {
    vx_surface_desc s{};
    s.struct_size = sizeof(s);
    vx_window_get_surface(w, &s);
    return static_cast<HWND>(s.native_window);
}

vx_window *open_window(const char *title, Recorder *rec, int x, int y, vx_window *owner = nullptr) {
    vx_window_desc d{};
    d.struct_size = sizeof(d);
    d.title = title;
    d.width = 300;
    d.height = 200;
    d.owner = owner;
    vx_window *w = nullptr;
    if (vx_window_create(&d, &w) != VX_OK) {
        return nullptr;
    }
    vx_window_set_event_callback(w, on_event, rec);
    vx_window_show(w);
    SetWindowPos(hwnd_of(w), HWND_TOP, x, y, 0, 0, SWP_NOSIZE | SWP_SHOWWINDOW);
    return w;
}

POINT client_center(HWND hwnd) {
    RECT r{};
    GetClientRect(hwnd, &r);
    POINT p{(r.right - r.left) / 2, (r.bottom - r.top) / 2};
    ClientToScreen(hwnd, &p);
    return p;
}

bool pump_until(const std::function<bool()> &done, int ms = 5000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        vx_wait_events(5);
        if (done()) {
            return true;
        }
    }
    return done();
}

void pump_for(int ms) {
    pump_until([] { return false; }, ms);
}

// ---- synthetic mouse input from a helper thread ------------------------------------

INPUT mouse_input(int x, int y, DWORD flags) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = std::max(2, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    const int vh = std::max(2, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = static_cast<LONG>((static_cast<long long>(x - vx) * 65535LL + (vw - 1) / 2) / (vw - 1));
    in.mi.dy = static_cast<LONG>((static_cast<long long>(y - vy) * 65535LL + (vh - 1) / 2) / (vh - 1));
    in.mi.dwFlags = flags | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE;
    return in;
}

void send_mouse(int x, int y, DWORD flags) {
    INPUT in = mouse_input(x, y, flags);
    SendInput(1, &in, sizeof(INPUT));
}

// Press at `from` (only if one of `own` is the window there), glide to `to`
// and release. Runs on its own thread so the UI thread can sit in
// DoDragDrop. `refused` is set when the press would land elsewhere.
std::thread gesture(POINT from, POINT to, std::vector<HWND> own, std::atomic<bool> *done, std::atomic<bool> *refused) {
    return std::thread([from, to, own, done, refused] {
        send_mouse(from.x, from.y, 0);
        Sleep(120);
        const HWND under = GetAncestor(WindowFromPoint(from), GA_ROOT);
        if (std::find(own.begin(), own.end(), under) == own.end()) {
            refused->store(true);
            done->store(true);
            return;
        }
        send_mouse(from.x, from.y, MOUSEEVENTF_LEFTDOWN);
        Sleep(250);
        for (int i = 1; i <= 16; ++i) {
            send_mouse(from.x + (to.x - from.x) * i / 16, from.y + (to.y - from.y) * i / 16, 0);
            Sleep(40);
        }
        Sleep(250);
        send_mouse(to.x, to.y, 0);
        Sleep(150);
        send_mouse(to.x, to.y, MOUSEEVENTF_LEFTUP);
        Sleep(100);
        done->store(true);
    });
}

// ---- the "foreign app": raw OLE on its own thread -----------------------------------

class ForeignData final : public IDataObject {
  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
        if (out == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDataObject)) {
            *out = static_cast<IDataObject *>(this);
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
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC *fe, STGMEDIUM *medium) override {
        if (QueryGetData(fe) != S_OK) {
            return DV_E_FORMATETC;
        }
        medium->tymed = TYMED_HGLOBAL;
        medium->pUnkForRelease = nullptr;
        if (fe->cfFormat == CF_UNICODETEXT) {
            const std::wstring t = L"from the foreign app \u00e9";
            medium->hGlobal = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t));
            std::memcpy(GlobalLock(medium->hGlobal), t.c_str(), (t.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(medium->hGlobal);
            return S_OK;
        }
        const std::wstring list = std::wstring(L"C:\\vexel test\\one.txt") + L'\0' + L"C:\\two.txt" + L'\0' + L'\0';
        const size_t bytes = sizeof(DROPFILES) + list.size() * sizeof(wchar_t);
        medium->hGlobal = GlobalAlloc(GHND, bytes);
        auto *df = static_cast<DROPFILES *>(GlobalLock(medium->hGlobal));
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        std::memcpy(reinterpret_cast<char *>(df) + sizeof(DROPFILES), list.data(), list.size() * sizeof(wchar_t));
        GlobalUnlock(medium->hGlobal);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *fe) override {
        if (fe == nullptr || (fe->tymed & TYMED_HGLOBAL) == 0 || fe->dwAspect != DVASPECT_CONTENT) {
            return DV_E_FORMATETC;
        }
        return fe->cfFormat == CF_UNICODETEXT || fe->cfFormat == CF_HDROP ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *out) override {
        if (out != nullptr) {
            out->ptd = nullptr;
        }
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC *, STGMEDIUM *, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC **out) override {
        if (direction != DATADIR_GET) {
            return E_NOTIMPL;
        }
        FORMATETC f[2] = {{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
                          {CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}};
        return SHCreateStdEnumFmtEtc(2, f, out);
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override { return OLE_E_ADVISENOTSUPPORTED; }

  private:
    std::atomic<ULONG> refs_{1};
};

class ForeignSource final : public IDropSource {
  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
        if (out == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropSource)) {
            *out = static_cast<IDropSource *>(this);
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
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override {
        if (escape != FALSE) {
            return DRAGDROP_S_CANCEL;
        }
        return (keys & MK_LBUTTON) == 0 ? DRAGDROP_S_DROP : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

  private:
    std::atomic<ULONG> refs_{1};
};

struct ForeignState {
    std::mutex mutex;
    int enters = 0;
    bool dropped = false;
    std::string text;
    std::vector<std::string> files;
    bool drag_done = false;
    HRESULT drag_result = E_FAIL;
    DWORD drag_effect = 0;
};

ForeignState g_foreign;

class ForeignTarget final : public IDropTarget {
  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
        if (out == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropTarget)) {
            *out = static_cast<IDropTarget *>(this);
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
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject *, DWORD, POINTL, DWORD *effect) override {
        std::lock_guard<std::mutex> lock(g_foreign.mutex);
        ++g_foreign.enters;
        *effect &= DROPEFFECT_COPY;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD *effect) override {
        *effect &= DROPEFFECT_COPY;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject *data, DWORD, POINTL, DWORD *effect) override {
        std::lock_guard<std::mutex> lock(g_foreign.mutex);
        FORMATETC fe{CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM m{};
        if (SUCCEEDED(data->GetData(&fe, &m))) {
            const auto *t = static_cast<const wchar_t *>(GlobalLock(m.hGlobal));
            g_foreign.text = narrow(t, wcslen(t));
            GlobalUnlock(m.hGlobal);
            ReleaseStgMedium(&m);
        }
        fe.cfFormat = CF_HDROP;
        m = STGMEDIUM{};
        if (SUCCEEDED(data->GetData(&fe, &m))) {
            auto drop = static_cast<HDROP>(GlobalLock(m.hGlobal));
            const UINT n = DragQueryFileW(drop, 0xFFFFFFFFU, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                wchar_t path[MAX_PATH] = {};
                DragQueryFileW(drop, i, path, MAX_PATH);
                g_foreign.files.push_back(narrow(path, wcslen(path)));
            }
            GlobalUnlock(m.hGlobal);
            ReleaseStgMedium(&m);
        }
        g_foreign.dropped = true;
        *effect &= DROPEFFECT_COPY;
        return S_OK;
    }

  private:
    std::atomic<ULONG> refs_{1};
};

LRESULT CALLBACK foreign_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_LBUTTONDOWN && GetPropW(hwnd, L"VexelTestSource") != nullptr) {
        auto *data = new ForeignData();
        auto *source = new ForeignSource();
        DWORD effect = 0;
        const HRESULT hr = DoDragDrop(data, source, DROPEFFECT_COPY | DROPEFFECT_MOVE, &effect);
        source->Release();
        data->Release();
        std::lock_guard<std::mutex> lock(g_foreign.mutex);
        g_foreign.drag_done = true;
        g_foreign.drag_result = hr;
        g_foreign.drag_effect = effect;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

struct ForeignApp {
    std::thread thread;
    std::atomic<DWORD> thread_id{0};
    std::atomic<HWND> source{nullptr};
    std::atomic<HWND> target{nullptr};

    void start(int tx, int ty, int sx, int sy) {
        thread = std::thread([this, tx, ty, sx, sy] {
            OleInitialize(nullptr);
            WNDCLASSW wc{};
            wc.lpfnWndProc = foreign_proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"VexelTestForeign";
            wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH));
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassW(&wc);
            HWND t = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Foreign target",
                                     WS_POPUP | WS_VISIBLE | WS_BORDER, tx, ty, 300, 200, nullptr, nullptr,
                                     wc.hInstance, nullptr);
            HWND s = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Foreign source",
                                     WS_POPUP | WS_VISIBLE | WS_BORDER, sx, sy, 300, 150, nullptr, nullptr,
                                     wc.hInstance, nullptr);
            SetPropW(s, L"VexelTestSource", reinterpret_cast<HANDLE>(static_cast<INT_PTR>(1)));
            auto *drop_target = new ForeignTarget();
            RegisterDragDrop(t, drop_target);
            drop_target->Release(); // RegisterDragDrop holds it
            target.store(t);
            source.store(s);
            thread_id.store(GetCurrentThreadId());
            MSG m;
            while (GetMessageW(&m, nullptr, 0, 0) > 0) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            RevokeDragDrop(t);
            RemovePropW(s, L"VexelTestSource");
            DestroyWindow(s);
            DestroyWindow(t);
            OleUninitialize();
        });
        while (thread_id.load() == 0) {
            Sleep(5);
        }
    }
    void stop() {
        PostThreadMessageW(thread_id.load(), WM_QUIT, 0, 0);
        thread.join();
    }
};

// ---- owned windows ----------------------------------------------------------------

void test_owner(vx_window *a) {
    Recorder rt;
    vx_window *tool = open_window("Tool", &rt, 40, 260, a);
    check(tool != nullptr, "owned window created");
    if (tool == nullptr) {
        return;
    }
    const HWND th = hwnd_of(tool);
    check(reinterpret_cast<HWND>(GetWindowLongPtrW(th, GWLP_HWNDPARENT)) == hwnd_of(a),
          "owner sets GWLP_HWNDPARENT");
    check((GetWindowLongPtrW(th, GWL_EXSTYLE) & WS_EX_APPWINDOW) == 0, "owned: no taskbar button of its own");
    vx_window_set_owner(tool, nullptr);
    check(GetWindowLongPtrW(th, GWLP_HWNDPARENT) == 0, "clearing the owner clears GWLP_HWNDPARENT");
    vx_window_set_owner(tool, a);
    check(reinterpret_cast<HWND>(GetWindowLongPtrW(th, GWLP_HWNDPARENT)) == hwnd_of(a), "owned again");
    vx_window_destroy(tool);
    pump_for(30);
}

// ---- dialogs -----------------------------------------------------------------------

struct DialogResult {
    bool called = false;
    vx_result status = VX_OK;
    std::string backend;
    uint32_t button = 0;
};

void on_dialog(const vx_dialog_result *r, void *userdata) {
    auto *out = static_cast<DialogResult *>(userdata);
    out->called = true;
    out->status = r->status;
    out->backend = r->backend != nullptr ? r->backend : "";
    out->button = r->button;
}

HWND find_own_window(const std::wstring &title) {
    struct Find {
        std::wstring title;
        HWND found = nullptr;
    } f{title, nullptr};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto *find = reinterpret_cast<Find *>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            wchar_t text[256] = {};
            GetWindowTextW(hwnd, text, 256);
            if (pid == GetCurrentProcessId() && find->title == text && IsWindowVisible(hwnd)) {
                find->found = hwnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&f));
    return f.found;
}

HWND wait_for_window(const std::wstring &title) {
    HWND found = nullptr;
    pump_until([&] { return (found = find_own_window(title)) != nullptr; }, 15000);
    return found;
}

void test_dialogs(vx_window *parent) {
    const HWND ph = hwnd_of(parent);
    struct FileCase {
        uint32_t kind;
        const char *title;
    };
    for (const FileCase &c : {FileCase{VX_FILE_DIALOG_OPEN, "Vexel test open"},
                              FileCase{VX_FILE_DIALOG_SAVE, "Vexel test save"},
                              FileCase{VX_FILE_DIALOG_FOLDER, "Vexel test folder"}}) {
        const vx_file_filter filters[] = {{"Text", "*.txt"}, {"All", "*.*"}};
        vx_file_dialog_desc d{};
        d.struct_size = sizeof(d);
        d.kind = c.kind;
        d.parent = parent;
        d.title = c.title;
        d.file_name = "untitled.txt";
        d.filters = filters;
        d.filter_count = 2;
        DialogResult r;
        check(vx_file_dialog_show(&d, on_dialog, &r) == VX_OK, std::string(c.title) + ": shown");
        const HWND dlg = wait_for_window(wide(c.title));
        check(dlg != nullptr, std::string(c.title) + ": the dialog window is up (own thread, UI thread free)");
        check(IsWindowEnabled(ph) == FALSE, "the parent is disabled while it is open");
        check(vx_dialog_pending_count() == 1, "one dialog pending");
        if (dlg != nullptr) {
            PostMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
        }
        check(pump_until([&] { return r.called; }, 10000), "cancelled dialog reports");
        check(r.status == VX_ERROR_CANCELLED && r.backend == "ifiledialog",
              "status VX_ERROR_CANCELLED from ifiledialog (" + r.backend + ")");
        check(IsWindowEnabled(ph) != FALSE, "the parent is enabled again");
    }

    // TaskDialogIndirect, then the MessageBoxW fallback.
    vx_message_box_desc m{};
    m.struct_size = sizeof(m);
    m.parent = parent;
    m.title = "Vexel test box";
    m.message = "Save changes?";
    m.detail = "Your edits are not saved.";
    m.icon = VX_MESSAGE_QUESTION;
    m.buttons = VX_MESSAGE_BUTTONS_YES_NO_CANCEL;
    DialogResult r;
    check(vx_message_box_show(&m, on_dialog, &r) == VX_OK, "task dialog shown");
    HWND box = wait_for_window(L"Vexel test box");
    check(box != nullptr, "task dialog window is up");
    if (box != nullptr) {
        PostMessageW(box, TDM_CLICK_BUTTON, IDNO, 0);
    }
    check(pump_until([&] { return r.called; }, 10000), "task dialog answered");
    check(r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_NO && r.backend == "taskdialog",
          "No pressed, backend taskdialog (" + r.backend + ")");

    _putenv_s("VEXEL_TASKDIALOG", "0");
    m.buttons = VX_MESSAGE_BUTTONS_YES_NO;
    r = DialogResult{};
    check(vx_message_box_show(&m, on_dialog, &r) == VX_OK, "message box shown");
    box = wait_for_window(L"Vexel test box");
    check(box != nullptr, "MessageBoxW window is up");
    if (box != nullptr) {
        PostMessageW(box, WM_COMMAND, IDYES, 0);
    }
    check(pump_until([&] { return r.called; }, 10000), "message box answered");
    check(r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_YES && r.backend == "messagebox",
          "Yes pressed, backend messagebox (" + r.backend + ")");
    _putenv_s("VEXEL_TASKDIALOG", "");
    check(vx_dialog_pending_count() == 0, "no dialog pending");
}

// ---- tray and toasts ------------------------------------------------------------------

struct TrayLog {
    std::vector<vx_tray_event> events;
};

void on_tray(const vx_tray_event *ev, void *userdata) { static_cast<TrayLog *>(userdata)->events.push_back(*ev); }

void test_tray() {
    static uint8_t px[32 * 32 * 4];
    for (size_t i = 0; i < sizeof(px); i += 4) {
        px[i] = 0x20;
        px[i + 1] = 0x90;
        px[i + 2] = 0xE0;
        px[i + 3] = 0xFF;
    }
    TrayLog log;
    vx_tray_desc td{};
    td.struct_size = sizeof(td);
    td.tooltip = "VexelUI test tray";
    td.icon = vx_icon_image{32, 32, 32 * 4, px};
    td.callback = on_tray;
    td.userdata = &log;
    vx_tray *tray = nullptr;
    check(vx_tray_create(&td, &tray) == VX_OK && tray != nullptr, "tray icon created (Shell_NotifyIconW)");
    if (tray == nullptr) {
        return;
    }
    const vx_tray_menu_item items[] = {{1, 0, "&Open", 0},
                                       {2, 0, nullptr, VX_TRAY_ITEM_SEPARATOR},
                                       {3, 0, "&Quit", 0},
                                       {4, 0, "Off", VX_TRAY_ITEM_DISABLED}};
    check(vx_tray_set_menu(tray, items, 4) == VX_OK, "menu set");
    pump_for(100);
    const uint32_t status = vx_tray_get_status(tray);
    if (status != VX_TRAY_STATUS_VISIBLE) {
        note("no taskbar notification area on this desktop: the icon waits (status " + std::to_string(status) + ")");
    }
    check(vx_tray_simulate(tray, VX_TRAY_EVENT_ACTIVATE, 0) == VX_OK, "simulate activate");
    check(vx_tray_simulate(tray, VX_TRAY_EVENT_MENU_ITEM, 3) == VX_OK, "simulate menu item");
    check(vx_tray_simulate(tray, VX_TRAY_EVENT_MENU_ITEM, 4) == VX_ERROR_INVALID_STATE, "disabled item refused");
    check(pump_until([&] { return log.events.size() >= 2; }), "tray events arrive on the UI thread");
    bool activated = false;
    bool chose = false;
    for (const vx_tray_event &e : log.events) {
        activated = activated || e.type == VX_TRAY_EVENT_ACTIVATE;
        chose = chose || (e.type == VX_TRAY_EVENT_MENU_ITEM && e.item_id == 3);
    }
    check(activated && chose, "ACTIVATE and MENU_ITEM 3");
    check(vx_tray_set_tooltip(tray, "Renamed") == VX_OK, "tooltip changed");
    check(vx_tray_set_icon(tray, &td.icon) == VX_OK, "icon changed");
    vx_tray_destroy(tray);
    check(vx_tray_count() == 0, "tray destroyed");
}

struct NotificationLog {
    std::vector<vx_notification_event> events;
};

void on_notification(const vx_notification_event *ev, void *userdata) {
    static_cast<NotificationLog *>(userdata)->events.push_back(*ev);
}

void test_toast() {
    NotificationLog log;
    const char *const actions[] = {"Reply", "Archive"};
    vx_notification_desc nd{};
    nd.struct_size = sizeof(nd);
    nd.title = "VexelUI test";
    nd.body = "A toast from the Phase 5 test";
    nd.actions = actions;
    nd.action_count = 2;
    nd.callback = on_notification;
    nd.userdata = &log;
    uint32_t id = 0;
    check(vx_notification_show(&nd, &id) == VX_OK && id != 0, "toast shown");
    pump_for(1500);
    check(vx_notification_close(id) == VX_OK, "toast closed");
    pump_until([&] { return !log.events.empty(); }, 3000);
    if (log.events.empty()) {
        note("no toast event (the toast was removed from the Action Center)");
    } else {
        note("toast event type " + std::to_string(log.events.back().type) +
             (log.events.back().type == VX_NOTIFICATION_EVENT_FAILED ? " (notifications are off on this machine)"
                                                                     : ""));
        check(log.events.back().id == id, "the event carries the toast's id");
    }
}

// ---- drag and drop ------------------------------------------------------------------------

void test_drag(vx_window *a, Recorder &ra, vx_window *b, Recorder &rb, ForeignApp &foreign) {
    const char *files[] = {"C:\\vexel test\\a.txt", "C:\\\xC3\xA9t\xC3\xA9.png"};
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text = "hello win32";
    data.text_length = SIZE_MAX;
    data.files = files;
    data.file_count = 2;
    const POINT pa = client_center(hwnd_of(a));
    const POINT pb = client_center(hwnd_of(b));
    const POINT pt = client_center(foreign.target.load());
    const POINT ps = client_center(foreign.source.load());
    const std::vector<HWND> own = {hwnd_of(a), hwnd_of(b), foreign.source.load(), foreign.target.load()};

    vx_result start_result = VX_ERROR_INVALID_STATE;
    auto arm = [&] {
        ra.on_press = [&](const vx_event &ev) {
            // DoDragDrop: returns when the drag ended.
            start_result = vx_window_start_drag(ev.window, &data, VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE);
        };
    };

    for (const uint32_t answer : {static_cast<uint32_t>(VX_DRAG_ACTION_COPY), static_cast<uint32_t>(VX_DRAG_ACTION_NONE)}) {
        const std::string name = answer != 0U ? "copy" : "refused";
        ra.events.clear();
        rb.events.clear();
        rb.answer = answer;
        rb.text.clear();
        rb.files.clear();
        arm();
        std::atomic<bool> done{false};
        std::atomic<bool> refused{false};
        std::thread t = gesture(pa, pb, own, &done, &refused);
        pump_until([&] { return done.load() && count(ra, VX_EVENT_DRAG_FINISHED) > 0; }, 10000);
        t.join();
        if (refused.load()) {
            check(false, "A -> B: another window covers A; nothing was pressed");
            ra.on_press = nullptr;
            continue;
        }
        check(start_result == VX_OK, "A -> B (" + name + "): DoDragDrop ran");
        check(count(rb, VX_EVENT_DRAG_ENTER) >= 1, "B sees DRAG_ENTER during the modal drag loop");
        const vx_event *en = last(rb, VX_EVENT_DRAG_ENTER);
        check(en != nullptr && en->data.drag.from_self &&
                  en->data.drag.formats == (VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES),
              "DRAG_ENTER: from this process, CF_HDROP and CF_UNICODETEXT");
        const vx_event *fin = last(ra, VX_EVENT_DRAG_FINISHED);
        check(fin != nullptr && fin->data.drag.action == answer, "A's DRAG_FINISHED carries B's answer: " + name);
        if (answer != 0U) {
            check(rb.text == "hello win32", "B read the text");
            check(rb.files.size() == 2 && rb.files[0] == "C:\\vexel test\\a.txt" && rb.files[1] == files[1],
                  "B read the files (spaces, UTF-8)");
        } else {
            check(count(rb, VX_EVENT_DROP) == 0, "refused: no DROP");
        }
        pump_for(100);
    }

    // Out of the app: A -> the foreign app's IDropTarget.
    ra.events.clear();
    arm();
    {
        std::atomic<bool> done{false};
        std::atomic<bool> refused{false};
        std::thread t = gesture(pa, pt, own, &done, &refused);
        pump_until([&] { return done.load() && count(ra, VX_EVENT_DRAG_FINISHED) > 0; }, 10000);
        t.join();
        std::lock_guard<std::mutex> lock(g_foreign.mutex);
        check(!refused.load() && g_foreign.enters >= 1 && g_foreign.dropped, "the foreign app received the drop");
        check(g_foreign.text == "hello win32", "it read CF_UNICODETEXT: " + g_foreign.text);
        check(g_foreign.files.size() == 2 && g_foreign.files[0] == "C:\\vexel test\\a.txt",
              "it read CF_HDROP");
        const vx_event *fin = last(ra, VX_EVENT_DRAG_FINISHED);
        check(fin != nullptr && fin->data.drag.action == VX_DRAG_ACTION_COPY, "A's drag finished with copy");
    }

    // Into the app: the foreign app's own DoDragDrop onto B.
    rb.events.clear();
    rb.answer = VX_DRAG_ACTION_COPY;
    rb.text.clear();
    rb.files.clear();
    {
        std::atomic<bool> done{false};
        std::atomic<bool> refused{false};
        std::thread t = gesture(ps, pb, own, &done, &refused);
        pump_until([&] {
            std::lock_guard<std::mutex> lock(g_foreign.mutex);
            return done.load() && g_foreign.drag_done;
        }, 10000);
        t.join();
        pump_for(100);
        std::lock_guard<std::mutex> lock(g_foreign.mutex);
        check(!refused.load() && g_foreign.drag_done && g_foreign.drag_result == DRAGDROP_S_DROP,
              "the foreign DoDragDrop dropped");
        check(g_foreign.drag_effect == DROPEFFECT_COPY, "with the effect B answered (copy)");
    }
    const vx_event *en = last(rb, VX_EVENT_DRAG_ENTER);
    check(en != nullptr && !en->data.drag.from_self &&
              en->data.drag.formats == (VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES) &&
              en->data.drag.actions == (VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE),
          "DRAG_ENTER: from another app, text and files, copy and move");
    check(count(rb, VX_EVENT_DROP) == 1, "B gets one DROP");
    check(rb.text == "from the foreign app \xC3\xA9", "B read the foreign text: " + rb.text);
    check(rb.files.size() == 2 && rb.files[0] == "C:\\vexel test\\one.txt" && rb.files[1] == "C:\\two.txt",
          "B read the foreign files");
}

} // namespace

int main() {
    if (std::strcmp(vx_window_backend_name(), "win32") != 0) {
        std::puts("SKIP  not the Win32 backend");
        return 77;
    }
    check(vx_desktop_set_app_info("dev.vexelui.DesktopTestWin32", "VexelUI desktop test") == VX_OK, "app info");
    Recorder ra;
    Recorder rb;
    vx_window *a = open_window("Vexel source A", &ra, 20, 20);
    vx_window *b = open_window("Vexel target B", &rb, 340, 20);
    if (a == nullptr || b == nullptr) {
        std::puts("FAIL  could not open windows");
        return 1;
    }
    check(vx_window_set_drop_target(b, VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES) == VX_OK,
          "B registered as an OLE drop target");
    ForeignApp foreign;
    foreign.start(660, 20, 660, 260);
    pump_for(500);

    test_owner(a);
    test_tray();
    test_toast();
    test_dialogs(a);
    test_drag(a, ra, b, rb, foreign);

    foreign.stop();
    vx_window_destroy(a);
    vx_window_destroy(b);
    vx_poll_events();
    std::printf("%d check(s) failed\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
