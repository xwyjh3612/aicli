#include "services/service_manager.h"
#include "app/powershell_runtime.h"
#include "core/text_utils.h"
#include "services/codex_service_policy.h"
#include "services/service_startup.h"
#include "terminal/session_process_job.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <objbase.h>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <winhttp.h>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace aicli::services {
namespace {
std::wstring W(const Json &j, const char *key, std::wstring fallback = {}) {
  return j.contains(key) ? text::WideText(j.at(key).get<std::string>())
                         : fallback;
}
std::string Id() {
  GUID g{};
  CoCreateGuid(&g);
  wchar_t b[40]{};
  StringFromGUID2(g, b, 40);
  return text::Utf8Text(b);
}
std::wstring Key(std::wstring_view project) {
  return L"service_configs." + std::wstring(project);
}
std::wstring NormalDirectory(std::wstring value) {
  auto result = std::filesystem::path(value).lexically_normal().wstring();
  while (result.size() > 3 && (result.back() == L'\\' || result.back() == L'/'))
    result.pop_back();
  std::transform(result.begin(), result.end(), result.begin(), ::towlower);
  return result;
}
bool SameService(const Json &left, const Json &right) {
  return !W(left, "name").empty() && W(left, "name") == W(right, "name") &&
         NormalDirectory(W(left, "directory")) ==
             NormalDirectory(W(right, "directory"));
}
struct Internet {
  HINTERNET h{};
  ~Internet() {
    if (h)
      WinHttpCloseHandle(h);
  }
};
// A response proves that an endpoint is occupied, while 2xx is readiness.
int Probe(std::wstring_view address) {
  std::wstring url(address);
  URL_COMPONENTS c{sizeof(c)};
  c.dwHostNameLength = c.dwUrlPathLength = c.dwExtraInfoLength =
      static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &c) ||
      (c.nScheme != INTERNET_SCHEME_HTTP && c.nScheme != INTERNET_SCHEME_HTTPS))
    return 0;
  Internet session{WinHttpOpen(L"AiCli services", WINHTTP_ACCESS_TYPE_NO_PROXY,
                               nullptr, nullptr, 0)};
  if (!session.h)
    return 0;
  WinHttpSetTimeouts(session.h, 200, 200, 200, 200);
  std::wstring host(c.lpszHostName, c.dwHostNameLength),
      path(c.lpszUrlPath, c.dwUrlPathLength);
  if (path.empty())
    path = L"/";
  if (c.dwExtraInfoLength)
    path.append(c.lpszExtraInfo, c.dwExtraInfoLength);
  Internet connection{WinHttpConnect(session.h, host.c_str(), c.nPort, 0)};
  Internet request{
      connection.h
          ? WinHttpOpenRequest(
                connection.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES,
                c.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
          : nullptr};
  if (request.h) {
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy,
                     sizeof(policy));
  }
  if (!request.h ||
      !WinHttpSendRequest(request.h, nullptr, 0, nullptr, 0, 0, 0) ||
      !WinHttpReceiveResponse(request.h, nullptr))
    return 0;
  DWORD status{}, size = sizeof(status);
  return WinHttpQueryHeaders(
             request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
             nullptr, &status, &size, nullptr)
             ? static_cast<int>(status)
             : 0;
}
bool PortOccupied(std::wstring_view address) {
  std::wstring url(address);
  URL_COMPONENTS c{sizeof(c)};
  c.dwHostNameLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &c))
    return false;
  WSADATA data{};
  if (WSAStartup(MAKEWORD(2, 2), &data))
    throw std::runtime_error("无法检查服务端口");
  ADDRINFOW hints{}, *addresses{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  const std::wstring host(c.lpszHostName, c.dwHostNameLength);
  const auto port = std::to_wstring(c.nPort);
  bool occupied = false;
  if (!GetAddrInfoW(host.c_str(), port.c_str(), &hints, &addresses)) {
    for (auto a = addresses; a && !occupied; a = a->ai_next) {
      SOCKET socket =
          WSASocketW(a->ai_family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, 0);
      if (socket == INVALID_SOCKET)
        continue;
      u_long nonblocking = 1;
      ioctlsocket(socket, FIONBIO, &nonblocking);
      if (connect(socket, a->ai_addr, static_cast<int>(a->ai_addrlen)) == 0)
        occupied = true;
      else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set writable, errors;
        FD_ZERO(&writable);
        FD_ZERO(&errors);
        FD_SET(socket, &writable);
        FD_SET(socket, &errors);
        timeval timeout{0, 200000};
        if (select(0, nullptr, &writable, &errors, &timeout) > 0 &&
            FD_ISSET(socket, &writable) && !FD_ISSET(socket, &errors)) {
          int error = 0, size = sizeof(error);
          occupied = getsockopt(socket, SOL_SOCKET, SO_ERROR,
                                reinterpret_cast<char *>(&error), &size) == 0 &&
                     error == 0;
        }
      }
      closesocket(socket);
    }
    FreeAddrInfoW(addresses);
  }
  WSACleanup();
  return occupied;
}
bool LocalUrl(std::wstring_view value) {
  if (value.empty())
    return true;
  URL_COMPONENTS c{sizeof(c)};
  c.dwHostNameLength = static_cast<DWORD>(-1);
  std::wstring url(value);
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &c))
    return false;
  const std::wstring host(c.lpszHostName, c.dwHostNameLength);
  return (c.nScheme == INTERNET_SCHEME_HTTP ||
          c.nScheme == INTERNET_SCHEME_HTTPS) &&
         (host == L"127.0.0.1" || host == L"localhost" || host == L"::1");
}
} // namespace
struct Manager::Impl {
  DataStore &store;
  std::filesystem::path helper, root;
  std::recursive_mutex mutex;
  std::condition_variable_any wake;
  bool closing{};
  std::thread monitor;
  struct Run {
    HANDLE process{}, stop{}, ready{};
    terminal::SessionProcessJob job;
    std::filesystem::path log, configuration;
    std::string state = "stopped", error;
    DWORD code{};
    ULONGLONG started{}, stopping{}, checked{};
    ULONGLONG restart_wait{};
    bool restart_pending{}, forced{};
    std::wstring project;
    Json restart_config;
    std::wstring health;
    ~Run() {
      if (stop)
        CloseHandle(stop);
      if (ready)
        CloseHandle(ready);
      if (process)
        CloseHandle(process);
      std::error_code ignored;
      if (!configuration.empty())
        std::filesystem::remove(configuration, ignored);
    }
  };
  std::unordered_map<std::string, std::unique_ptr<Run>> runs;
  Impl(DataStore &s, std::filesystem::path h, std::filesystem::path r)
      : store(s), helper(std::move(h)), root(std::move(r)) {
    monitor = std::thread([this] {
      std::unique_lock lock(mutex);
      while (!wake.wait_for(lock, std::chrono::milliseconds(500),
                            [this] { return closing; })) {
        std::vector<std::string> restart;
        for (auto &[key, r] : runs) {
          Poll(*r);
          if (r->restart_pending && r->state == "stopped")
            restart.push_back(key);
        }
        // Start replaces a Run, so do it after iterating the map. Restart is
        // a monitored operation; the request thread never blocks on shutdown.
        for (const auto &key : restart) {
          auto &run = *runs.at(key);
          if (!run.restart_wait)
            run.restart_wait = GetTickCount64();
          if (!run.health.empty() && PortOccupied(run.health) &&
              GetTickCount64() - run.restart_wait < 5000)
            continue;
          const auto project = run.project;
          const auto config = run.restart_config;
          run.restart_pending = false;
          try {
            Start(project, config);
          } catch (const std::exception &e) {
            auto &failed = *runs.at(key);
            failed.state = "failed";
            failed.error = std::string("重启失败：") + e.what();
          }
        }
      }
    });
  }
  void EndMonitor() {
    {
      std::scoped_lock lock(mutex);
      closing = true;
      wake.notify_all();
    }
    if (monitor.joinable())
      monitor.join();
  }
  ~Impl() { EndMonitor(); }
  Json Configs(std::wstring_view project) {
    auto value = text::Utf8Text(store.GetSetting(Key(project), L"[]"));
    auto result = Json::parse(value, nullptr, false);
    if (!result.is_array())
      throw std::runtime_error("运行配置损坏，请重新配置");
    // Only merge proven legacy duplicates. Two genuinely live processes are
    // never hidden or stopped, and distinct endpoint configurations survive.
    Json removed = Json::array();
    auto running = [&](const Json &c) {
      auto it = runs.find(RunKey(project, c));
      if (it == runs.end())
        return false;
      Poll(*it->second);
      return it->second->process &&
             WaitForSingleObject(it->second->process, 0) != WAIT_OBJECT_0;
    };
    for (size_t i = 0; i < result.size(); ++i)
      for (size_t j = i + 1; j < result.size();) {
        const bool duplicate =
            SameService(result[i], result[j]) &&
            (W(result[i], "command") == W(result[j], "command") ||
             (!W(result[i], "health_url").empty() &&
              W(result[i], "health_url") == W(result[j], "health_url")));
        const bool firstLive = running(result[i]),
                   secondLive = running(result[j]);
        if (!duplicate || (firstLive && secondLive)) {
          ++j;
          continue;
        }
        const bool keepSecond =
            secondLive || (!firstLive && (result[j].value("default", false) ||
                                          !result[i].value("default", false)));
        if (keepSecond) {
          const bool wasDefault = result[i].value("default", false);
          removed.push_back(result[i]);
          result[i] = result[j];
          if (wasDefault)
            result[i]["default"] = true;
        } else
          removed.push_back(result[j]);
        result.erase(result.begin() + j);
      }
    if (!removed.empty()) {
      const auto backupKey =
          L"service_config_duplicate_backup." + std::wstring(project);
      auto backup = Json::parse(
          text::Utf8Text(store.GetSetting(backupKey, L"[]")), nullptr, false);
      if (!backup.is_array())
        throw std::runtime_error("重复配置备份损坏，未合并");
      for (const auto &c : removed)
        if (std::none_of(backup.begin(), backup.end(),
                         [&](const auto &old) { return old == c; }))
          backup.push_back(c);
      if (!store.SetSetting(backupKey, text::WideText(backup.dump())) ||
          !store.SetSetting(Key(project), text::WideText(result.dump())))
        throw std::runtime_error("重复配置合并保存失败");
    }
    return result;
  }
  static std::string RunKey(std::wstring_view project, const Json &config) {
    return text::Utf8Text(project) + "/" + config.at("id").get<std::string>();
  }
  bool Finish(Run &r) {
    if (WaitForSingleObject(r.process, 0) != WAIT_OBJECT_0 || !r.job.Empty())
      return false;
    GetExitCodeProcess(r.process, &r.code);
    r.job.Reset();
    r.state = r.stopping || r.code == 0 ? "stopped" : "failed";
    if (r.state == "failed")
      r.error = "服务进程退出，代码 " + std::to_string(r.code);
    else if (r.forced)
      r.error = "已强制结束服务进程树";
    else
      r.error.clear();
    std::error_code ec;
    std::filesystem::remove(r.configuration, ec);
    return true;
  }
  void ForceStop(Run &r) {
    if (!r.process)
      return;
    if (!r.stopping)
      r.stopping = GetTickCount64();
    r.forced = true;
    const bool terminated = r.job.TerminateAndWait(1000);
    const auto error = GetLastError();
    if (terminated)
      WaitForSingleObject(r.process, 1000);
    if (terminated && Finish(r))
      return;
    r.state = "stop_failed";
    r.restart_pending = false;
    r.error = terminated ? "停止未完成，仍有进程在退出；点击停止重试"
                         : "强制停止未完成（Windows 错误 " +
                               std::to_string(error) + "）；点击停止重试";
    // Keep the job and process handles. Never claim success or release
    // ownership while a service descendant is still alive.
  }
  void Poll(Run &r) {
    if (!r.process || r.state == "stopped" || r.state == "failed")
      return;
    if (WaitForSingleObject(r.process, 0) == WAIT_OBJECT_0) {
      if (!Finish(r) && r.state != "stop_failed")
        ForceStop(r);
    } else if (r.stopping && GetTickCount64() - r.stopping > 12000) {
      if (r.state != "stop_failed")
        ForceStop(r);
    } else if (!r.health.empty() && !r.stopping &&
               GetTickCount64() - r.checked >= 800) {
      r.checked = GetTickCount64();
      int code = Probe(r.health);
      if (code >= 200 && code < 300) {
        r.state = "running";
        r.error.clear();
      } else if (r.state == "running" || GetTickCount64() - r.started > 60000) {
        r.state = "unready";
        r.error = "进程仍在运行，但就绪检查未通过";
      }
    } else if (r.health.empty() && !r.stopping) {
      if (WaitForSingleObject(r.ready, 0) == WAIT_OBJECT_0 &&
          GetTickCount64() - r.started >= 1000) {
        r.state = "running";
        r.error.clear();
      } else if (GetTickCount64() - r.started >= 60000) {
        r.state = "unready";
        r.error = "进程仍在运行，但尚未收到启动成功信号";
      }
    }
  }
  Json Status(std::wstring_view project, const Json &config) {
    Json result = config;
    result.erase("environment");
    result["project_id"] = text::Utf8Text(project);
    auto found = runs.find(RunKey(project, config));
    if (found == runs.end()) {
      result["state"] = "stopped";
      return result;
    }
    auto &r = *found->second;
    Poll(r);
    result["state"] = r.state;
    result["error"] = r.error;
    result["exit_code"] = r.code;
    result["restart_pending"] = r.restart_pending;
    result["forced_stop"] = r.forced;
    return result;
  }
  Json Start(std::wstring_view project, const Json &config) {
    const auto key = RunKey(project, config);
    if (auto it = runs.find(key); it != runs.end()) {
      Poll(*it->second);
      if (it->second->process &&
          (WaitForSingleObject(it->second->process, 0) != WAIT_OBJECT_0 ||
           !it->second->job.Empty()))
        return Status(project, config);
    }
    const auto folder = W(config, "directory");
    if (!std::filesystem::is_directory(folder))
      throw std::runtime_error("工作目录不存在");
    const auto health = W(config, "health_url");
    if (!health.empty() && PortOccupied(health))
      throw std::runtime_error("就绪地址已被其他进程占用；不会结束外部进程");
    std::filesystem::create_directories(root);
    std::vector<std::filesystem::directory_entry> logs;
    for (const auto &e : std::filesystem::directory_iterator(root))
      if (e.is_regular_file() && e.path().extension() == L".log")
        logs.push_back(e);
    std::sort(logs.begin(), logs.end(), [](const auto &a, const auto &b) {
      return a.last_write_time() > b.last_write_time();
    });
    for (size_t i = 23; i < logs.size(); ++i) {
      bool live = false;
      for (const auto &[_, r] : runs)
        live |= r->log == logs[i].path();
      if (!live) {
        std::error_code ignored;
        std::filesystem::remove(logs[i].path(), ignored);
      }
    }
    const auto nonce = Id();
    auto run = std::make_unique<Run>();
    run->project = project;
    run->log = root / (text::WideText(nonce) + L".log");
    run->configuration = root / (text::WideText(nonce) + L".json");
    const auto event = L"Local\\AiCli.Service." + text::WideText(nonce);
    run->stop = CreateEventW(nullptr, TRUE, FALSE, event.c_str());
    const auto ready_event = event + L".Ready";
    run->ready = CreateEventW(nullptr, TRUE, FALSE, ready_event.c_str());
    if (!run->stop || !run->ready || !run->job.Initialize())
      throw std::runtime_error("无法创建服务运行环境");
    Json host = config;
    host["stop_event"] = text::Utf8Text(event);
    host["ready_event"] = text::Utf8Text(ready_event);
    host["startup_mode"] = StartupMode(config.value("command", std::string{}));
    host["log"] = text::Utf8Text(run->log.wstring());
    std::ofstream out(run->configuration, std::ios::binary);
    out << host.dump();
    out.close();
    if (!out)
      throw std::runtime_error("无法保存运行参数");
    std::wstring command = L"\"" + helper.wstring() + L"\" --host \"" +
                           run->configuration.wstring() + L"\"";
    STARTUPINFOW si{sizeof(si)};
    // Hide the console at creation, before it can activate or paint the
    // desktop. The host needs it only to deliver graceful Ctrl+C.
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_CONSOLE | CREATE_SUSPENDED, nullptr,
                        folder.c_str(), &si, &pi))
      throw std::runtime_error("无法创建服务进程");
    if (!run->job.Assign(pi.hProcess) ||
        ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
      TerminateProcess(pi.hProcess, 1);
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
      throw std::runtime_error("无法管理服务进程树");
    }
    CloseHandle(pi.hThread);
    run->process = pi.hProcess;
    run->started = GetTickCount64();
    run->health = health;
    run->state = "starting";
    runs[key] = std::move(run);
    return Status(project, config);
  }
  void Stop(Run &r) {
    Poll(r);
    if (r.state == "stop_failed") {
      ForceStop(r);
      return;
    }
    if (r.process && WaitForSingleObject(r.process, 0) != WAIT_OBJECT_0 &&
        !r.stopping) {
      if (!SetEvent(r.stop)) {
        r.error = "无法发送停止信号；正在强制结束进程树";
        r.stopping = GetTickCount64();
        ForceStop(r);
        return;
      }
      r.stopping = GetTickCount64();
      r.state = "stopping";
      r.error.clear();
    }
  }
};
Manager::Manager(DataStore &s, std::filesystem::path h, std::filesystem::path r)
    : impl_(std::make_unique<Impl>(s, std::move(h), std::move(r))) {}
Manager::~Manager() { Shutdown(); }
void Manager::Shutdown() {
  if (!impl_)
    return;
  impl_->EndMonitor();
  std::scoped_lock lock(impl_->mutex);
  for (auto &[_, r] : impl_->runs)
    impl_->Stop(*r);
  const auto deadline = GetTickCount64() + 9000;
  for (auto &[_, r] : impl_->runs) {
    if (r->process)
      WaitForSingleObject(r->process,
                          static_cast<DWORD>(deadline > GetTickCount64()
                                                 ? deadline - GetTickCount64()
                                                 : 0));
    r->job.TerminateAndWait(1000);
    r->job.Reset();
  }
  impl_->runs.clear();
}
Json Manager::Request(const Json &request) {
  try {
    std::scoped_lock request_lock(impl_->mutex);
    if (request.value("action", std::string{}) == "ensure") {
      auto query = request;
      query["action"] = "list";
      const auto listed = Request(query);
      if (!listed.value("ok", false))
        return listed;
      const auto configs = listed.at("configurations");
      const auto id = request.value("config_id", std::string{});
      auto desired = request.value("configuration", Json::object());
      if (!desired.is_object())
        return {{"ok", false}, {"error", "configuration 必须是对象"}};
      if (!desired.empty() && W(desired, "directory").empty()) {
        const auto project_id = W(request, "project_id");
        for (const auto &project : impl_->store.LoadProjects())
          if (project.id == project_id)
            desired["directory"] = text::Utf8Text(project.folder);
      }
      auto match = configs.end();
      if (!id.empty())
        match =
            std::find_if(configs.begin(), configs.end(), [&](const auto &c) {
              return c.value("id", std::string{}) == id;
            });
      else if (!desired.empty()) {
        auto directory = W(desired, "directory");
        match =
            std::find_if(configs.begin(), configs.end(), [&](const auto &c) {
              return (directory.empty() || NormalDirectory(W(c, "directory")) ==
                                               NormalDirectory(directory)) &&
                     (c.value("command", std::string{}) ==
                          desired.value("command", std::string{}) ||
                      (!desired.value("name", std::string{}).empty() &&
                       c.value("name", std::string{}) ==
                           desired.value("name", std::string{})));
            });
      } else
        match = std::find_if(configs.begin(), configs.end(), [](const auto &c) {
          return c.value("default", false);
        });
      bool created = false;
      Json config;
      if (match != configs.end())
        config = *match;
      else {
        if (!id.empty())
          return {{"ok", false},
                  {"error", "指定的运行配置不存在，请先查询 service_list"}};
        if (desired.empty())
          return {{"ok", false},
                  {"error",
                   "缺少运行配置；请读取项目启动方式后提供 configuration"}};
        desired.erase("id");
        desired.erase("default");
        auto save = request;
        save["action"] = "save";
        save["configuration"] = desired;
        const auto saved = Request(save);
        if (!saved.value("ok", false))
          return saved;
        config = saved.at("configuration");
        created = true;
      }
      auto start = request;
      start["action"] = "start";
      start["config_id"] = config.at("id");
      auto result = Request(start);
      result["config_id"] = config.at("id");
      result["configuration_created"] = created;
      return result;
    }
    const auto action = request.at("action").get<std::string>();
    auto project = W(request, "project_id");
    auto projects = impl_->store.LoadProjects();
    if (action == "checkpoint") {
      Json saved = Json::array();
      for (const auto &[_, r] : impl_->runs)
        impl_->Poll(*r);
      for (const auto &p : projects)
        for (const auto &c : impl_->Configs(p.id)) {
          auto it = impl_->runs.find(Impl::RunKey(p.id, c));
          if (it != impl_->runs.end() && (it->second->state == "running" ||
                                          it->second->state == "starting" ||
                                          it->second->state == "unready"))
            saved.push_back(
                {{"project_id", text::Utf8Text(p.id)}, {"config_id", c["id"]}});
        }
      return {{"ok", impl_->store.SetSetting(
                         L"service_update_restart",
                         text::WideText(Json{{"version", request.at("version")},
                                             {"services", saved}}
                                            .dump()))}};
    }
    if (action == "cancel_checkpoint")
      return {{"ok", impl_->store.SetSetting(L"service_update_restart", L"")}};
    if (action == "restore") {
      auto raw = impl_->store.GetSetting(L"service_update_restart");
      if (raw.empty())
        return {{"ok", true}};
      auto saved = Json::parse(text::Utf8Text(raw));
      auto version_parts = [](std::string value) {
        std::array<unsigned long, 4> parts{};
        std::istringstream input(value);
        std::string piece;
        size_t index = 0;
        while (index < parts.size() && std::getline(input, piece, '.'))
          parts[index++] = std::stoul(piece);
        return parts;
      };
      if (version_parts(saved.at("version").get<std::string>()) >
          version_parts(request.at("version").get<std::string>()))
        return {{"ok", true}};
      impl_->store.SetSetting(L"service_update_restart", L"");
      for (const auto &entry : saved.at("services")) {
        auto pid = W(entry, "project_id");
        auto configs = impl_->Configs(pid);
        for (const auto &c : configs)
          if (c["id"] == entry["config_id"]) {
            try {
              impl_->Start(pid, c);
            } catch (...) {
            }
          }
      }
      return {{"ok", true}};
    }
    if (action == "projects") {
      Json list = Json::array();
      for (const auto &p : projects)
        list.push_back({{"id", text::Utf8Text(p.id)},
                        {"name", text::Utf8Text(p.name)},
                        {"directory", text::Utf8Text(p.folder)}});
      return {{"ok", true}, {"projects", list}};
    }
    auto p = std::find_if(projects.begin(), projects.end(),
                          [&](const auto &p) { return p.id == project; });
    if (p == projects.end())
      throw std::runtime_error("项目不存在");
    auto configs = impl_->Configs(project);
    if (action == "stop_project") {
      for (auto &[key, run] : impl_->runs)
        if (key.starts_with(text::Utf8Text(project) + "/")) {
          run->restart_pending = false;
          impl_->Stop(*run);
        }
      return {{"ok", true}};
    }
    if (action == "save") {
      Json c = request.at("configuration");
      if (W(c, "name").empty() || W(c, "command").empty())
        throw std::runtime_error("名称和启动命令不能为空");
      for (const char *field :
           {"name", "command", "directory", "health_url", "id"}) {
        auto value = W(c, field);
        if (value.size() > 32768 || value.find(L'\0') != std::wstring::npos)
          throw std::runtime_error("运行配置包含无效内容或过长字段");
      }
      if (W(c, "directory").empty())
        c["directory"] = text::Utf8Text(p->folder);
      if (!LocalUrl(W(c, "health_url")))
        throw std::runtime_error("就绪检查请使用本机 HTTP/HTTPS 地址");
      if (!std::filesystem::is_directory(W(c, "directory")))
        throw std::runtime_error("工作目录不存在");
      if (c.contains("environment")) {
        if (!c["environment"].is_object())
          throw std::runtime_error("环境变量格式错误");
        for (auto &[k, v] : c["environment"].items())
          if (k.empty() || k.find_first_of("=\r\n") != std::string::npos ||
              k.find('\0') != std::string::npos || !v.is_string() ||
              v.get_ref<const std::string &>().find('\0') != std::string::npos)
            throw std::runtime_error("环境变量格式错误");
      }
      const auto requestedId = W(request, "config_id");
      if (!requestedId.empty()) {
        if (!W(c, "id").empty() && W(c, "id") != requestedId)
          throw std::runtime_error("config_id 与 configuration.id 不一致");
        c["id"] = text::Utf8Text(requestedId);
      }
      if (!c.contains("id") || W(c, "id").empty()) {
        auto same =
            std::find_if(configs.begin(), configs.end(),
                         [&](const auto &old) { return SameService(old, c); });
        if (same != configs.end()) {
          bool unchanged = true;
          for (auto field = c.begin(); field != c.end(); ++field)
            if (!same->contains(field.key()) ||
                same->at(field.key()) != field.value())
              unchanged = false;
          if (unchanged)
            return {{"ok", true},
                    {"configuration", *same},
                    {"configuration_created", false}};
          return {{"ok", false},
                  {"config_id", same->at("id")},
                  {"error",
                   "同名同目录服务已存在；修正命令请沿用此 config_id 调用 "
                   "service_configure，不要新建配置"}};
        }
        c["id"] = Id();
      }
      auto it =
          std::find_if(configs.begin(), configs.end(), [&](const auto &old) {
            return old.at("id") == c.at("id");
          });
      if (!requestedId.empty() && it == configs.end())
        throw std::runtime_error("指定的运行配置不存在，请先查询 service_list");
      if (std::any_of(configs.begin(), configs.end(), [&](const auto &old) {
            return old.at("id") != c.at("id") && SameService(old, c);
          }))
        throw std::runtime_error(
            "同名同目录服务已存在，请修改原配置或使用不同名称");
      if (it != configs.end()) {
        auto merged = *it;
        merged.update(c);
        c = std::move(merged);
      }
      auto live = impl_->runs.find(Impl::RunKey(project, c));
      bool restart = false;
      if (live != impl_->runs.end()) {
        impl_->Poll(*live->second);
        const bool changed = it != configs.end() &&
                             (W(*it, "command") != W(c, "command") ||
                              W(*it, "directory") != W(c, "directory") ||
                              W(*it, "health_url") != W(c, "health_url") ||
                              it->value("environment", Json::object()) !=
                                  c.value("environment", Json::object()));
        restart =
            changed &&
            (live->second->restart_pending ||
             (live->second->process &&
              WaitForSingleObject(live->second->process, 0) != WAIT_OBJECT_0));
      }
      if (c.value("default", configs.empty())) {
        c["default"] = true;
        for (auto &other : configs)
          other["default"] = false;
      }
      if (it == configs.end())
        configs.push_back(c);
      else
        *it = c;
      if (std::none_of(configs.begin(), configs.end(), [](const auto &other) {
            return other.value("default", false);
          }))
        configs.front()["default"] = true;
      c = *std::find_if(configs.begin(), configs.end(), [&](const auto &other) {
        return other["id"] == c["id"];
      });
      if (!impl_->store.SetSetting(Key(project),
                                   text::WideText(configs.dump())))
        throw std::runtime_error("配置保存失败");
      Json result{
          {"ok", true}, {"configuration", c}, {"restart_scheduled", restart}};
      if (restart) {
        live->second->restart_pending = true;
        live->second->restart_config = c;
        live->second->restart_wait = 0;
        impl_->Stop(*live->second);
        impl_->wake.notify_all();
        result["service"] = impl_->Status(project, c);
      }
      return result;
    }
    if (action == "list") {
      Json list = Json::array();
      for (const auto &c : configs) {
        auto status = impl_->Status(project, c);
        // Only the native editor requests values; routine MCP status/logs omit
        // them.
        if (request.value("include_environment", false))
          status["environment"] = c.value("environment", Json::object());
        list.push_back(std::move(status));
      }
      return {{"ok", true}, {"configurations", list}};
    }
    std::string id = request.value("config_id", std::string{});
    auto it = std::find_if(configs.begin(), configs.end(), [&](const auto &c) {
      return id.empty() ? c.value("default", false) : c.at("id") == id;
    });
    if (it == configs.end() && id.empty() && !configs.empty())
      it = configs.begin();
    if (it == configs.end())
      throw std::runtime_error("请先配置项目服务");
    const auto key = Impl::RunKey(project, *it);
    auto live = impl_->runs.find(key);
    if (action == "delete") {
      if (live != impl_->runs.end()) {
        impl_->Poll(*live->second);
        if (live->second->process &&
            WaitForSingleObject(live->second->process, 0) != WAIT_OBJECT_0)
          throw std::runtime_error("请先停止服务");
        impl_->runs.erase(live);
      }
      configs.erase(it);
      if (!configs.empty() &&
          std::none_of(configs.begin(), configs.end(),
                       [](const auto &c) { return c.value("default", false); }))
        configs.front()["default"] = true;
      if (!impl_->store.SetSetting(Key(project),
                                   text::WideText(configs.dump())))
        throw std::runtime_error("删除失败");
      return {{"ok", true}};
    }
    if (action == "start")
      return {{"ok", true}, {"service", impl_->Start(project, *it)}};
    if (action == "force_stop") {
      if (live != impl_->runs.end()) {
        live->second->restart_pending = false;
        impl_->Poll(*live->second);
        if (live->second->state != "stopped" && live->second->state != "failed")
          impl_->ForceStop(*live->second);
        const auto status = impl_->Status(project, *it);
        if (status.value("state", std::string{}) != "stopped" &&
            status.value("state", std::string{}) != "failed")
          return {{"ok", false},
                  {"error", live->second->error},
                  {"service", status}};
      }
      return {{"ok", true}, {"service", impl_->Status(project, *it)}};
    }
    if (action == "stop" || action == "restart") {
      if (live != impl_->runs.end()) {
        live->second->restart_pending = action == "restart";
        live->second->restart_config = *it;
        impl_->Stop(*live->second);
        if (live->second->state == "stop_failed")
          return {{"ok", false},
                  {"error", live->second->error},
                  {"service", impl_->Status(project, *it)}};
        if (action == "restart" && live->second->state != "stopped" &&
            live->second->state != "failed") {
          impl_->wake.notify_all();
          return {{"ok", true}, {"service", impl_->Status(project, *it)}};
        }
        live->second->restart_pending = false;
      }
      return {{"ok", true},
              {"service", action == "restart" ? impl_->Start(project, *it)
                                              : impl_->Status(project, *it)}};
    }
    if (action == "logs") {
      std::string content;
      if (live != impl_->runs.end()) {
        std::ifstream in(live->second->log, std::ios::binary);
        if (in) {
          in.seekg(0, std::ios::end);
          auto size = in.tellg();
          in.seekg(std::max<std::streamoff>(
              0, static_cast<std::streamoff>(size) - 65536));
          content.assign(std::istreambuf_iterator<char>(in), {});
        }
      }
      return {{"ok", true},
              {"service", impl_->Status(project, *it)},
              {"generation",
               live != impl_->runs.end()
                   ? text::Utf8Text(live->second->log.stem().wstring())
                   : std::string{}},
              {"log", content}};
    }
    if (action == "status")
      return {{"ok", true}, {"service", impl_->Status(project, *it)}};
    throw std::runtime_error("未知服务操作");
  } catch (const std::exception &e) {
    return {{"ok", false}, {"error", e.what()}};
  }
}
std::wstring StateText(std::string_view s) {
  if (s == "running")
    return L"运行中";
  if (s == "starting")
    return L"启动中";
  if (s == "stopping")
    return L"停止中";
  if (s == "stop_failed")
    return L"停止失败";
  if (s == "failed")
    return L"启动失败";
  if (s == "unready")
    return L"未就绪";
  return L"已停止";
}
std::wstring WithCodexTools(std::wstring command, std::wstring_view project,
                            const std::filesystem::path &helper) {
  // Inject only into Codex commands, preserving custom command arguments and
  // global settings. JSON string encoding is valid for TOML basic strings.
  // Match an executable token, including quoted paths and PowerShell &
  // invocation.
  const std::wregex token(
      LR"((^|[;&|]\s*|^\s*&\s*)\s*("[^"]+"|'[^']+'|[^\s;&|]+))");
  size_t insertion = std::wstring::npos;
  for (std::wsregex_iterator it(command.begin(), command.end(), token), end;
       it != end; ++it) {
    auto executable = (*it)[2].str();
    if (executable.size() > 1 &&
        (executable.front() == L'"' || executable.front() == L'\''))
      executable = executable.substr(1, executable.size() - 2);
    auto filename = std::filesystem::path(executable).filename().wstring();
    std::transform(filename.begin(), filename.end(), filename.begin(),
                   ::towlower);
    if (filename == L"codex" || filename == L"codex.cmd" ||
        filename == L"codex.exe" || filename == L"codex.ps1") {
      insertion = static_cast<size_t>((*it).position(2) + (*it).length(2));
      break;
    }
  }
  if (insertion == std::wstring::npos)
    return command;
  // TOML literal strings avoid embedded double quotes: Windows PowerShell
  // and .cmd shims remove those quotes during native argument marshalling.
  auto literal = [](std::string value) {
    return value.find('\'') == std::string::npos ? "'" + value + "'"
                                                 : "'''" + value + "'''";
  };
  const auto config = "mcp_servers.aicli_services={command=" +
                      literal(text::Utf8Text(helper.wstring())) +
                      ",args=['--mcp','--project'," +
                      literal(text::Utf8Text(project)) +
                      "],tool_timeout_sec=30}";
  std::wstring quoted = text::WideText(config);
  size_t pos = 0;
  while ((pos = quoted.find(L'\'', pos)) != std::wstring::npos) {
    quoted.insert(pos, L"'");
    pos += 2;
  }
  std::wstring injected;
  // Keep the native TUI's timer and shimmer active in the embedded terminal.
  // An explicit per-project preference remains authoritative.
  if (command.find(L"tui.animations") == std::wstring::npos)
    injected += L" -c tui.animations=true";
  if (command.find(L"mcp_servers.aicli_services") == std::wstring::npos)
    injected += L" -c '" + quoted + L"'";
  if (command.find(L"[AiCli project services]") == std::wstring::npos) {
    auto policy = text::WideText(std::string("developer_instructions=") +
                                 literal(std::string(CodexServicePolicy)));
    size_t at = 0;
    while ((at = policy.find(L'\'', at)) != std::wstring::npos) {
      policy.insert(at, L"'");
      at += 2;
    }
    injected += L" -c '" + policy + L"'";
  }
  command.insert(insertion, injected);
  return command;
}
std::filesystem::path PrepareCodexStartupScript(
    const std::wstring &command, std::wstring_view project,
    const std::filesystem::path &helper, const std::filesystem::path &directory,
    const std::filesystem::path &script_root) {
  const auto injected = WithCodexTools(command, project, helper);
  if (injected == command &&
      command.find(L"[AiCli project services]") == std::wstring::npos)
    return {};
  return PrepareAiStartupScript(injected, directory, script_root, command);
}
std::filesystem::path
PrepareAiStartupScript(const std::wstring &command,
                       const std::filesystem::path &directory,
                       const std::filesystem::path &script_root,
                       const std::wstring &history_command,
                       const std::wstring &shell_bootstrap) {
  const auto root = script_root.empty()
                        ? std::filesystem::path(DefaultDataDirectory()) /
                              L"runtime" / L"codex"
                        : script_root;
  std::filesystem::create_directories(root);
  // Recover files left by a forced application exit, without touching live
  // scripts belonging to another session or arbitrary user files.
  for (const auto &entry : std::filesystem::directory_iterator(root)) {
    std::error_code error;
    if (entry.is_regular_file() && !entry.is_symlink() &&
        entry.path().filename().wstring().starts_with(L"aicli-codex-") &&
        entry.path().extension() == L".ps1" &&
        std::filesystem::file_time_type::clock::now() -
                entry.last_write_time() >
            std::chrono::hours(48))
      std::filesystem::remove(entry.path(), error);
  }
  const auto script = root / (L"aicli-codex-" + text::WideText(Id()) + L".ps1");
  auto literal = [](std::wstring value) {
    size_t at = 0;
    while ((at = value.find(L'\'', at)) != std::wstring::npos) {
      value.insert(at, L"'");
      at += 2;
    }
    return L"'" + value + L"'";
  };
  const auto history = root / L"ai-terminal-history.txt";
  (void)
      directory; // CreateProcess already sets the project's working directory.
  // A separate PSReadLine file prevents legacy injected commands from the
  // user's console history entering AiCli. Keep normal shell input and seed
  // only the command saved in project settings, before adding MCP arguments.
  auto saved = history_command.empty() ? command : history_command;
  std::wstring historyEntry;
  for (size_t i = 0; i < saved.size(); ++i) {
    if (saved[i] == L'\r' && i + 1 < saved.size() && saved[i + 1] == L'\n')
      continue;
    if (saved[i] == L'\n' || saved[i] == L'\r')
      historyEntry += L"`\n";
    else
      historyEntry += saved[i];
  }
  if (!saved.empty()) historyEntry += L"\n";
  auto body = std::wstring(L"if (Get-Module -ListAvailable PSReadLine) {\r\n"
                           L"  Import-Module PSReadLine\r\n"
                           L"  [IO.File]::AppendAllText(") +
              literal(history.wstring()) + L", " + literal(historyEntry) +
              L", [Text.UTF8Encoding]::new($false))\r\n"
              L"  Set-PSReadLineOption -HistorySavePath " +
              literal(history.wstring()) + L"\r\n}\r\n";
  body += shell_bootstrap;
  if (!command.empty()) body += command + L"\r\n";
  std::ofstream file(script, std::ios::binary);
  file << "\xEF\xBB\xBF" << text::Utf8Text(body);
  file.close();
  if (!file) {
    std::error_code error;
    std::filesystem::remove(script, error);
    throw std::runtime_error("无法保存 AI 终端启动文件");
  }
  return script;
}
std::wstring WithAiTools(std::wstring command, std::wstring_view agent,
                         std::wstring_view project,
                         const std::filesystem::path &helper) {
  if (agent == L"Codex")
    return WithCodexTools(std::move(command), project, helper);
  if (agent != L"Claude" ||
      command.find(L"aicli_services") != std::wstring::npos)
    return command;
  const std::wregex token(
      LR"((^|[;&|]\s*|^\s*&\s*)\s*("[^"]+"|'[^']+'|[^\s;&|]+))");
  for (std::wsregex_iterator it(command.begin(), command.end(), token), end;
       it != end; ++it) {
    auto executable = (*it)[2].str();
    if (executable.size() > 1 &&
        (executable.front() == L'"' || executable.front() == L'\''))
      executable = executable.substr(1, executable.size() - 2);
    auto name = std::filesystem::path(executable).filename().wstring();
    std::transform(name.begin(), name.end(), name.begin(), ::towlower);
    if (name != L"claude" && name != L"claude.cmd" && name != L"claude.exe" &&
        name != L"claude.ps1")
      continue;
    const Json config{
        {"mcpServers",
         {{"aicli_services",
           {{"command", text::Utf8Text(helper.wstring())},
            {"args", {"--mcp", "--project", text::Utf8Text(project)}}}}}}};
    auto quoted = text::WideText(config.dump());
    size_t at = 0;
    while ((at = quoted.find(L'\'', at)) != std::wstring::npos) {
      quoted.insert(at, L"'");
      at += 2;
    }
    command.insert(static_cast<size_t>((*it).position(2) + (*it).length(2)),
                   L" --mcp-config '" + quoted + L"'");
    break;
  }
  return command;
}
} // namespace aicli::services
