#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace aicli::services {
// Only installed in the PowerShell process owned by an AiCli terminal.
std::wstring CodexShellBootstrap(std::wstring_view project,
                                 const std::filesystem::path &helper);
}
