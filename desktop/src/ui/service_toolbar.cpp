#include "ui/service_toolbar.h"
#include "core/text_utils.h"
#include "ui/drawing_utils.h"
#include "ui/rounded_context_menu.h"
#include "ui/service_output_panel.h"
#include "ui/service_panel_controls.h"
#include "ui/service_state_icon.h"
#include <commctrl.h>
#include <condition_variable>
#include <deque>
#include <dwmapi.h>
#include <fstream>
#include <mutex>
#include <shobjidl.h>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <windowsx.h>

namespace aicli::ui {
namespace {
constexpr UINT kResult = WM_APP + 80;
constexpr UINT_PTR kSpinnerTimer = 1;
enum {
  Select = 10,
  Name,
  Command,
  Directory,
  Health,
  Environment,
  Default,
  Save,
  Add,
  Remove,
  Start,
  Stop,
  Logs,
  Status,
  ConfigTab,
  LogTab,
  Advanced,
  Browse
};
std::wstring Text(HWND h) {
  int n = GetWindowTextLengthW(h);
  std::wstring s(n + 1, L'\0');
  GetWindowTextW(h, s.data(), n + 1);
  s.resize(n);
  return s;
}
std::wstring W(const services::Json &j, const char *key) {
  const auto value = j.value(key, std::string{});
  auto wide = text::WideText(value);
  if (!value.empty() && wide.empty()) {
    const auto count = MultiByteToWideChar(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    wide.resize(count);
    MultiByteToWideChar(CP_UTF8, 0, value.data(),
                        static_cast<int>(value.size()), wide.data(), count);
  }
  return wide;
}
} // namespace
struct ServiceToolbar::Impl {
  services::Manager &manager;
  std::function<ThemePalette()> palette;
  HWND toolbar{}, owner{}, panel{}, tooltip{}, fields[32]{};
  HFONT font{};
  HFONT title_font{}, small_font{}, mono_font{};
  HBRUSH brush{};
  HBRUSH list_brush{};
  Project project;
  services::Json configurations = services::Json::array();
  std::string selected;
  std::string loaded_id;
  std::wstring panel_project;
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<services::Json> queue;
  std::deque<services::Json> results;
  bool closing{}, project_dirty{}, editing_new{}, form_dirty{}, loading{};
  uint64_t form_revision{};
  std::wstring worker_project;
  std::string worker_selection;
  std::string worker_output;
  bool output_enabled{};
  std::unique_ptr<ServiceOutputPanel> output;
  std::thread worker;
  int hover = -1;
  std::wstring notice;
  bool logs_page{}, advanced_open{}, suppress_choices{};
  bool default_checked{};
  bool choice_tracking{};
  std::unordered_set<std::string> pending_actions;
  std::wstring start_tip, stop_tip;
  bool spinner_timer{};
  float spinner_angle = -90.f;
  ServiceStateIcon Icon() {
    const auto current = Current();
    return ServiceIconForState(current.value("state", std::string("stopped")),
                               pending_actions.contains(selected),
                               current.value("restart_pending", false));
  }
  void SyncSpinner() {
    const bool animate =
        !project.id.empty() && Icon() == ServiceStateIcon::Loading;
    if (animate && !spinner_timer) {
      spinner_angle = -90.f;
      spinner_timer = SetTimer(toolbar, kSpinnerTimer, 75, nullptr) != 0;
    } else if (!animate && spinner_timer) {
      KillTimer(toolbar, kSpinnerTimer);
      spinner_timer = false;
    }
  }
  RECT body{}, sidebar{};
  OverlayScrollbar log_scrollbar, list_scrollbar;
  Impl(services::Manager &m, std::function<ThemePalette()> p)
      : manager(m), palette(std::move(p)) {}
  ~Impl() {
    {
      std::scoped_lock lock(mutex);
      closing = true;
      cv.notify_all();
    }
    if (worker.joinable())
      worker.join();
    if (panel)
      DestroyWindow(panel);
    if (tooltip)
      DestroyWindow(tooltip);
    if (toolbar)
      DestroyWindow(toolbar);
    if (font)
      DeleteObject(font);
    if (title_font)
      DeleteObject(title_font);
    if (small_font)
      DeleteObject(small_font);
    if (mono_font)
      DeleteObject(mono_font);
    if (brush)
      DeleteObject(brush);
    if (list_brush)
      DeleteObject(list_brush);
  }
  void Enqueue(services::Json j) {
    if (!j.contains("project_id"))
      j["project_id"] = text::Utf8Text(project.id);
    std::scoped_lock lock(mutex);
    queue.push_back(std::move(j));
    cv.notify_all();
  }
  void Action(const char *action) {
    if (pending_actions.contains(selected))
      return;
    pending_actions.insert(selected);
    notice.clear();
    Enqueue({{"action", action}, {"config_id", selected}});
    InvalidateRect(toolbar, nullptr, FALSE);
    UpdateButtons();
  }
  void StartOrRestart() {
    const auto state = Current().value("state", std::string("stopped"));
    if (state == "stopping" || state == "stop_failed")
      return;
    if (state == "starting" || Current().value("restart_pending", false))
      return;
    // Resolve the actual state in the worker, not the 800ms-old toolbar
    // snapshot. A second click immediately after start must also restart.
    Action("start_or_restart");
  }
  void StopService() {
    const auto state = Current().value("state", std::string("stopped"));
    if (state == "stopped" || state == "failed")
      return;
    Action(state == "stopping" || state == "stop_failed" ? "force_stop"
                                                         : "stop");
  }
  void UpdateButtons() {
    SyncSpinner();
    const auto state = Current().value("state", std::string("stopped"));
    const bool pending = pending_actions.contains(selected);
    start_tip = state == "starting"   ? L"启动中，正在等待服务就绪"
                : state == "stopping" ? L"等待停止完成"
                : state == "stop_failed" ? L"请先重试停止服务"
                : state == "running" || state == "unready" ? L"重启项目服务"
                                                           : L"启动项目服务";
    stop_tip = state == "stopping"      ? L"强制停止服务及子进程"
               : state == "stop_failed" ? L"重试强制停止"
                                        : L"停止项目服务";
    auto error = W(Current(), "error");
    if (!error.empty())
      stop_tip += L"\n" + error;
    if (tooltip)
      for (int i = 1; i <= 2; ++i) {
        TOOLINFOW info{sizeof(info)};
        info.hwnd = toolbar;
        info.uId = i;
        info.lpszText = (i == 1 ? start_tip : stop_tip).data();
        SendMessageW(tooltip, TTM_UPDATETIPTEXTW, 0,
                     reinterpret_cast<LPARAM>(&info));
      }
    if (fields[Start])
      EnableWindow(fields[Start],
                   !selected.empty() && !pending && state != "stopping" &&
                       state != "starting" && state != "stop_failed");
    if (fields[Stop]) {
      EnableWindow(fields[Stop], !selected.empty() && !pending &&
                                     state != "stopped" && state != "failed");
      const auto title = state == "stopping"      ? L"■  强制停止"
                         : state == "stop_failed" ? L"■  重试停止"
                                                  : L"■  停止";
      if (Text(fields[Stop]) != title)
        SetWindowTextW(fields[Stop], title);
    }
  }
  services::Json Current() {
    for (const auto &c : configurations)
      if (c.value("id", std::string{}) == selected)
        return c;
    return services::Json::object();
  }
  void UpdateProject(const Project *p) {
    auto id = p ? p->id : L"";
    const bool changed = id != project.id;
    if (id != project.id) {
      if (panel)
        DestroyWindow(panel);
      project = p ? *p : Project{};
      editing_new = false;
      selected.clear();
      loaded_id.clear();
      form_dirty = false;
      configurations = services::Json::array();
      if (output)
        output->SetProject(id);
      notice.clear();
      pending_actions.clear();
      std::scoped_lock lock(mutex);
      worker_project = id;
      worker_selection.clear();
      worker_output.clear();
      project_dirty = true;
      cv.notify_all();
    } else if (p)
      project = *p;
    UpdateButtons();
    if (changed)
      InvalidateRect(toolbar, nullptr, FALSE);
  }
  void Begin() {
    worker = std::thread([this] {
      while (true) {
        services::Json request;
        std::wstring id;
        std::string chosen;
        {
          std::unique_lock lock(mutex);
          cv.wait_for(lock, std::chrono::milliseconds(800), [&] {
            return closing || project_dirty || !queue.empty();
          });
          if (closing)
            return;
          id = worker_project;
          chosen = worker_selection;
          if (output_enabled)
            chosen = worker_output;
          project_dirty = false;
          if (!queue.empty()) {
            request = queue.front();
            queue.pop_front();
          }
        }
        try {
          if (!request.is_null()) {
            if (request.value("action", std::string{}) == "start_or_restart") {
              auto status_request = request;
              status_request["action"] = "status";
              const auto status = manager.Request(status_request);
              const auto state =
                  status.value("service", services::Json::object())
                      .value("state", std::string("stopped"));
              request["action"] =
                  state == "running" || state == "unready"     ? "restart"
                  : state == "stopping" || state == "starting" ? "status"
                                                               : "start";
            }
            auto response = manager.Request(request);
            response["request"] = request;
            {
              std::scoped_lock lock(mutex);
              results.push_back(response);
            }
            PostMessageW(toolbar, kResult, 0, 0);
          }
          if (!id.empty()) {
            auto response = manager.Request({{"action", "list"},
                                             {"project_id", text::Utf8Text(id)},
                                             {"include_environment", true}});
            response["for_project"] = text::Utf8Text(id);
            if (!chosen.empty()) {
              auto logs = manager.Request({{"action", "logs"},
                                           {"project_id", text::Utf8Text(id)},
                                           {"config_id", chosen}});
              response["logs"] = logs.value("log", std::string{});
              response["log_generation"] =
                  logs.value("generation", std::string{});
              response["logs_for"] = chosen;
              response["log_error"] =
                  logs.contains("service")
                      ? logs["service"].value("error", std::string{})
                      : logs.value("error", std::string{});
            }
            {
              std::scoped_lock lock(mutex);
              results.push_back(response);
            }
            PostMessageW(toolbar, kResult, 0, 0);
          }
        } catch (const std::exception &e) {
          std::scoped_lock lock(mutex);
          results.push_back({{"request", {{"project_id", text::Utf8Text(id)}}},
                             {"ok", false},
                             {"error", e.what()}});
          PostMessageW(toolbar, kResult, 0, 0);
        }
      }
    });
  }
  void Drain() {
    // Native LISTBOX commits its click at mouse-up. A poll must not reset
    // its selection while USER32 is still tracking the pressed row.
    if (panel && choice_tracking)
      return;
    const auto before = Current();
    std::deque<services::Json> values;
    {
      std::scoped_lock lock(mutex);
      values.swap(results);
    }
    for (const auto &value : values) {
      if (value.contains("for_project") &&
          W(value, "for_project") == project.id && value.value("ok", false)) {
        auto previous = selected;
        const auto previous_choices = configurations;
        configurations = value.at("configurations");
        if (output) {
          output->Update(configurations);
          {
            std::scoped_lock lock(mutex);
            worker_output = output->ActiveId();
          }
          if (value.contains("logs")) {
            auto log = W(value, "logs");
            if (log.empty())
              log = W(value, "log_error");
            output->SetLog(value.value("logs_for", std::string{}), log,
                           W(value, "log_generation"));
          }
        }
        bool exists = false;
        for (const auto &c : configurations)
          exists |= c.value("id", std::string{}) == selected;
        if (!exists && !editing_new) {
          selected.clear();
          for (const auto &c : configurations)
            if (c.value("default", false)) {
              selected = c.at("id").get<std::string>();
              break;
            }
          if (selected.empty() && !configurations.empty())
            selected = configurations.front().at("id").get<std::string>();
        }
        {
          std::scoped_lock lock(mutex);
          worker_selection = selected;
        }
        if (panel && panel_project == project.id) {
          PopulateChoices();
          if (previous_choices != configurations)
            InvalidateRect(fields[Select], nullptr, FALSE);
          if (!editing_new && !form_dirty &&
              (previous != selected || loaded_id != selected)) {
            Load(Current());
            LayoutPanel();
          }
          auto current = Current();
          auto old_status = Text(fields[Status]);
          SetWindowTextW(fields[Status],
                         (services::StateText(
                              current.value("state", std::string("stopped"))) +
                          L"  " + W(current, "error") + L"  " + notice)
                             .c_str());
          if (old_status != Text(fields[Status]))
            InvalidateRect(panel, &body, FALSE);
          if (value.contains("logs") &&
              value.value("logs_for", std::string{}) == selected) {
            auto log = W(value, "logs");
            if (Text(fields[Logs]) != log) {
              const auto first =
                  SendMessageW(fields[Logs], EM_GETFIRSTVISIBLELINE, 0, 0);
              const auto scroll = ServicePanelScrollMetrics(fields[Logs]);
              const bool follow = scroll.position + scroll.viewport_extent >=
                                  scroll.content_extent;
              DWORD begin{}, end{};
              SendMessageW(fields[Logs], EM_GETSEL,
                           reinterpret_cast<WPARAM>(&begin),
                           reinterpret_cast<LPARAM>(&end));
              SetWindowTextW(fields[Logs], log.c_str());
              if (follow && begin == end) {
                SendMessageW(fields[Logs], EM_SETSEL, static_cast<WPARAM>(-1),
                             -1);
                SendMessageW(fields[Logs], EM_SCROLLCARET, 0, 0);
              } else {
                SendMessageW(fields[Logs], EM_SETSEL, begin, end);
                SendMessageW(fields[Logs], EM_LINESCROLL, 0, first);
              }
            }
          }
        }
      }
      if (value.contains("request")) {
        if (output && value.value("ok", false) &&
            value["request"].value("action", std::string{}) == "delete")
          output->CompleteClose(
              W(value["request"], "project_id"),
              value["request"].value("config_id", std::string{}), true);
        if (value["request"].value("close_tab", false)) {
          if (output)
            output->CompleteClose(
                W(value["request"], "project_id"),
                value["request"].value("config_id", std::string{}),
                value.value("ok", false));
          if (!value.value("ok", false))
            MessageBoxW(owner, W(value, "error").c_str(), L"服务未能关闭",
                        MB_OK | MB_ICONWARNING);
          if (W(value["request"], "project_id") != project.id)
            continue;
        }
        if (W(value["request"], "project_id") != project.id)
          continue;
        pending_actions.erase(
            value["request"].value("config_id", std::string{}));
        InvalidateRect(toolbar, nullptr, FALSE);
        notice = value.value("ok", false) ? L"" : W(value, "error");
        auto action = value["request"].value("action", std::string{});
        if (value.contains("service")) {
          const auto &service = value["service"];
          for (auto &config : configurations)
            if (config.value("id", std::string{}) ==
                service.value("id", std::string{}))
              for (const char *key : {"state", "error", "exit_code",
                                      "restart_pending", "forced_stop"})
                if (service.contains(key))
                  config[key] = service[key];
        }
        if (!value.value("ok", false) &&
            !value["request"].value("close_tab", false) &&
            (action == "start" || action == "restart" || action == "stop" ||
             action == "force_stop" || action == "start_or_restart"))
          MessageBoxW(panel ? panel : owner, notice.c_str(), L"服务操作失败",
                      MB_OK | MB_ICONWARNING);
        if (output && value.value("ok", false) &&
            (action == "start" || action == "restart")) {
          output->Open(value["request"].value("config_id", selected));
          if (!value.value("ok", false))
            output->SetLog(output->ActiveId(), notice);
        }
        const bool stale_save =
            value["request"].value("action", std::string{}) == "save" &&
            value["request"].value("form_revision", uint64_t{}) !=
                form_revision;
        if (!value.value("ok", false) && panel && panel_project == project.id) {
          SetWindowTextW(fields[Status], notice.c_str());
          InvalidateRect(panel, &body, FALSE);
        }
        if (!stale_save && value.value("ok", false) &&
            value["request"].value("action", std::string{}) == "save") {
          selected = value["configuration"].at("id").get<std::string>();
          editing_new = false;
          form_dirty = false;
          notice = value.value("restart_scheduled", false)
                       ? L"配置已保存，正在重启服务"
                       : L"配置已保存";
        }
        if (panel && value.value("ok", false) &&
            (value["request"].value("action", std::string{}) == "save" ||
             value["request"].value("action", std::string{}) == "delete")) {
          if (value["request"].value("action", std::string{}) == "save") {
            auto c = value["configuration"];
            bool found = false;
            for (auto &old : configurations)
              if (old["id"] == c["id"]) {
                old = c;
                found = true;
              }
            if (!found)
              configurations.push_back(c);
          } else {
            configurations.erase(
                std::remove_if(configurations.begin(), configurations.end(),
                               [&](const auto &c) {
                                 return c["id"] ==
                                        value["request"]["config_id"];
                               }),
                configurations.end());
            selected.clear();
          }
          if (!stale_save)
            Populate();
          else
            PopulateChoices();
          LayoutPanel();
          RefreshWorker();
        }
      }
    }
    const auto after = Current();
    UpdateButtons();
    if (notice.empty() &&
        before.value("state", std::string{}) != "stop_failed" &&
        after.value("state", std::string{}) == "stop_failed")
      MessageBoxW(panel ? panel : owner, W(after, "error").c_str(),
                  L"服务未能停止", MB_OK | MB_ICONWARNING);
    if (before.value("restart_pending", false) &&
        after.value("state", std::string{}) == "failed")
      MessageBoxW(panel ? panel : owner, W(after, "error").c_str(),
                  L"服务重启失败", MB_OK | MB_ICONWARNING);
    if (W(before, "name") != W(after, "name") ||
        W(before, "state") != W(after, "state") ||
        W(before, "error") != W(after, "error") ||
        before.value("restart_pending", false) !=
            after.value("restart_pending", false))
      InvalidateRect(toolbar, nullptr, FALSE);
  }
  void RefreshWorker() {
    std::scoped_lock lock(mutex);
    worker_selection = selected;
    worker_output = output ? output->ActiveId() : std::string{};
    project_dirty = true;
    cv.notify_all();
  }
  int At(POINT p) {
    RECT r{};
    GetClientRect(toolbar, &r);
    if (p.y < 0 || p.y >= r.bottom || p.x < 0 || p.x >= r.right)
      return -1;
    const int cell = std::max(1, MulDiv(30, GetDpiForWindow(toolbar), 96));
    const int buttons = cell * 3;
    return p.x < r.right - buttons ? 0 : 1 + (p.x - (r.right - buttons)) / cell;
  }
  void SetHover(int next) {
    if (hover == next)
      return;
    RECT client{};
    GetClientRect(toolbar, &client);
    const int cell = MulDiv(30, GetDpiForWindow(toolbar), 96);
    for (int index : {hover, next})
      if (index >= 1 && index <= 3) {
        RECT dirty{client.right - 3 * cell + (index - 1) * cell, 0,
                   client.right - 3 * cell + index * cell, client.bottom};
        InvalidateRect(toolbar, &dirty, FALSE);
      }
    hover = next;
  }
  void Draw(HDC dc) {
    auto theme = palette();
    RECT r{};
    GetClientRect(toolbar, &r);
    const int cell = MulDiv(30, GetDpiForWindow(toolbar), 96),
              buttons = cell * 3;
    HBRUSH b = CreateSolidBrush(theme.titlebar);
    FillRect(dc, &r, b);
    DeleteObject(b);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, font);
    auto c = Current();
    auto state = c.value("state", std::string("stopped"));
    const bool pending = pending_actions.contains(selected);
    bool busy = state == "running" || state == "starting" ||
                state == "unready" || state == "stopping";
    RECT arrow{Scale(2), 0, Scale(18), r.bottom};
    SetTextColor(dc, theme.titlebar_muted);
    DrawTextW(dc, L"▾", -1, &arrow, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    RECT label{Scale(22), 0, r.right - buttons - Scale(22), r.bottom};
    SetTextColor(dc, theme.titlebar_text);
    std::wstring name = project.id.empty() ? L"项目服务"
                        : c.empty()        ? L"配置运行"
                                           : W(c, "name");
    if (state == "stopping")
      name += c.value("restart_pending", false) ? L" · 重启中" : L" · 停止中";
    else if (state == "stop_failed")
      name += L" · 停止失败";
    else if (pending)
      name += L" · 处理中";
    if (label.right > label.left)
      DrawTextW(dc, name.c_str(), -1, &label,
                DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    if (!c.empty() && label.right - label.left > 70) {
      HBRUSH dot = CreateSolidBrush(
          state == "running"                            ? theme.success
          : state == "failed" || state == "stop_failed" ? theme.danger
          : busy                                        ? theme.warning
                                                        : theme.muted);
      auto old = SelectObject(dc, dot);
      const int dot_x = r.right - buttons - Scale(14), dot_y = r.bottom / 2;
      Ellipse(dc, dot_x - Scale(3), dot_y - Scale(3), dot_x + Scale(3),
              dot_y + Scale(3));
      SelectObject(dc, old);
      DeleteObject(dot);
    }
    for (int i = 1; i <= 3; ++i) {
      RECT button{r.right - buttons + (i - 1) * cell, 2,
                  r.right - buttons + i * cell, r.bottom - 2};
      if (hover == i) {
        RECT background = button;
        const int inset = MulDiv(2, GetDpiForWindow(toolbar), 96);
        InflateRect(&background, -inset, -inset);
        DrawSmoothRoundedRect(
            dc, background,
            static_cast<float>(MulDiv(6, GetDpiForWindow(toolbar), 96)),
            theme.titlebar_hover, theme.titlebar_hover, 0);
      }
      const bool disabled =
          project.id.empty() ||
          (i == 1 &&
           (pending || state == "starting" || state == "stopping" ||
            state == "stop_failed" || c.value("restart_pending", false))) ||
          (i == 2 && (pending || state == "stopped" || state == "failed"));
      SetTextColor(dc, disabled         ? theme.muted
                       : i == 1         ? theme.success
                       : i == 2 && busy ? theme.danger
                                        : theme.titlebar_text);
      if (i == 1) {
        DrawServiceStateIcon(dc, button, Icon(),
                             Icon() == ServiceStateIcon::Loading ? theme.warning
                             : disabled                          ? theme.muted
                                        : theme.success,
                             spinner_angle);
        continue;
      }
      const wchar_t *symbol = i == 2 ? L"■" : L"≡";
      DrawTextW(dc, symbol, -1, &button,
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    }
  }
  void Paint() {
    PAINTSTRUCT ps{};
    auto target = BeginPaint(toolbar, &ps);
    RECT client{};
    GetClientRect(toolbar, &client);
    {
      BufferedWindowPaint buffer(target, client, ps.rcPaint);
      Draw(buffer.dc());
    }
    EndPaint(toolbar, &ps);
  }
  void Menu() {
    if (project.id.empty())
      return;
    RECT r{};
    GetWindowRect(toolbar, &r);
    std::vector<RoundedContextMenuEntry> entries;
    for (size_t i = 0; i < configurations.size(); ++i)
      entries.push_back({100 + static_cast<int>(i),
                         W(configurations[i], "name"),
                         configurations[i].at("id") == selected ? L"✓" : L""});
    entries.push_back(
        {1, L"运行配置与日志", L"", true, false, !entries.empty()});
    RoundedContextMenuOptions o;
    o.owner = owner;
    o.screen_position = {r.left, r.bottom};
    o.palette = palette();
    o.text_font = font;
    o.width = 260;
    auto chosen = ShowRoundedContextMenu(o, entries);
    if (!chosen)
      return;
    if (chosen->command == 1)
      Show();
    else {
      selected =
          configurations.at(chosen->command - 100).at("id").get<std::string>();
      {
        std::scoped_lock lock(mutex);
        worker_selection = selected;
        project_dirty = true;
        cv.notify_all();
      }
      if (panel)
        Populate();
      UpdateButtons();
      InvalidateRect(toolbar, nullptr, FALSE);
    }
  }
  void Click(int at) {
    if (project.id.empty())
      return;
    if (at == 0) {
      Menu();
      return;
    }
    if (at == 3 || Current().empty()) {
      Show();
      return;
    }
    if (at == 1)
      StartOrRestart();
    if (at == 2)
      StopService();
  }
  static LRESULT CALLBACK ToolbarProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<Impl *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
      self = static_cast<Impl *>(
          reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
      SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
      return DefWindowProcW(h, m, w, l);
    if (m == WM_PAINT) {
      self->Paint();
      return 0;
    }
    if (m == WM_PRINTCLIENT) {
      self->Draw(reinterpret_cast<HDC>(w));
      return 0;
    }
    if (m == WM_ERASEBKGND)
      return 1;
    if (m == WM_SIZE && self->tooltip) {
      RECT rect{};
      GetClientRect(h, &rect);
      int cell = MulDiv(30, GetDpiForWindow(h), 96);
      for (int i = 1; i <= 3; ++i) {
        TOOLINFOW info{sizeof(info)};
        info.hwnd = h;
        info.uId = i;
        info.rect = {rect.right - 3 * cell + (i - 1) * cell, 0,
                     rect.right - 3 * cell + i * cell, rect.bottom};
        SendMessageW(self->tooltip, TTM_NEWTOOLRECTW, 0,
                     reinterpret_cast<LPARAM>(&info));
      }
    }
    if (m == kResult) {
      self->Drain();
      return 0;
    }
    if (m == WM_TIMER && w == kSpinnerTimer) {
      self->spinner_angle += 18.f;
      if (self->spinner_angle >= 360.f)
        self->spinner_angle -= 360.f;
      RECT rect{};
      GetClientRect(h, &rect);
      const int cell = self->Scale(30);
      rect.left = rect.right - 3 * cell;
      rect.right = rect.left + cell;
      InvalidateRect(h, &rect, FALSE);
      return 0;
    }
    if (m == WM_MOUSEMOVE) {
      self->SetHover(self->At({GET_X_LPARAM(l), GET_Y_LPARAM(l)}));
      TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, h, 0};
      TrackMouseEvent(&track);
      return 0;
    }
    if (m == WM_MOUSELEAVE) {
      self->SetHover(-1);
      return 0;
    }
    if (m == WM_LBUTTONUP) {
      self->Click(self->At({GET_X_LPARAM(l), GET_Y_LPARAM(l)}));
      return 0;
    }
    return DefWindowProcW(h, m, w, l);
  }
  int Scale(int value) const {
    return MulDiv(value, GetDpiForWindow(owner), 96);
  }
  void AddField(int id, const wchar_t *kind, const wchar_t *value, DWORD style,
                int x = 0, int y = 0, int width = 1, int height = 1) {
    fields[id] =
        CreateWindowExW(0, kind, value, WS_CHILD | WS_VISIBLE | style, Scale(x),
                        Scale(y), Scale(width), Scale(height), panel,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                        GetModuleHandleW(nullptr), nullptr);
    auto field_font =
        id == Command || id == Environment || id == Logs ? mono_font : font;
    SendMessageW(fields[id], WM_SETFONT, reinterpret_cast<WPARAM>(field_font),
                 TRUE);
    if (std::wstring_view(kind) == L"BUTTON")
      StyleServicePanelButton(fields[id]);
    if (std::wstring_view(kind) == L"EDIT")
      StyleServicePanelEdit(fields[id], palette(),
                            id == Logs ? L"启动服务后，输出会显示在这里" : L"");
  }
  void PopulateChoices() {
    if (!panel)
      return;
    suppress_choices = true;
    bool same = SendMessageW(fields[Select], LB_GETCOUNT, 0, 0) ==
                static_cast<LRESULT>(configurations.size());
    for (size_t i = 0; same && i < configurations.size(); ++i) {
      const auto length = SendMessageW(fields[Select], LB_GETTEXTLEN, i, 0);
      std::wstring name(static_cast<size_t>(length) + 1, L'\0');
      SendMessageW(fields[Select], LB_GETTEXT, i,
                   reinterpret_cast<LPARAM>(name.data()));
      name.resize(static_cast<size_t>(length));
      same = name == W(configurations[i], "name");
    }
    if (!same) {
      SendMessageW(fields[Select], WM_SETREDRAW, FALSE, 0);
      SendMessageW(fields[Select], LB_RESETCONTENT, 0, 0);
      for (const auto &c : configurations)
        SendMessageW(fields[Select], LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(W(c, "name").c_str()));
      SendMessageW(fields[Select], WM_SETREDRAW, TRUE, 0);
    }
    int index = -1;
    for (size_t i = 0; i < configurations.size(); ++i)
      if (configurations[i].at("id") == selected)
        index = static_cast<int>(i);
    if (SendMessageW(fields[Select], LB_GETCURSEL, 0, 0) != index)
      SendMessageW(fields[Select], LB_SETCURSEL, static_cast<WPARAM>(index), 0);
    if (!same)
      InvalidateRect(fields[Select], nullptr, FALSE);
    if (!same)
      InvalidateRect(panel, &sidebar, FALSE);
    suppress_choices = false;
  }
  void Populate() {
    PopulateChoices();
    Load(Current());
  }
  void Load(const services::Json &c) {
    loading = true;
    if (loaded_id != c.value("id", std::string{}))
      SetWindowTextW(fields[Logs], L"");
    SetWindowTextW(fields[Name],
                   c.empty() ? L"项目服务" : W(c, "name").c_str());
    SetWindowTextW(fields[Command], W(c, "command").c_str());
    SetWindowTextW(fields[Directory], c.empty() ? project.folder.c_str()
                                                : W(c, "directory").c_str());
    SetWindowTextW(fields[Health], W(c, "health_url").c_str());
    auto env = c.value("environment", services::Json::object());
    std::wstring value;
    for (auto &[k, v] : env.items())
      value += text::WideText(k) + L"=" + text::WideText(v.get<std::string>()) +
               L"\r\n";
    SetWindowTextW(fields[Environment], value.c_str());
    default_checked = c.value("default", c.empty());
    SetWindowTextW(fields[Default],
                   default_checked ? L"☑  默认运行配置" : L"☐  设为默认配置");
    InvalidateRect(fields[Default], nullptr, FALSE);
    loaded_id = c.value("id", std::string{});
    form_dirty = false;
    loading = false;
    UpdateButtons();
    EnableWindow(fields[Remove], !selected.empty());
    auto state = c.value("state", std::string("stopped"));
    SetWindowTextW(fields[Status], services::StateText(state).c_str());
    if (!W(c, "health_url").empty() || !env.empty())
      advanced_open = true;
  }
  void Recommend() {
    try {
      const auto root = std::filesystem::path(project.folder);
      if (std::filesystem::exists(root / L"package.json")) {
        std::ifstream input(root / L"package.json");
        auto package = services::Json::parse(input);
        auto scripts = package.value("scripts", services::Json::object());
        auto name = scripts.contains("dev")     ? "dev"
                    : scripts.contains("start") ? "start"
                    : scripts.contains("serve") ? "serve"
                                                : "";
        if (*name) {
          SetWindowTextW(fields[Name], L"前端服务");
          SetWindowTextW(
              fields[Command],
              text::WideText(std::string("npm run ") + name).c_str());
        }
      } else if (std::filesystem::exists(root / L"pom.xml")) {
        std::ifstream input(root / L"pom.xml");
        std::string pom{std::istreambuf_iterator<char>(input), {}};
        if (pom.find("spring-boot") != std::string::npos) {
          SetWindowTextW(fields[Name], L"后端服务");
          SetWindowTextW(fields[Command],
                         std::filesystem::exists(root / L"mvnw.cmd")
                             ? LR"(.\mvnw.cmd spring-boot:run)"
                             : L"mvn spring-boot:run");
        }
      }
    } catch (...) {
    }
  }
  void SaveConfig() {
    services::Json c{{"name", text::Utf8Text(Text(fields[Name]))},
                     {"command", text::Utf8Text(Text(fields[Command]))},
                     {"directory", text::Utf8Text(Text(fields[Directory]))},
                     {"health_url", text::Utf8Text(Text(fields[Health]))},
                     {"default", default_checked},
                     {"environment", services::Json::object()}};
    if (!selected.empty())
      c["id"] = selected;
    std::wistringstream input(Text(fields[Environment]));
    std::wstring line;
    while (std::getline(input, line)) {
      if (!line.empty() && line.back() == L'\r')
        line.pop_back();
      if (line.empty())
        continue;
      auto at = line.find(L'=');
      if (at == std::wstring::npos) {
        SetWindowTextW(fields[Status], L"环境变量请每行填写 NAME=value");
        InvalidateRect(panel, &body, FALSE);
        return;
      }
      c["environment"][text::Utf8Text(line.substr(0, at))] =
          text::Utf8Text(line.substr(at + 1));
    }
    Enqueue({{"action", "save"},
             {"configuration", c},
             {"form_revision", form_revision}});
  }
  static LRESULT CALLBACK PanelProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<Impl *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
      self = static_cast<Impl *>(
          reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
      SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
      return DefWindowProcW(h, m, w, l);
    if (m == WM_CLOSE) {
      DestroyWindow(h);
      return 0;
    }
    if (m == WM_DESTROY) {
      self->panel = nullptr;
      self->choice_tracking = false;
      return 0;
    }
    if (m == WM_COMMAND) {
      if (HIWORD(w) == EN_CHANGE && LOWORD(w) >= Name &&
          LOWORD(w) <= Environment && !self->loading) {
        self->form_dirty = true;
        ++self->form_revision;
      }
      switch (LOWORD(w)) {
      case Select:
        if (HIWORD(w) == LBN_SELCHANGE && !self->suppress_choices) {
          auto i = SendMessageW(self->fields[Select], LB_GETCURSEL, 0, 0);
          if (i >= 0) {
            ++self->form_revision;
            self->editing_new = false;
            self->selected =
                self->configurations.at(i).at("id").get<std::string>();
            self->Load(self->Current());
            self->LayoutPanel();
            {
              std::scoped_lock lock(self->mutex);
              self->worker_selection = self->selected;
            }
          }
        }
        return 0;
      case Save:
        self->SaveConfig();
        return 0;
      case Default:
        self->default_checked = !self->default_checked;
        SetWindowTextW(self->fields[Default], self->default_checked
                                                  ? L"☑  默认运行配置"
                                                  : L"☐  设为默认配置");
        ++self->form_revision;
        self->form_dirty = true;
        return 0;
      case Add:
        self->logs_page = false;
        ++self->form_revision;
        self->editing_new = true;
        self->selected.clear();
        self->Load(services::Json::object());
        self->Recommend();
        self->PopulateChoices();
        self->RefreshWorker();
        self->LayoutPanel();
        return 0;
      case ConfigTab:
        self->logs_page = false;
        self->LayoutPanel();
        return 0;
      case LogTab:
        if (self->output)
          return 0;
        self->logs_page = true;
        self->LayoutPanel();
        self->RefreshWorker();
        return 0;
      case Advanced:
        self->advanced_open = !self->advanced_open;
        self->LayoutPanel();
        return 0;
      case Browse:
        self->BrowseDirectory();
        return 0;
      case Remove:
        if (!self->selected.empty() &&
            MessageBoxW(h, L"删除这项运行配置？", L"项目服务",
                        MB_YESNO | MB_ICONQUESTION) == IDYES)
          self->Action("delete");
        return 0;
      case Start:
        if (self->form_dirty || self->editing_new) {
          SetWindowTextW(self->fields[Status], L"请先保存配置");
          InvalidateRect(h, &self->body, FALSE);
          return 0;
        }
        self->StartOrRestart();
        return 0;
      case Stop:
        self->StopService();
        return 0;
      }
    }
    if (m == WM_DRAWITEM) {
      auto item = reinterpret_cast<DRAWITEMSTRUCT *>(l);
      if (item->CtlID == Select)
        self->PaintChoice(*item);
      else
        PaintServicePanelButton(
            *item, self->palette(), self->font, item->CtlID == Save,
            item->CtlID == Remove || item->CtlID == Stop,
            (item->CtlID == ConfigTab && !self->logs_page) ||
                (item->CtlID == LogTab && self->logs_page),
            item->CtlID == Add);
      return TRUE;
    }
    if (m == WM_PAINT) {
      PAINTSTRUCT ps{};
      auto target = BeginPaint(h, &ps);
      RECT r{};
      GetClientRect(h, &r);
      {
        BufferedWindowPaint buffer(target, r, ps.rcPaint);
        self->PaintPanel(buffer.dc());
      }
      EndPaint(h, &ps);
      return 0;
    }
    if (m == WM_SIZE) {
      self->LayoutPanel();
      return 0;
    }
    if (m == WM_CTLCOLORSTATIC || m == WM_CTLCOLOREDIT ||
        m == WM_CTLCOLORLISTBOX) {
      auto theme = self->palette();
      auto dc = reinterpret_cast<HDC>(w);
      if (m == WM_CTLCOLORLISTBOX) {
        SetBkColor(dc, theme.surface);
        return reinterpret_cast<LRESULT>(self->list_brush);
      }
      bool edit = m == WM_CTLCOLOREDIT ||
                  reinterpret_cast<HWND>(l) == self->fields[Logs];
      SetTextColor(dc, edit ? theme.text : theme.muted);
      SetBkColor(dc, edit ? theme.field : theme.panel);
      if (edit)
        return reinterpret_cast<LRESULT>(self->brush);
      SetBkMode(dc, TRANSPARENT);
      return reinterpret_cast<LRESULT>(GetStockObject(NULL_BRUSH));
    }
    if (m == WM_ERASEBKGND) {
      return 1;
    }
    return DefWindowProcW(h, m, w, l);
  }
  static LRESULT CALLBACK ChoiceProc(HWND h, UINT m, WPARAM w, LPARAM l,
                                     UINT_PTR, DWORD_PTR data) {
    auto self = reinterpret_cast<Impl *>(data);
    if (m == WM_LBUTTONDOWN)
      self->choice_tracking = true;
    const auto clicked =
        m == WM_LBUTTONUP ? SendMessageW(h, LB_ITEMFROMPOINT, 0, l) : -1;
    auto result = DefSubclassProc(h, m, w, l);
    if (m == WM_LBUTTONUP && HIWORD(clicked) == 0 &&
        LOWORD(clicked) < self->configurations.size()) {
      SendMessageW(h, LB_SETCURSEL, LOWORD(clicked), 0);
      if (self->selected !=
          self->configurations[LOWORD(clicked)].value("id", std::string{}))
        SendMessageW(GetParent(h), WM_COMMAND,
                     MAKEWPARAM(Select, LBN_SELCHANGE),
                     reinterpret_cast<LPARAM>(h));
    }
    if (m == WM_LBUTTONUP || m == WM_CANCELMODE)
      self->choice_tracking = false;
    if (m == WM_LBUTTONUP || m == WM_CAPTURECHANGED || m == WM_CANCELMODE)
      PostMessageW(self->toolbar, kResult, 0, 0);
    return result;
  }
  void Place(int id, int x, int y, int width, int height) {
    if (!fields[id])
      return;
    RECT current{};
    GetWindowRect(fields[id], &current);
    MapWindowPoints(HWND_DESKTOP, panel, reinterpret_cast<POINT *>(&current),
                    2);
    if (current.left == Scale(x) && current.top == Scale(y) &&
        current.right - current.left == Scale(width) &&
        current.bottom - current.top == Scale(height))
      return;
    SetWindowPos(fields[id], nullptr, Scale(x), Scale(y), Scale(width),
                 Scale(height), SWP_NOZORDER | SWP_NOACTIVATE);
  }
  void ShowField(int id, bool visible) {
    if (!fields[id])
      return;
    if (!!(GetWindowLongPtrW(fields[id], GWL_STYLE) & WS_VISIBLE) != visible)
      ShowWindow(fields[id], visible ? SW_SHOWNOACTIVATE : SW_HIDE);
  }
  void LayoutPanel() {
    if (!panel)
      return;
    RECT r{};
    GetClientRect(panel, &r);
    const int width = MulDiv(r.right, 96, GetDpiForWindow(owner));
    const int height = MulDiv(r.bottom, 96, GetDpiForWindow(owner));
    sidebar = {Scale(16), Scale(16), Scale(204), Scale(height - 62)};
    body = {Scale(216), Scale(16), Scale(width - 16), Scale(height - 62)};
    const int x = 316, available = width - x - 32;
    Place(Select, 24, 60, 172, std::max(80, height - 162));
    Place(Add, 24, height - 98, 172, 28);
    Place(Remove, 24, height - 48, 84, 30);
    Place(ConfigTab, 230, 28, 94, 28);
    Place(LogTab, 330, 28, 94, 28);
    ShowField(LogTab, !output);
    Place(Name, x, 74, available, 32);
    Place(Command, x, 118, available, 60);
    Place(Directory, x, 192, available - 40, 32);
    Place(Browse, x + available - 32, 192, 32, 32);
    Place(Advanced, 230, 238, 148, 28);
    Place(Health, x, 278, available, 32);
    Place(Environment, x, 324, available,
          std::max(40, std::min(84, height - 402)));
    Place(Default, 230, height - 48, 178, 30);
    Place(Save, width - 296, height - 48, 88, 30);
    Place(Start, width - 196, height - 48, 88, 30);
    Place(Stop, width - 96, height - 48, 80, 30);
    ShowField(Status, false);
    Place(Logs, 230, 72, width - 262, std::max(100, height - 150));
    for (int id : {Name, Command, Directory, Browse, Advanced, Default, Save})
      ShowField(id, !logs_page);
    ShowField(Health, !logs_page && advanced_open);
    ShowField(Environment, !logs_page && advanced_open);
    ShowField(Logs, logs_page);
    log_scrollbar.Layout();
    list_scrollbar.Layout();
    const auto advanced_text =
        advanced_open ? L"⌃  收起高级配置" : L"⌄  高级配置";
    if (Text(fields[Advanced]) != advanced_text)
      SetWindowTextW(fields[Advanced], advanced_text);
    InvalidateRect(panel, nullptr, FALSE);
    InvalidateRect(fields[ConfigTab], nullptr, FALSE);
    // A null HWND invalidates the entire desktop. LogTab is absent when the
    // footer terminal owns service output, so never pass that optional handle.
    if (fields[LogTab])
      InvalidateRect(fields[LogTab], nullptr, FALSE);
  }
  void DrawLabel(HDC dc, const std::wstring &value, int x, int y, int width,
                 HFONT f, COLORREF color,
                 UINT format = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS) {
    RECT r{Scale(x), Scale(y), Scale(x + width), Scale(y + 24)};
    SelectObject(dc, f);
    SetTextColor(dc, color);
    DrawTextW(dc, value.c_str(), -1, &r, format);
  }
  void PaintPanel(HDC dc) {
    auto p = palette();
    RECT r{};
    GetClientRect(panel, &r);
    const int width = MulDiv(r.right, 96, GetDpiForWindow(owner));
    auto fill = CreateSolidBrush(p.panel);
    FillRect(dc, &r, fill);
    DeleteObject(fill);
    SetBkMode(dc, TRANSPARENT);
    DrawSmoothRoundedRect(dc, sidebar, static_cast<float>(Scale(8)), p.surface,
                          p.surface, 0);
    DrawSmoothRoundedRect(dc, body, static_cast<float>(Scale(8)), p.panel,
                          p.border, 1);
    auto status = Text(fields[Status]);
    DrawLabel(dc, status, 438, 30, width - 470, small_font, p.muted,
              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    DrawLabel(dc, L"运行配置", 28, 28, 120, font, p.text);
    DrawLabel(dc, std::to_wstring(configurations.size()) + L" 项", 156, 28, 34,
              small_font, p.muted, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    if (configurations.empty()) {
      DrawLabel(dc, L"还没有运行配置", 32, 82, 164, font, p.muted);
      DrawLabel(dc, L"填写右侧内容并保存", 32, 106, 164, small_font, p.muted);
    }
    if (!logs_page) {
      DrawLabel(dc, L"配置名称", 232, 78, 80, small_font, p.muted);
      DrawLabel(dc, L"启动命令", 232, 118, 80, small_font, p.muted);
      DrawLabel(dc, L"工作目录", 232, 196, 80, small_font, p.muted);
      if (advanced_open) {
        DrawLabel(dc, L"就绪地址", 232, 282, 80, small_font, p.muted);
        DrawLabel(dc, L"环境变量", 232, 324, 80, small_font, p.muted);
        DrawLabel(dc, L"可选", 232, 302, 80, small_font, p.muted);
        DrawLabel(dc, L"NAME=value", 232, 344, 80, small_font, p.muted);
      }
      for (int id : {Name, Command, Directory, Health, Environment})
        PaintServicePanelEdit(fields[id], dc, p);
    } else {
      PaintServicePanelEdit(fields[Logs], dc, p);
    }
  }
  void PaintChoice(const DRAWITEMSTRUCT &item) {
    if (item.itemID == static_cast<UINT>(-1) ||
        item.itemID >= configurations.size())
      return;
    const auto &c = configurations[item.itemID];
    auto p = palette();
    BufferedWindowPaint buffer(item.hDC, item.rcItem, item.rcItem);
    auto dc = buffer.dc();
    auto b = CreateSolidBrush(p.surface);
    FillRect(dc, &item.rcItem, b);
    DeleteObject(b);
    RECT r = item.rcItem;
    InflateRect(&r, -Scale(3), -Scale(3));
    bool chosen = (item.itemState & ODS_SELECTED) != 0;
    if (chosen)
      DrawSmoothRoundedRect(dc, r, static_cast<float>(Scale(8)), p.selection,
                            p.selection, 0);
    RECT name{r.left + Scale(10), r.top + Scale(2), r.right - Scale(10),
              r.top + Scale(23)};
    SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, chosen ? p.text : p.list_text);
    DrawTextW(dc, W(c, "name").c_str(), -1, &name,
              DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    RECT status{name.left, r.top + Scale(23), name.right, r.bottom - Scale(3)};
    SelectObject(dc, small_font);
    SetTextColor(dc, p.muted);
    auto text = services::StateText(c.value("state", std::string("stopped")));
    if (c.value("default", false))
      text += L"  ·  默认";
    DrawTextW(dc, text.c_str(), -1, &status,
              DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
  }
  void BrowseDirectory() {
    IFileDialog *dialog{};
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
      return;
    DWORD options{};
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM |
                       FOS_PATHMUSTEXIST);
    if (SUCCEEDED(dialog->Show(panel))) {
      IShellItem *item{};
      if (SUCCEEDED(dialog->GetResult(&item))) {
        PWSTR path{};
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
          SetWindowTextW(fields[Directory], path);
          CoTaskMemFree(path);
        }
        item->Release();
      }
    }
    dialog->Release();
  }
  void Show() {
    if (project.id.empty())
      return;
    if (panel && panel_project == project.id) {
      SetForegroundWindow(panel);
      return;
    }
    if (panel)
      DestroyWindow(panel);
    panel_project = project.id;
    for (auto &field : fields)
      field = nullptr;
    logs_page = false;
    advanced_open = false;
    WNDCLASSW c{};
    c.lpfnWndProc = PanelProc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = L"AiCliServicePanel";
    c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&c);
    if (brush)
      DeleteObject(brush);
    brush = CreateSolidBrush(palette().field);
    if (list_brush)
      DeleteObject(list_brush);
    list_brush = CreateSolidBrush(palette().surface);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int width = std::min(
        Scale(900), static_cast<int>(work.right - work.left) - Scale(32));
    const int height = std::min(
        Scale(532), static_cast<int>(work.bottom - work.top) - Scale(32));
    RECT owner_rect{};
    GetWindowRect(owner, &owner_rect);
    const int x =
        std::clamp<int>((owner_rect.left + owner_rect.right - width) / 2,
                        static_cast<int>(work.left) + Scale(16),
                        static_cast<int>(work.right) - width - Scale(16));
    const int y =
        std::clamp<int>((owner_rect.top + owner_rect.bottom - height) / 2,
                        static_cast<int>(work.top) + Scale(16),
                        static_cast<int>(work.bottom) - height - Scale(16));
    panel = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT | WS_EX_COMPOSITED,
        c.lpszClassName, (L"项目服务 · " + project.name).c_str(),
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, x, y, width,
        height, owner, nullptr, c.hInstance, this);
    BOOL dark = !palette().light();
    DwmSetWindowAttribute(panel, 20, &dark, sizeof(dark));
    AddField(Select, L"LISTBOX", L"",
             LBS_NOTIFY | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS |
                 LBS_NOINTEGRALHEIGHT | WS_TABSTOP);
    SendMessageW(fields[Select], LB_SETITEMHEIGHT, 0, Scale(48));
    SetWindowSubclass(fields[Select], ChoiceProc, 0xA1C94,
                      reinterpret_cast<DWORD_PTR>(this));
    AddField(Add, L"BUTTON", L"＋  新增配置", BS_OWNERDRAW | WS_TABSTOP);
    AddField(Remove, L"BUTTON", L"删除配置", BS_OWNERDRAW | WS_TABSTOP);
    AddField(ConfigTab, L"BUTTON", L"运行配置", BS_OWNERDRAW | WS_TABSTOP);
    if (!output)
      AddField(LogTab, L"BUTTON", L"运行日志", BS_OWNERDRAW | WS_TABSTOP);
    AddField(Name, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_AUTOHSCROLL);
    AddField(Command, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL);
    AddField(Directory, L"EDIT", L"",
             WS_TABSTOP | ES_MULTILINE | ES_AUTOHSCROLL);
    AddField(Browse, L"BUTTON", L"…", BS_OWNERDRAW | WS_TABSTOP);
    AddField(Advanced, L"BUTTON", L"高级配置", BS_OWNERDRAW | WS_TABSTOP);
    AddField(Health, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_AUTOHSCROLL);
    AddField(Environment, L"EDIT", L"",
             WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL);
    AddField(Default, L"BUTTON", L"设为默认运行配置",
             BS_OWNERDRAW | WS_TABSTOP);
    AddField(Save, L"BUTTON", L"保存配置", BS_OWNERDRAW | WS_TABSTOP);
    AddField(Start, L"BUTTON", L"▶  启动", BS_OWNERDRAW | WS_TABSTOP);
    AddField(Stop, L"BUTTON", L"■  停止", BS_OWNERDRAW | WS_TABSTOP);
    AddField(Status, L"STATIC", L"未启动", SS_RIGHT | SS_CENTERIMAGE);
    AddField(Logs, L"EDIT", L"",
             WS_TABSTOP | WS_CLIPCHILDREN | ES_READONLY | ES_MULTILINE |
                 ES_AUTOVSCROLL);
    BindServicePanelScrollbar(fields[Logs], log_scrollbar, palette());
    BindServicePanelScrollbar(fields[Select], list_scrollbar, palette(), true);
    SendMessageW(fields[Logs], EM_SETLIMITTEXT, 131072, 0);
    SendMessageW(fields[Name], EM_SETCUEBANNER, 0,
                 reinterpret_cast<LPARAM>(L"例如：后端服务"));
    SendMessageW(
        fields[Command], EM_SETCUEBANNER, 0,
        reinterpret_cast<LPARAM>(L"例如：npm run dev 或 mvn spring-boot:run"));
    Populate();
    if (configurations.empty())
      Recommend();
    LayoutPanel();
    ShowWindow(panel, SW_SHOW);
    UpdateWindow(panel);
  }
};
ServiceToolbar::ServiceToolbar(services::Manager &m,
                               std::function<ThemePalette()> p)
    : impl_(std::make_unique<Impl>(m, std::move(p))) {}
ServiceToolbar::~ServiceToolbar() = default;
HWND ServiceToolbar::Attach(HWND owner) {
  auto &s = *impl_;
  s.owner = owner;
  WNDCLASSW c{};
  c.lpfnWndProc = Impl::ToolbarProc;
  c.hInstance = GetModuleHandleW(nullptr);
  c.lpszClassName = L"AiCliServiceToolbar";
  c.hCursor = LoadCursorW(nullptr, IDC_HAND);
  RegisterClassW(&c);
  s.toolbar = CreateWindowW(c.lpszClassName, L"项目服务", WS_CHILD | WS_VISIBLE,
                            0, 0, 300, 32, owner, nullptr, c.hInstance, &s);
  s.font = CreateFontW(-MulDiv(14, GetDpiForWindow(owner), 96), 0, 0, 0,
                       FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  s.title_font = CreateFontW(-MulDiv(18, GetDpiForWindow(owner), 96), 0, 0, 0,
                             FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  s.small_font = CreateFontW(-MulDiv(12, GetDpiForWindow(owner), 96), 0, 0, 0,
                             FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  s.mono_font = CreateFontW(-MulDiv(13, GetDpiForWindow(owner), 96), 0, 0, 0,
                            FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, FIXED_PITCH, L"Cascadia Mono");
  s.tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                              WS_POPUP | TTS_ALWAYSTIP, CW_USEDEFAULT,
                              CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                              s.toolbar, nullptr, c.hInstance, nullptr);
  const wchar_t *tips[] = {L"启动项目服务（运行中点击重启）", L"停止项目服务",
                           L"运行配置与日志"};
  for (int i = 1; i <= 3; ++i) {
    TOOLINFOW info{sizeof(info)};
    info.uFlags = TTF_SUBCLASS;
    info.hwnd = s.toolbar;
    info.uId = i;
    info.lpszText = const_cast<wchar_t *>(tips[i - 1]);
    SendMessageW(s.tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
  }
  s.Begin();
  return s.toolbar;
}
void ServiceToolbar::SetProject(const Project *p) { impl_->UpdateProject(p); }
void ServiceToolbar::Refresh() {
  std::scoped_lock lock(impl_->mutex);
  impl_->project_dirty = true;
  impl_->cv.notify_all();
}
void ServiceToolbar::ShowPanel() { impl_->Show(); }
void ServiceToolbar::EnableOutput(
    std::function<void()> layout_changed,
    std::function<bool(const std::string &)> create_command,
    std::function<void(const std::string &)> close_command,
    ServiceTerminalCallbacks terminal) {
  auto &s = *impl_;
  s.output = std::make_unique<ServiceOutputPanel>(
      s.palette,
      [&s, callback = std::move(layout_changed)] {
        s.RefreshWorker();
        callback();
      },
      std::move(create_command), std::move(close_command), std::move(terminal),
      [&s](const std::wstring &project, const std::string &id) {
        s.Enqueue({{"action", "force_stop"},
                   {"project_id", text::Utf8Text(project)},
                   {"config_id", id},
                   {"close_tab", true}});
      });
  s.output->Attach(s.owner);
  s.output->SetProject(s.project.id);
  s.output->Update(s.configurations);
  {
    std::scoped_lock lock(s.mutex);
    s.output_enabled = true;
  }
  s.RefreshWorker();
}
int ServiceToolbar::LayoutOutput(const RECT &workspace, const RECT &tabs) {
  return impl_->output ? impl_->output->Layout(workspace, tabs) : 0;
}
bool ServiceToolbar::ShowingOutput() const {
  return impl_->output && impl_->output->Expanded();
}
std::string ServiceToolbar::ActiveCommand() const {
  return impl_->output ? impl_->output->ActiveCommand() : std::string{};
}
std::string ServiceToolbar::ActiveTerminal() const {
  return impl_->output ? impl_->output->ActiveTerminal() : std::string{};
}
bool ServiceToolbar::PreTranslateMessage(MSG &message) {
  return impl_->panel &&
         (message.hwnd == impl_->panel ||
          IsChild(impl_->panel, message.hwnd)) &&
         IsDialogMessageW(impl_->panel, &message);
}
} // namespace aicli::ui
