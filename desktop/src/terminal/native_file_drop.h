#pragma once

#include <functional>
#include <string>
#include <vector>
#include <windows.h>
#include <oleidl.h>

namespace aicli::terminal {

// Receives only real file paths. The callback must queue work rather than
// changing focus or calling XAML while the source is still inside DoDragDrop.
class NativeFileDrop {
public:
    using Paths = std::vector<std::wstring>;
    using Receiver = std::function<bool(Paths)>;
    using PrepareReceiver = std::function<Receiver()>;
    NativeFileDrop() = default;
    ~NativeFileDrop();
    NativeFileDrop(const NativeFileDrop&) = delete;
    NativeFileDrop& operator=(const NativeFileDrop&) = delete;
    HRESULT Attach(HWND window, PrepareReceiver prepare);
    void Detach() noexcept;

private:
    HWND window_{};
    IDropTarget* target_{};
    bool ole_initialized_{};
};

} // namespace aicli::terminal
