// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-window drag and drop on Win32 (OLE).
//
// Target: each window with vx_window_set_drop_target() registers an
// IDropTarget. DragEnter/DragOver/DragLeave/Drop become VX_EVENT_DRAG_* and
// the effect returned to OLE is the app's latest answer
// (vx_window_set_drop_action). When another process drives the drag, OLE
// calls us from our own message loop; the answer to one DragOver is seen at
// the next one, exactly like XDND status messages.
//
// Source: vx_window_start_drag() runs DoDragDrop, which owns the thread until
// the drag ends. While it runs, EventLoop::modal_drag_depth > 0 and every
// queued event is dispatched right away (dispatch_nested), so the app's
// callback keeps answering drags over its own windows and keeps painting.
//
// OLE is initialised lazily on the UI thread (OleInitialize, single
// threaded apartment) the first time either side is used.

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include "window_impl.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace vexel::window {

namespace {

bool g_ole_ready = false;

bool ensure_ole() {
    if (!g_ole_ready) {
        const HRESULT hr = OleInitialize(nullptr);
        // RPC_E_CHANGED_MODE: the thread is a multithreaded apartment, where
        // OLE drag and drop cannot work.
        g_ole_ready = SUCCEEDED(hr);
    }
    return g_ole_ready;
}

std::wstring to_wide(const std::string &utf8) {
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

std::string from_wide(const wchar_t *text, size_t length) {
    return utf16_to_utf8(reinterpret_cast<const char16_t *>(text), length);
}

uint32_t key_modifiers(DWORD key_state) {
    uint32_t m = 0;
    if ((key_state & MK_SHIFT) != 0U) {
        m |= VX_MOD_SHIFT;
    }
    if ((key_state & MK_CONTROL) != 0U) {
        m |= VX_MOD_CTRL;
    }
    if ((key_state & MK_ALT) != 0U) {
        m |= VX_MOD_ALT;
    }
    return m;
}

// DROPEFFECT_COPY/MOVE/LINK have the same bit values as VX_DRAG_ACTION_*.
uint32_t actions_from_effect(DWORD effect) {
    return static_cast<uint32_t>(effect) & (VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE | VX_DRAG_ACTION_LINK);
}

uint32_t formats_of(IDataObject *data) {
    uint32_t formats = 0;
    FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if (data->QueryGetData(&fe) == S_OK) {
        formats |= VX_DRAG_FORMAT_FILES;
    }
    fe.cfFormat = CF_UNICODETEXT;
    if (data->QueryGetData(&fe) == S_OK) {
        formats |= VX_DRAG_FORMAT_TEXT;
    }
    return formats;
}

void read_data(IDataObject *data, uint32_t formats, DragPayload &out) {
    STGMEDIUM medium{};
    FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if ((formats & VX_DRAG_FORMAT_FILES) != 0U && SUCCEEDED(data->GetData(&fe, &medium))) {
        if (auto drop = static_cast<HDROP>(GlobalLock(medium.hGlobal)); drop != nullptr) {
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFFU, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                std::wstring path(len + 1U, L'\0');
                DragQueryFileW(drop, i, path.data(), len + 1U);
                path.resize(len);
                if (!path.empty()) {
                    out.files.push_back(from_wide(path.data(), path.size()));
                }
            }
            GlobalUnlock(medium.hGlobal);
        }
        ReleaseStgMedium(&medium);
    }
    fe.cfFormat = CF_UNICODETEXT;
    medium = STGMEDIUM{};
    if ((formats & VX_DRAG_FORMAT_TEXT) != 0U && SUCCEEDED(data->GetData(&fe, &medium))) {
        if (auto *text = static_cast<const wchar_t *>(GlobalLock(medium.hGlobal)); text != nullptr) {
            const size_t cap = GlobalSize(medium.hGlobal) / sizeof(wchar_t);
            size_t len = 0;
            while (len < cap && text[len] != L'\0') {
                ++len;
            }
            out.text = from_wide(text, len);
            out.has_text = true;
            GlobalUnlock(medium.hGlobal);
        }
        ReleaseStgMedium(&medium);
    }
}

// ---- IDropTarget ------------------------------------------------------------
//
// COM objects own themselves through their reference count (the standard
// COM lifetime rule); each is created with its count at 1 and handed to the
// one holder that releases it.

class DropTarget final : public IDropTarget {
  public:
    DropTarget(HWND hwnd, vx_window *window) : hwnd_(hwnd), window_(window) {}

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

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject *data, DWORD key_state, POINTL pt, DWORD *effect) override {
        if (effect == nullptr || data == nullptr) {
            return E_INVALIDARG;
        }
        formats_ = formats_of(data);
        allowed_ = actions_from_effect(*effect);
        *effect = post_drag(window_, VX_EVENT_DRAG_ENTER, to_client(pt), formats_, allowed_,
                            key_modifiers(key_state));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD key_state, POINTL pt, DWORD *effect) override {
        if (effect == nullptr) {
            return E_INVALIDARG;
        }
        allowed_ = actions_from_effect(*effect);
        window_->drag_allowed = allowed_;
        *effect = post_drag(window_, VX_EVENT_DRAG_OVER, to_client(pt), formats_, allowed_,
                            key_modifiers(key_state));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        post_drag(window_, VX_EVENT_DRAG_LEAVE, vx_point{0.0f, 0.0f}, formats_, allowed_, 0);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject *data, DWORD key_state, POINTL pt, DWORD *effect) override {
        if (effect == nullptr || data == nullptr) {
            return E_INVALIDARG;
        }
        allowed_ = actions_from_effect(*effect);
        DragPayload payload;
        const uint32_t usable = formats_ & window_->drop_formats;
        if (effective_drop_action(*window_) != VX_DRAG_ACTION_NONE) {
            try {
                read_data(data, usable, payload);
            } catch (const std::bad_alloc &) {
                payload = DragPayload{};
            }
        }
        *effect = post_drop(window_, to_client(pt), std::move(payload), allowed_, key_modifiers(key_state));
        return S_OK;
    }

  private:
    vx_point to_client(POINTL pt) const {
        POINT p{pt.x, pt.y};
        ScreenToClient(hwnd_, &p);
        const float s = window_->dpi_scale > 0.0f ? window_->dpi_scale : 1.0f;
        return vx_point{static_cast<float>(p.x) / s, static_cast<float>(p.y) / s};
    }

    std::atomic<ULONG> refs_{1};
    HWND hwnd_;
    vx_window *window_;
    uint32_t formats_ = 0;
    uint32_t allowed_ = 0;
};

// ---- IDropSource ------------------------------------------------------------

class DropSource final : public IDropSource {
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

    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD key_state) override {
        // Keep the app responsive while OLE owns the thread.
        dispatch_nested();
        if (escape != FALSE || cancelled_) {
            return DRAGDROP_S_CANCEL;
        }
        if ((key_state & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0U) {
            return DRAGDROP_S_DROP;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

    void cancel() { cancelled_ = true; }

  private:
    std::atomic<ULONG> refs_{1};
    bool cancelled_ = false;
};

// ---- IDataObject ------------------------------------------------------------

HGLOBAL make_hdrop(const std::vector<std::string> &files) {
    std::wstring list;
    for (const std::string &f : files) {
        std::wstring w = to_wide(f);
        for (wchar_t &c : w) {
            if (c == L'/') {
                c = L'\\';
            }
        }
        list += w;
        list.push_back(L'\0');
    }
    list.push_back(L'\0');
    const size_t bytes = sizeof(DROPFILES) + list.size() * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GHND, bytes);
    if (mem == nullptr) {
        return nullptr;
    }
    auto *df = static_cast<DROPFILES *>(GlobalLock(mem));
    if (df == nullptr) {
        GlobalFree(mem);
        return nullptr;
    }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    std::memcpy(reinterpret_cast<char *>(df) + sizeof(DROPFILES), list.data(), list.size() * sizeof(wchar_t));
    GlobalUnlock(mem);
    return mem;
}

HGLOBAL make_text(const std::string &text) {
    const std::wstring w = to_wide(text);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1U) * sizeof(wchar_t));
    if (mem == nullptr) {
        return nullptr;
    }
    auto *dst = static_cast<wchar_t *>(GlobalLock(mem));
    if (dst == nullptr) {
        GlobalFree(mem);
        return nullptr;
    }
    std::memcpy(dst, w.c_str(), (w.size() + 1U) * sizeof(wchar_t));
    GlobalUnlock(mem);
    return mem;
}

class DataObject final : public IDataObject {
  public:
    explicit DataObject(DragPayload payload) : payload_(std::move(payload)) {}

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
        if (fe == nullptr || medium == nullptr) {
            return E_INVALIDARG;
        }
        const HRESULT q = QueryGetData(fe);
        if (q != S_OK) {
            return q;
        }
        HGLOBAL mem = nullptr;
        try {
            mem = fe->cfFormat == CF_HDROP ? make_hdrop(payload_.files) : make_text(payload_.text);
        } catch (const std::bad_alloc &) {
            mem = nullptr;
        }
        if (mem == nullptr) {
            return E_OUTOFMEMORY;
        }
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = mem;
        medium->pUnkForRelease = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *fe) override {
        if (fe == nullptr) {
            return E_INVALIDARG;
        }
        if ((fe->tymed & TYMED_HGLOBAL) == 0U || fe->dwAspect != DVASPECT_CONTENT) {
            return DV_E_FORMATETC;
        }
        if (fe->cfFormat == CF_HDROP && !payload_.files.empty()) {
            return S_OK;
        }
        if (fe->cfFormat == CF_UNICODETEXT && payload_.has_text) {
            return S_OK;
        }
        return DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *out) override {
        if (out != nullptr) {
            out->ptd = nullptr;
        }
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC *, STGMEDIUM *, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC **out) override {
        if (out == nullptr) {
            return E_INVALIDARG;
        }
        *out = nullptr;
        if (direction != DATADIR_GET) {
            return E_NOTIMPL;
        }
        FORMATETC formats[2];
        UINT count = 0;
        if (!payload_.files.empty()) {
            formats[count++] = FORMATETC{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        }
        if (payload_.has_text) {
            formats[count++] = FORMATETC{CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        }
        return SHCreateStdEnumFmtEtc(count, formats, out);
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override { return OLE_E_ADVISENOTSUPPORTED; }

  private:
    std::atomic<ULONG> refs_{1};
    DragPayload payload_;
};

// Releases a COM reference on scope exit.
template <typename T> struct ComRef {
    T *p = nullptr;
    explicit ComRef(T *ptr) : p(ptr) {}
    ComRef(const ComRef &) = delete;
    ComRef &operator=(const ComRef &) = delete;
    ~ComRef() {
        if (p != nullptr) {
            p->Release();
        }
    }
};

DropSource *g_active_source = nullptr; // the running DoDragDrop (UI thread)

} // namespace

vx_result win32_set_drop_target(void *hwnd_ptr, vx_window *window, bool enabled) {
    HWND hwnd = static_cast<HWND>(hwnd_ptr);
    if (!enabled) {
        if (g_ole_ready) {
            RevokeDragDrop(hwnd); // releases the target
        }
        return VX_OK;
    }
    if (!ensure_ole()) {
        return VX_ERROR_UNSUPPORTED;
    }
    auto *target = new (std::nothrow) DropTarget(hwnd, window);
    if (target == nullptr) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    ComRef<DropTarget> hold(target);
    const HRESULT hr = RegisterDragDrop(hwnd, target);
    if (hr == DRAGDROP_E_ALREADYREGISTERED) {
        return VX_OK;
    }
    return SUCCEEDED(hr) ? VX_OK : VX_ERROR_PLATFORM;
}

vx_result win32_do_drag(const DragPayload &payload, uint32_t actions, uint32_t &out_action) {
    out_action = VX_DRAG_ACTION_NONE;
    if (!ensure_ole()) {
        return VX_ERROR_UNSUPPORTED;
    }
    if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0 && (GetKeyState(VK_RBUTTON) & 0x8000) == 0 &&
        (GetKeyState(VK_MBUTTON) & 0x8000) == 0) {
        return VX_ERROR_INVALID_STATE; // a drag needs the button that is still held
    }
    DataObject *data = nullptr;
    try {
        data = new DataObject(payload);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    ComRef<DataObject> hold_data(data);
    auto *source = new (std::nothrow) DropSource();
    if (source == nullptr) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    ComRef<DropSource> hold_source(source);
    EventLoop &loop = EventLoop::instance();
    DWORD effect = DROPEFFECT_NONE;
    ++loop.modal_drag_depth;
    g_active_source = source;
    const HRESULT hr = DoDragDrop(data, source, static_cast<DWORD>(actions), &effect);
    g_active_source = nullptr;
    --loop.modal_drag_depth;
    if (hr == DRAGDROP_S_DROP) {
        // An "optimized move" onto the shell reports DROPEFFECT_NONE: the
        // shell moved the files itself, so the source must not delete them.
        out_action = actions_from_effect(effect);
    }
    return SUCCEEDED(hr) ? VX_OK : VX_ERROR_PLATFORM;
}

void win32_cancel_drag() {
    if (g_active_source != nullptr) {
        g_active_source->cancel();
    }
}

void win32_ole_shutdown() {
    if (g_ole_ready) {
        OleUninitialize();
        g_ole_ready = false;
    }
}

} // namespace vexel::window

#endif // _WIN32
