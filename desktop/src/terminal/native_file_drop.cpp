#include "terminal/native_file_drop.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <shellapi.h>
#include <shlobj.h>
#include <utility>

namespace aicli::terminal {
namespace {
constexpr UINT kMaximumFiles = 256;
constexpr SIZE_T kMaximumDropBytes = 1024 * 1024;

FORMATETC FileFormat() noexcept {
    return {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
}

NativeFileDrop::Paths ReadPaths(IDataObject* object) {
    NativeFileDrop::Paths paths;
    auto format = FileFormat();
    STGMEDIUM medium{};
    if (!object || FAILED(object->GetData(&format, &medium))) return paths;
    struct Release { STGMEDIUM& medium; ~Release() { ReleaseStgMedium(&medium); } } release{medium};
    if (medium.tymed != TYMED_HGLOBAL || !medium.hGlobal) return paths;
    const SIZE_T bytes = GlobalSize(medium.hGlobal);
    if (bytes < sizeof(DROPFILES) || bytes > kMaximumDropBytes) return paths;
    const auto* data = static_cast<const unsigned char*>(GlobalLock(medium.hGlobal));
    if (!data) return paths;
    struct Unlock { HGLOBAL memory; ~Unlock() { GlobalUnlock(memory); } } unlock{medium.hGlobal};
    DROPFILES header{};
    memcpy(&header, data, sizeof(header));
    if (header.pFiles < sizeof(header) || header.pFiles >= bytes) return paths;
    const SIZE_T unit = header.fWide ? sizeof(wchar_t) : 1;
    const SIZE_T available = bytes - header.pFiles;
    if (header.pFiles % unit || available < 2 * unit || available % unit) return paths;
    // Validate the double terminator before asking shell32 to inspect the
    // source's HGLOBAL; malformed providers must not cause an out-of-bounds read.
    bool terminated = false;
    bool previous_zero = false;
    for (SIZE_T offset = header.pFiles; offset + unit <= bytes; offset += unit) {
        wchar_t value{};
        memcpy(&value, data + offset, unit);
        if (!value && previous_zero) { terminated = true; break; }
        previous_zero = value == 0;
    }
    if (!terminated) return paths;
    const auto drop = static_cast<HDROP>(medium.hGlobal);
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
    if (!count || count > kMaximumFiles) return paths;
    paths.reserve(count);
    for (UINT index = 0; index < count; ++index) {
        const UINT length = DragQueryFileW(drop, index, nullptr, 0);
        if (!length || length > 32767) return {};
        std::wstring path(static_cast<size_t>(length) + 1, L'\0');
        if (DragQueryFileW(drop, index, path.data(), length + 1) != length) return {};
        path.resize(length);
        // Only insert paths, never control characters or an implicit Enter.
        if (path.find_first_of(L"\r\n\x1b") != std::wstring::npos) return {};
        paths.push_back(std::move(path));
    }
    return paths;
}

class FileDropTarget final : public IDropTarget {
public:
    explicit FileDropTarget(NativeFileDrop::PrepareReceiver prepare) : prepare_(std::move(prepare)) {}
    void Disconnect() noexcept { prepare_ = {}; receiver_ = {}; accepts_files_ = false; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (id != IID_IUnknown && id != IID_IDropTarget) return E_NOINTERFACE;
        *result = static_cast<IDropTarget*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* object, DWORD, POINTL, DWORD* effect) override {
        if (!effect) return E_POINTER;
        auto format = FileFormat();
        accepts_files_ = prepare_ && object && object->QueryGetData(&format) == S_OK;
        *effect = accepts_files_ && (*effect & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        if (!effect) return E_POINTER;
        *effect = accepts_files_ && (*effect & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override { accepts_files_ = false; return S_OK; }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* object, DWORD, POINTL, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const bool allowed = prepare_ && (*effect & DROPEFFECT_COPY);
        *effect = DROPEFFECT_NONE;
        accepts_files_ = false;
        if (!allowed) return S_OK;
        try {
            // Freeze the destination before GetData: a delayed COM provider
            // can pump messages that switch or close the selected terminal.
            auto prepare = prepare_;
            receiver_ = prepare();
            if (!receiver_) return S_OK;
            auto paths = ReadPaths(object);
            // GetData may pump COM messages and destroy the host. Disconnect
            // clears the callback in that case; keep a local copy while invoking.
            auto receiver = receiver_;
            receiver_ = {};
            if (!paths.empty() && receiver && receiver(std::move(paths))) *effect = DROPEFFECT_COPY;
        } catch (...) { receiver_ = {}; /* Never propagate an exception into the drag source. */ }
        return S_OK;
    }
private:
    std::atomic<ULONG> references_{1};
    NativeFileDrop::PrepareReceiver prepare_;
    NativeFileDrop::Receiver receiver_;
    bool accepts_files_{};
};
}

NativeFileDrop::~NativeFileDrop() { Detach(); }

HRESULT NativeFileDrop::Attach(HWND window, PrepareReceiver prepare) {
    Detach();
    if (!IsWindow(window) || !prepare) return E_INVALIDARG;
    const HRESULT initialized = OleInitialize(nullptr);
    if (FAILED(initialized)) return initialized;
    ole_initialized_ = true;
    auto* target = new (std::nothrow) FileDropTarget(std::move(prepare));
    if (!target) { Detach(); return E_OUTOFMEMORY; }
    // Replace XAML's default target on this host, keeping file transfer out
    // of its asynchronous StorageItems conversion and terminal drop handler.
    (void)RevokeDragDrop(window);
    const HRESULT registered = RegisterDragDrop(window, target);
    if (FAILED(registered)) { target->Release(); Detach(); return registered; }
    window_ = window;
    target_ = target;
    return S_OK;
}

void NativeFileDrop::Detach() noexcept {
    if (target_) {
        static_cast<FileDropTarget*>(target_)->Disconnect();
        if (IsWindow(window_)) (void)RevokeDragDrop(window_);
        target_->Release();
        target_ = nullptr;
    }
    window_ = nullptr;
    if (ole_initialized_) { OleUninitialize(); ole_initialized_ = false; }
}
} // namespace aicli::terminal
