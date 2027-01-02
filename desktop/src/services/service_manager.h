#pragma once
#include "data/data_store.h"
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

namespace aicli::services {
using Json = nlohmann::json;
// Both the native title bar and the local MCP bridge use this API. Runtime
// state is independent of AI terminal sessions and never inferred from them.
class Manager {
public:
  Manager(DataStore &store, std::filesystem::path helper,
          std::filesystem::path runtime);
  ~Manager();
  Json Request(const Json &request);
  void Shutdown();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
std::wstring StateText(std::string_view state);
std::wstring WithCodexTools(std::wstring command, std::wstring_view project,
                            const std::filesystem::path &helper);
// Private per-session script: PowerShell executes it without echoing injected
// MCP/policy arguments in the terminal. Caller owns and deletes the file.
std::filesystem::path
PrepareAiStartupScript(const std::wstring &command,
                       const std::filesystem::path &directory,
                       const std::filesystem::path &script_root = {},
                       const std::wstring &history_command = {},
                       const std::wstring &shell_bootstrap = {});
std::filesystem::path PrepareCodexStartupScript(
    const std::wstring &command, std::wstring_view project,
    const std::filesystem::path &helper, const std::filesystem::path &directory,
    const std::filesystem::path &script_root = {});
std::wstring WithAiTools(std::wstring command, std::wstring_view agent,
                         std::wstring_view project,
                         const std::filesystem::path &helper);
} // namespace aicli::services
