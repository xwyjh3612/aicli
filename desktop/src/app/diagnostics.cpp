#include "app/diagnostics.h"
#include "aicli_build_identity.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>
#include <shlobj.h>
#include <roerrorapi.h>
#include <restrictederrorinfo.h>
#include <oleauto.h>

namespace aicli::diagnostics {
namespace {
constexpr std::uint64_t kMaximumBytes = 4 * 1024 * 1024;
constexpr size_t kMaximumFiles = 12;
constexpr char kBuildStamp[] = __DATE__ " " __TIME__;
std::mutex mutex;
std::filesystem::path root;
std::wstring session_name;
HANDLE file = INVALID_HANDLE_VALUE;
std::uint64_t bytes{};
unsigned segment{};
std::atomic<bool> enabled{};
LPTOP_LEVEL_EXCEPTION_FILTER previous_filter{};
bool filter_installed{};

std::wstring Hex(std::uint64_t value) {
    wchar_t buffer[32]{};
    swprintf_s(buffer, L"0x%llX", static_cast<unsigned long long>(value));
    return buffer;
}
std::wstring Timestamp() {
    SYSTEMTIME time{}; GetLocalTime(&time);
    wchar_t buffer[40]{};
    swprintf_s(buffer, L"%04u-%02u-%02uT%02u:%02u:%02u.%03u",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
    return buffer;
}
std::wstring SafeLine(std::wstring_view text) {
    std::wstring result;
    for (const wchar_t ch : text.substr(0, 2048)) {
        if (ch == L'\r') result += L"\\r";
        else if (ch == L'\n') result += L"\\n";
        else if (ch == L'\t') result += L"\\t";
        else if (ch >= L' ') result.push_back(ch);
    }
    return result;
}
std::wstring ProjectToken(std::wstring_view project) {
    if (project.empty()) return L"none";
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto ch : project) { hash ^= static_cast<std::uint16_t>(ch); hash *= 1099511628211ULL; }
    return Hex(hash);
}
void CloseFile() noexcept {
    if (file != INVALID_HANDLE_VALUE) { CloseHandle(file); file = INVALID_HANDLE_VALUE; }
}
void Prune() {
    std::vector<std::filesystem::directory_entry> files;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        const auto name = entry.path().filename().wstring();
        if (entry.is_regular_file() && !entry.is_symlink() &&
            name.starts_with(L"aicli-diagnostic-") && entry.path().extension() == L".log") files.push_back(entry);
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.last_write_time() > b.last_write_time(); });
    for (size_t index = kMaximumFiles; index < files.size(); ++index) {
        std::error_code ignored; std::filesystem::remove(files[index].path(), ignored);
    }
}
void OpenFile() {
    const auto path = root / (session_name + L"-" + std::to_wstring(segment++) + L".log");
    file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    bytes = 0;
    if (file != INVALID_HANDLE_VALUE) Prune();
}
void Write(std::wstring_view value, bool fatal = false) noexcept {
    if (!enabled) return;
    try {
        // A fatal exception may occur while another diagnostic call holds the
        // lock. Do not deadlock the exception handler or the XAML UI thread.
        std::unique_lock lock(mutex, std::defer_lock);
        if (fatal) { if (!lock.try_lock()) return; } else lock.lock();
        if (file == INVALID_HANDLE_VALUE) return;
        std::wstring line = Timestamp() + L" pid=" + std::to_wstring(GetCurrentProcessId()) +
            L" tid=" + std::to_wstring(GetCurrentThreadId()) + L" version=" AICLI_VERSION L" ";
        line.append(value); line += L"\r\n";
        const int size = WideCharToMultiByte(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
        if (size <= 0) return;
        std::string utf8(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), utf8.data(), size, nullptr, nullptr);
        if (bytes + utf8.size() > kMaximumBytes) { CloseFile(); OpenFile(); }
        if (file == INVALID_HANDLE_VALUE) return;
        DWORD written{};
        if (WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr)) bytes += written;
        // The OS cache survives a process crash. Avoid a disk flush on every
        // resize; only exception records and shutdown need a durable flush.
        if (fatal) FlushFileBuffers(file);
    } catch (...) { /* Diagnostic failures must not affect the application. */ }
}
std::wstring Frame(void* address) {
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(address), &module)) return Hex(reinterpret_cast<std::uintptr_t>(address));
    wchar_t path[32768]{};
    if (!GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)))) return Hex(reinterpret_cast<std::uintptr_t>(address));
    return std::filesystem::path(path).filename().wstring() + L"+" +
        Hex(reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module));
}
LONG WINAPI Unhandled(EXCEPTION_POINTERS* exception) noexcept {
    try {
        if (exception && exception->ExceptionRecord) {
            const auto& record = *exception->ExceptionRecord;
            Write(L"event=native.unhandled code=" + Hex(record.ExceptionCode) + L" address=" + Frame(record.ExceptionAddress), true);
        }
    } catch (...) {}
    return previous_filter ? previous_filter(exception) : EXCEPTION_CONTINUE_SEARCH;
}
struct RestrictedSnapshot {
    IRestrictedErrorInfo* info{};
    BSTR description{}, restricted{}, capability{}, reference{};
    HRESULT error{};
    RestrictedSnapshot() noexcept {
        if (SUCCEEDED(GetRestrictedErrorInfo(&info)) && info) {
            (void)info->GetErrorDetails(&description, &error, &restricted, &capability);
            (void)info->GetReference(&reference);
        }
    }
    ~RestrictedSnapshot() {
        // Preserve the original thread context so XAML/WER still sees it.
        if (info) { (void)SetRestrictedErrorInfo(info); info->Release(); }
        SysFreeString(description); SysFreeString(restricted); SysFreeString(capability); SysFreeString(reference);
    }
};
std::wstring Text(BSTR value) { return value ? SafeLine({value, SysStringLen(value)}) : std::wstring{}; }
}

void Start(const std::filesystem::path& directory) noexcept {
    try {
        std::scoped_lock lock(mutex);
        if (enabled) return;
        root = directory;
        if (root.empty()) {
            PWSTR local{};
            if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE | KF_FLAG_NO_PACKAGE_REDIRECTION, nullptr, &local))) return;
            root = std::filesystem::path(local) / L"AiCli" / L"diagnostics" / L"runtime";
            CoTaskMemFree(local);
        }
        std::filesystem::create_directories(root);
        session_name = L"aicli-diagnostic-" + Timestamp();
        std::replace(session_name.begin(), session_name.end(), L':', L'-');
        session_name += L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        segment = 0; OpenFile();
        if (file == INVALID_HANDLE_VALUE) return;
        previous_filter = SetUnhandledExceptionFilter(Unhandled); filter_installed = true; enabled = true;
    } catch (...) { CloseFile(); return; }
    Breadcrumb(L"app.start");
    try { Write(L"event=app.build compiled=" + std::wstring(std::begin(kBuildStamp), std::end(kBuildStamp) - 1)); } catch (...) {}
}
void Stop() noexcept {
    Breadcrumb(L"app.stop");
    try {
        std::scoped_lock lock(mutex); enabled = false;
        if (file != INVALID_HANDLE_VALUE) FlushFileBuffers(file);
        CloseFile();
        if (filter_installed) { SetUnhandledExceptionFilter(previous_filter); filter_installed = false; }
    } catch (...) {}
}
void Breadcrumb(std::wstring_view event, std::wstring_view project, std::uint64_t first, std::uint64_t second) noexcept {
    try { Write(L"event=" + SafeLine(event) + L" project=" + ProjectToken(project) +
        L" a=" + std::to_wstring(first) + L" b=" + std::to_wstring(second)); } catch (...) {}
}
void RecordXamlException(HRESULT error, std::wstring_view message) noexcept {
    // Obtain restricted information before any filesystem, formatting or
    // logging operation. Messages are local OS diagnostics, never uploaded.
    RestrictedSnapshot snapshot;
    try {
        std::wstring report = L"event=xaml.unhandled hresult=" + Hex(static_cast<std::uint32_t>(error)) +
            L" message=" + SafeLine(message) + L" restricted_info=" + (snapshot.info ? L"present" : L"absent") +
            L" restricted_hresult=" + Hex(static_cast<std::uint32_t>(snapshot.error)) +
            L" description=" + Text(snapshot.description) + L" restricted_description=" + Text(snapshot.restricted) +
            L" reference=" + Text(snapshot.reference);
        std::array<void*, 48> frames{};
        const auto count = CaptureStackBackTrace(0, static_cast<DWORD>(frames.size()), frames.data(), nullptr);
        report += L" stack=";
        for (USHORT index = 0; index < count; ++index) { if (index) report += L";"; report += Frame(frames[index]); }
        Write(report, true);
    } catch (...) {}
}
} // namespace aicli::diagnostics
