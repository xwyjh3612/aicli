#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <windows.h>

namespace aicli::diagnostics {

// Local, bounded diagnostic files. Never pass terminal text, paths, commands,
// phone identities or credentials as breadcrumb details.
void Start(const std::filesystem::path& directory = {}) noexcept;
void Stop() noexcept;
void Breadcrumb(std::wstring_view event, std::wstring_view project = {},
                std::uint64_t first = 0, std::uint64_t second = 0) noexcept;
// Call immediately at the exception boundary, before another WinRT operation
// replaces the thread's restricted error information. Does not mark it handled.
void RecordXamlException(HRESULT error, std::wstring_view message) noexcept;

} // namespace aicli::diagnostics
