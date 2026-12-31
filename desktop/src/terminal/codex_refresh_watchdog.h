#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

namespace aicli::terminal {

// Codex suppresses its elapsed-time redraw timer when Windows requests reduced
// motion. A duplicate report of the current focus lets Codex redraw its own
// status without a key press, fabricated timer text, or a global OS change.
class CodexRefreshWatchdog {
public:
    void ObserveOutput(std::wstring_view output, std::uint64_t now) {
        std::scoped_lock lock(mutex_);
        last_output_ = now;
        pending_.append(output);
        size_t consumed = 0;
        while (true) {
            const auto escape = pending_.find(L'\x1b', consumed);
            if (escape == std::wstring::npos) { consumed = pending_.size(); break; }
            if (escape + 1 == pending_.size()) { consumed = escape; break; }
            if (pending_[escape + 1] == L'[') {
                auto end = escape + 2;
                while (end < pending_.size() && !(pending_[end] >= 0x40 && pending_[end] <= 0x7e)) ++end;
                if (end == pending_.size()) { consumed = escape; break; }
                const std::wstring_view sequence{pending_.data() + escape, end - escape + 1};
                if (sequence == L"\x1b[?1004h") focus_reporting_ = true;
                if (sequence == L"\x1b[?1004l") { focus_reporting_ = false; working_ = false; }
                consumed = end + 1;
            } else if (pending_[escape + 1] == L']') {
                const auto end = pending_.find_first_of(L"\x07\x1b", escape + 2);
                if (end == std::wstring::npos || (pending_[end] == L'\x1b' && end + 1 == pending_.size())) { consumed = escape; break; }
                const std::wstring_view osc{pending_.data() + escape + 2, end - escape - 2};
                const auto state_end = osc.find(L':', 5);
                const auto app = state_end == std::wstring_view::npos ? std::wstring_view{} : osc.substr(state_end);
                if (osc.starts_with(L"7501;") && (app == L":app=codex" || app.starts_with(L":app=codex:"))) {
                    const auto state = osc.substr(5, state_end - 5);
                    if (state == L"state=working" || state == L"state=done" || state == L"state=idle")
                        working_ = state == L"state=working";
                }
                consumed = end + (pending_[end] == L'\x1b' ? 2 : 1);
            } else { consumed = escape + 2; }
        }
        pending_.erase(0, consumed);
        if (pending_.size() > 8192) { pending_.clear(); working_ = false; }
    }

    void ObserveInput(std::wstring_view input) {
        std::scoped_lock lock(mutex_);
        input_pending_.append(input);
        for (size_t i = 0; i + 2 < input_pending_.size(); ++i) {
            if (input_pending_[i] == L'\x1b' && input_pending_[i + 1] == L'[') {
                if (input_pending_[i + 2] == L'I') focused_ = true;
                if (input_pending_[i + 2] == L'O') focused_ = false;
            }
        }
        if (input_pending_.size() > 2) input_pending_.erase(0, input_pending_.size() - 2);
    }

    bool TakeRefresh(std::uint64_t now) {
        std::scoped_lock lock(mutex_);
        if (!focus_reporting_ || !focused_ || !working_ ||
            now - last_output_ < 400 || now - last_refresh_ < 400) return false;
        last_refresh_ = now;
        return true;
    }

private:
    std::mutex mutex_;
    std::wstring pending_, input_pending_;
    std::uint64_t last_output_{}, last_refresh_{};
    bool focus_reporting_{}, focused_{}, working_{};
};

}
