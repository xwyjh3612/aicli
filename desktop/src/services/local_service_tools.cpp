#include "services/local_service_tools.h"
#include "app/powershell_runtime.h"
#include "core/text_utils.h"
#include "services/codex_service_policy.h"
#include "services/service_startup.h"
#include <array>
#include <atomic>
#include <fstream>
#include <iostream>
#include <sddl.h>
#include <unordered_map>
#include <vector>
#include <wincrypt.h>

namespace aicli::services {
namespace {
struct Handle {
  HANDLE h{INVALID_HANDLE_VALUE};
  ~Handle() {
    if (h && h != INVALID_HANDLE_VALUE)
      CloseHandle(h);
  }
};
struct Security {
  PSECURITY_DESCRIPTOR descriptor{};
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, FALSE};
  Security() {
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h))
      throw std::runtime_error("无法读取用户身份");
    DWORD size{};
    GetTokenInformation(token.h, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> data(size);
    if (!GetTokenInformation(token.h, TokenUser, data.data(), size, &size))
      throw std::runtime_error("无法读取用户身份");
    LPWSTR sid{};
    ConvertSidToStringSidW(
        reinterpret_cast<TOKEN_USER *>(data.data())->User.Sid, &sid);
    std::wstring acl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
      throw std::runtime_error("无法创建本机工具权限");
    attributes.lpSecurityDescriptor = descriptor;
  }
  ~Security() {
    if (descriptor)
      LocalFree(descriptor);
  }
};
bool Transfer(HANDLE pipe, void *data, DWORD size, bool write, HANDLE cancel) {
  DWORD done{};
  while (done < size) {
    Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED operation{};
    operation.hEvent = event.h;
    DWORD bytes{};
    BOOL ok = write ? WriteFile(pipe, static_cast<BYTE *>(data) + done,
                                size - done, &bytes, &operation)
                    : ReadFile(pipe, static_cast<BYTE *>(data) + done,
                               size - done, &bytes, &operation);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
      HANDLE waits[]{event.h, cancel};
      const DWORD result =
          WaitForMultipleObjects(cancel ? 2 : 1, waits, FALSE, 15000);
      if (result != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &operation);
        GetOverlappedResult(pipe, &operation, &bytes, TRUE);
        return false;
      }
      ok = GetOverlappedResult(pipe, &operation, &bytes, FALSE);
    }
    if (!ok || !bytes)
      return false;
    done += bytes;
  }
  return true;
}
bool Send(HANDLE pipe, const Json &value, HANDLE cancel) {
  auto s = value.dump(-1, ' ', false, Json::error_handler_t::replace);
  DWORD size = static_cast<DWORD>(s.size());
  return size <= 1024 * 1024 && Transfer(pipe, &size, 4, true, cancel) &&
         Transfer(pipe, s.data(), size, true, cancel);
}
Json Receive(HANDLE pipe, HANDLE cancel) {
  DWORD size{};
  if (!Transfer(pipe, &size, 4, false, cancel) || size > 1024 * 1024)
    throw std::runtime_error("本机工具连接中断");
  std::string s(size, '\0');
  if (!Transfer(pipe, s.data(), size, false, cancel))
    throw std::runtime_error("本机工具连接中断");
  return Json::parse(s);
}
} // namespace
std::wstring PipeName() {
  Handle token;
  OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h);
  DWORD size{};
  GetTokenInformation(token.h, TokenUser, nullptr, 0, &size);
  std::vector<BYTE> b(size);
  if (!GetTokenInformation(token.h, TokenUser, b.data(), size, &size))
    throw std::runtime_error("用户身份不可用");
  LPWSTR sid{};
  ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(b.data())->User.Sid,
                         &sid);
  std::wstring name = LR"(\\.\pipe\AiCli.Services.)" + std::wstring(sid);
#ifdef AICLI_STANDALONE_TEST_BUILD
  // Test UI and its helper share an endpoint independent of the installed app.
  name += L".StandaloneServiceTest";
#endif
  LocalFree(sid);
  return name;
}
Json CallLocal(const Json &request) {
  try {
    auto name = PipeName();
    Handle pipe;
    const auto deadline = GetTickCount64() + 15000;
    while (GetTickCount64() < deadline) {
      pipe.h =
          CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
      if (pipe.h != INVALID_HANDLE_VALUE)
        break;
      const auto error = GetLastError();
      if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND)
        break;
      // Another caller can acquire the sole instance after WaitNamedPipe
      // returns. Retry connection only, never replay a service mutation.
      WaitNamedPipeW(name.c_str(), 100);
      Sleep(10);
    }
    if (pipe.h == INVALID_HANDLE_VALUE || !Send(pipe.h, request, nullptr))
      throw std::runtime_error("无法连接 AiCli 服务管理器");
    auto result = Receive(pipe.h, nullptr);
    Send(pipe.h, {{"ack", true}}, nullptr);
    return result;
  } catch (const std::exception &e) {
    return {{"ok", false}, {"error", e.what()}};
  }
}
LocalTools::~LocalTools() { Stop(); }
bool LocalTools::Start(Manager &manager, std::function<void()> changed) {
  Stop();
  stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!stop_)
    return false;
  // Report setup failures to the caller before returning, including another
  // instance already owning the pipe. Never replace another user's server.
  try {
    Security security;
    auto name = PipeName();
    HANDLE first = CreateNamedPipeW(name.c_str(),
                                    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                                        FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE |
                                        PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    1, 65536, 65536, 0, &security.attributes);
    if (first == INVALID_HANDLE_VALUE) {
      Stop();
      return false;
    }
    worker_ =
        std::thread([this, &manager, changed = std::move(changed), first]() {
          try {
            Security security;
            const auto name = PipeName();
            HANDLE next = first;
            while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
              Handle pipe{next};
              next = INVALID_HANDLE_VALUE;
              Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
              OVERLAPPED connect{};
              connect.hEvent = event.h;
              BOOL connected = ConnectNamedPipe(pipe.h, &connect);
              auto error = GetLastError();
              if (!connected && error == ERROR_IO_PENDING) {
                HANDLE waits[]{event.h, stop_};
                auto result = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (result != WAIT_OBJECT_0) {
                  CancelIoEx(pipe.h, &connect);
                  DWORD bytes{};
                  GetOverlappedResult(pipe.h, &connect, &bytes, TRUE);
                  break;
                }
                DWORD bytes{};
                connected =
                    GetOverlappedResult(pipe.h, &connect, &bytes, FALSE);
              } else if (!connected && error == ERROR_PIPE_CONNECTED)
                connected = TRUE;
              if (connected) {
                try {
                  auto request = Receive(pipe.h, stop_);
                  auto response = manager.Request(request);
                  if (Send(pipe.h, response, stop_))
                    Receive(pipe.h, stop_);
                  if (changed)
                    changed();
                } catch (...) {
                }
              }
              // Reuse the handle so there is no unauthenticated gap in
              // ownership of this user's endpoint between requests.
              DisconnectNamedPipe(pipe.h);
              next = pipe.h;
              pipe.h = INVALID_HANDLE_VALUE;
            }
            if (next != INVALID_HANDLE_VALUE)
              CloseHandle(next);
          } catch (...) {
          }
        });
    return true;
  } catch (...) {
    Stop();
    return false;
  }
}
void LocalTools::Stop() {
  if (stop_)
    SetEvent(stop_);
  if (worker_.joinable())
    worker_.join();
  if (stop_) {
    CloseHandle(stop_);
    stop_ = nullptr;
  }
}
int RunMcp(std::wstring_view project) {
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.size() > 1024 * 1024)
      return 2;
    Json request = Json::parse(line, nullptr, false);
    if (!request.is_object())
      continue;
    if (!request.contains("id"))
      continue;
    Json response{{"jsonrpc", "2.0"}, {"id", request["id"]}};
    try {
      const auto method = request.value("method", std::string{});
      if (method == "initialize")
        response["result"] = {
            {"protocolVersion",
             request.value("params", Json::object())
                 .value("protocolVersion", std::string("2024-11-05"))},
            {"capabilities", {{"tools", Json::object()}}},
            {"serverInfo", {{"name", "aicli-services"}, {"version", "1.0"}}},
            {"instructions", CodexServicePolicy}};
      else if (method == "ping")
        response["result"] = Json::object();
      else if (method == "tools/list") {
        Json tools = Json::array();
        for (const auto &[name, description] :
             std::array<std::pair<const char *, const char *>, 9>{
                 {{"service_list", "List saved services and actual states."},
                  {"service_start", "Start or reuse a configured project "
                                    "service; poll status for readiness."},
                  {"service_stop", "Gracefully stop a service owned by AiCli."},
                  {"service_restart", "Stop and restart a configured service."},
                  {"service_status",
                   "Check actual service state and readiness."},
                  {"service_logs", "Read the latest bounded service log."},
                  {"service_configure",
                   "Save a user-requested run configuration before starting. "
                   "To repair a failed command, supply its existing config_id "
                   "and repair it in place; changed launch settings "
                   "automatically restart a running service. Do not create a "
                   "duplicate."},
                  {"service_ensure",
                   "Default entry point for project startup. Reuse a saved or "
                   "running service; if missing, save the supplied "
                   "configuration and start it. Read project files to discover "
                   "the command first; poll service_status for readiness."},
                  {"service_projects", "List AiCli projects to identify the "
                                       "current directory."}}}) {
          Json properties{
              {"project_id",
               {{"type", "string"},
                {"description",
                 "Optional; defaults to the current AI project."}}},
              {"config_id",
               {{"type", "string"},
                {"description",
                 "Optional; defaults to the project's default service."}}}};
          if (std::string_view(name) == "service_configure" ||
              std::string_view(name) == "service_ensure")
            properties["configuration"] = {
                {"type", "object"},
                {"properties",
                 {{"id", {{"type", "string"}}},
                  {"name", {{"type", "string"}}},
                  {"command", {{"type", "string"}}},
                  {"directory", {{"type", "string"}}},
                  {"health_url", {{"type", "string"}}},
                  {"environment",
                   {{"type", "object"},
                    {"additionalProperties", {{"type", "string"}}}}},
                  {"default", {{"type", "boolean"}}}}},
                {"required", {"name", "command"}}};
          Json schema{{"type", "object"},
                      {"properties", properties},
                      {"additionalProperties", false}};
          if (std::string_view(name) == "service_configure")
            schema["required"] = {"configuration"};
          tools.push_back({{"name", name},
                           {"description", description},
                           {"inputSchema", schema}});
        }
        response["result"] = {{"tools", tools}};
      } else if (method == "tools/call") {
        auto params = request.at("params");
        auto name = params.at("name").get<std::string>();
        const std::unordered_map<std::string, std::string> actions{
            {"service_list", "list"},      {"service_start", "start"},
            {"service_stop", "stop"},      {"service_restart", "restart"},
            {"service_status", "status"},  {"service_logs", "logs"},
            {"service_configure", "save"}, {"service_projects", "projects"},
            {"service_ensure", "ensure"}};
        auto action = actions.find(name);
        if (action == actions.end())
          throw std::runtime_error("Unknown tool");
        auto args = params.value("arguments", Json::object());
        args["action"] = action->second;
        if (!args.contains("project_id"))
          args["project_id"] = text::Utf8Text(project);
        auto result = CallLocal(args);
        response["result"] = {
            {"isError", !result.value("ok", false)},
            {"content",
             Json::array(
                 {{{"type", "text"},
                   {"text", result.dump(-1, ' ', false,
                                        Json::error_handler_t::replace)}}})}};
      } else {
        response["error"] = {{"code", -32601}, {"message", "Method not found"}};
      }
    } catch (const std::exception &e) {
      response["error"] = {{"code", -32602}, {"message", e.what()}};
    }
    std::cout << response.dump(-1, ' ', false, Json::error_handler_t::replace)
              << std::endl;
  }
  return 0;
}
int RunServiceHost(const std::filesystem::path &path) {
  try {
    std::ifstream input(path, std::ios::binary);
    auto configuration = Json::parse(input);
    input.close();
    std::error_code ignored;
    std::filesystem::remove(
        path, ignored); // environment can contain local credentials.
    auto wide = [&](const char *key) {
      return text::WideText(configuration.at(key).get<std::string>());
    };
    Handle stop{OpenEventW(SYNCHRONIZE, FALSE, wide("stop_event").c_str())};
    if (!stop.h || stop.h == INVALID_HANDLE_VALUE)
      return 1;
    Handle ready{
        OpenEventW(EVENT_MODIFY_STATE, FALSE, wide("ready_event").c_str())};
    if (!ready.h || ready.h == INVALID_HANDLE_VALUE)
      return 1;
    const auto startup_mode =
        configuration.value("startup_mode", std::string("process"));
    // The manager creates this console hidden. Allocating it here would
    // briefly show a console window before ShowWindow could hide it.
    if (!GetConsoleWindow())
      return 1;
    SetConsoleCtrlHandler([](DWORD) { return TRUE; }, TRUE);
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
    // A real hidden console lets Ctrl+C reach Maven, Node and Python. The
    // manager's job owns this host and all descendants, including wrappers.
    Handle read, write;
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    if (!CreatePipe(&read.h, &write.h, &inherit, 0))
      return 1;
    SetHandleInformation(read.h, HANDLE_FLAG_INHERIT, 0);
    // Maven/npm .cmd wrappers can ask "Terminate batch job (Y/N)?" after
    // Ctrl+C. Keep a private stdin pipe to acknowledge only during shutdown.
    Handle input_read, input_write;
    if (!CreatePipe(&input_read.h, &input_write.h, &inherit, 0))
      return 1;
    SetHandleInformation(input_write.h, HANDLE_FLAG_INHERIT, 0);
    const auto environment = configuration.value("environment", Json::object());
    for (auto &[key, value] : environment.items())
      SetEnvironmentVariableW(text::WideText(key).c_str(),
                              text::WideText(value.get<std::string>()).c_str());
    SetEnvironmentVariableW(L"PYTHONIOENCODING", L"utf-8");
    auto runtime = app::PowerShellRuntimeInfo();
    std::wstring script = L"[Console]::OutputEncoding=[Text.UTF8Encoding]::new("
                          L"$false); $ErrorActionPreference='Stop'; & { " +
                          wide("command") +
                          L" }; if (!$?) { exit 1 }; if ($null -ne "
                          L"$LASTEXITCODE) { exit $LASTEXITCODE }";
    auto bytes = reinterpret_cast<const BYTE *>(script.data());
    std::string encoded;
    DWORD length{};
    CryptBinaryToStringA(bytes, static_cast<DWORD>(script.size() * 2),
                         CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr,
                         &length);
    encoded.resize(length);
    CryptBinaryToStringA(bytes, static_cast<DWORD>(script.size() * 2),
                         CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                         encoded.data(), &length);
    if (!encoded.empty() && encoded.back() == 0)
      encoded.pop_back();
    std::wstring command =
        L"\"" + runtime.executable.wstring() +
        L"\" -NoLogo -NoProfile -NonInteractive -EncodedCommand " +
        text::WideText(encoded);
    SIZE_T size{};
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::vector<BYTE> attributes(size);
    auto list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(list, 2, 0, &size))
      return 1;
    HANDLE handles[]{write.h, input_read.h};
    DWORD policy = PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_DISABLE_PROCESS_TREE;
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   handles, sizeof(handles), nullptr,
                                   nullptr) ||
        !UpdateProcThreadAttribute(list, 0,
                                   PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY,
                                   &policy, sizeof(policy), nullptr, nullptr)) {
      DeleteProcThreadAttributeList(list);
      return 1;
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = write.h;
    si.StartupInfo.hStdInput = input_read.h;
    si.lpAttributeList = list;
    PROCESS_INFORMATION pi{};
    BOOL created =
        CreateProcessW(runtime.executable.c_str(), command.data(), nullptr,
                       nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT, nullptr,
                       wide("directory").c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(list);
    CloseHandle(write.h);
    write.h = INVALID_HANDLE_VALUE;
    if (!created) {
      std::ofstream log(wide("log"));
      log << "Unable to launch service shell: " << GetLastError();
      return 1;
    }
    Handle process{pi.hProcess};
    if (startup_mode == "process")
      SetEvent(ready.h);
    CloseHandle(pi.hThread);
    CloseHandle(input_read.h);
    input_read.h = INVALID_HANDLE_VALUE;
    std::atomic_bool finishing{false};
    auto logpath = std::filesystem::path(wide("log"));
    std::thread reader([&] {
      std::ofstream output(logpath, std::ios::binary);
      std::array<char, 8192> buffer{};
      std::uint64_t count{};
      std::string startup_log;
      bool signaled = startup_mode == "process";
      DWORD got{};
      for (;;) {
        DWORD available{};
        if (!PeekNamedPipe(read.h, nullptr, 0, nullptr, &available, nullptr))
          break;
        if (!available) {
          if (finishing)
            break;
          Sleep(10);
          continue;
        }
        if (!ReadFile(
                read.h, buffer.data(),
                std::min<DWORD>(available, static_cast<DWORD>(buffer.size())),
                &got, nullptr) ||
            !got)
          break;
        if (count + got > 4 * 1024 * 1024) {
          output.close();
          output.open(logpath, std::ios::binary | std::ios::trunc);
          count = 0;
        }
        output.write(buffer.data(), got);
        output.flush();
        if (!signaled) {
          startup_log.append(buffer.data(), got);
          if (startup_log.size() > 16384)
            startup_log.erase(0, startup_log.size() - 16384);
          if (StartupLogReady(startup_mode, startup_log)) {
            SetEvent(ready.h);
            signaled = true;
          }
        }
        count += got;
      }
    });
    HANDLE waits[]{process.h, stop.h};
    const auto finished = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (finished == WAIT_OBJECT_0 + 1) {
      GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0);
      DWORD written{};
      const char confirmation[] = "Y\r\n";
      WriteFile(input_write.h, confirmation, sizeof(confirmation) - 1, &written,
                nullptr);
      // Do not exit the host and report success while PowerShell/Java are
      // still alive. The manager enforces a bounded process-tree fallback.
      WaitForSingleObject(process.h, INFINITE);
    }
    DWORD code{};
    GetExitCodeProcess(process.h, &code);
    finishing = true;
    reader.join();
    FreeConsole();
    return finished == WAIT_OBJECT_0 + 1 ? 0 : static_cast<int>(code);
  } catch (const std::exception &e) {
    std::cerr << e.what() << std::endl;
    return 1;
  }
}
} // namespace aicli::services
