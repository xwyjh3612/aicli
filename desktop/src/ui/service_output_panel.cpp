#include "ui/service_output_panel.h"
#include "core/text_utils.h"
#include "ui/drawing_utils.h"
#include "ui/service_panel_controls.h"
#include <algorithm>
#include <commctrl.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <windowsx.h>
namespace aicli::ui {
struct ServiceOutputPanel::Impl {
  HWND window{}, edit{}, surface{};
  HFONT font{}, mono{};
  HBRUSH brush{};
  COLORREF background{CLR_INVALID};
  OverlayScrollbar scrollbar;
  std::function<ThemePalette()> palette;
  std::function<void()> changed;
  services::Json configs = services::Json::array();
  std::wstring project;
  std::string selected;
  bool expanded{};
  struct TabItem {
    std::string id;
    std::wstring name;
    bool command{};
  };
  std::vector<TabItem> items;
  std::unordered_map<std::wstring, std::vector<TabItem>> project_items;
  std::unordered_map<std::wstring, std::string> project_selection;
  std::unordered_map<std::wstring, services::Json> project_configs;
  std::string active_command;
  std::function<bool(const std::string &)> create_command;
  std::function<void(const std::string &)> close_command;
  ServiceTerminalCallbacks terminal;
  std::function<void(const std::wstring &, const std::string &)> stop_service;
  std::unordered_set<std::string> closing_services;
  std::string TerminalId(std::string_view id) const {
    return "service:" + text::Utf8Text(project) + ":" + std::string(id);
  }
  unsigned next_command{};
  int offset{};
  int hover{-1}, dpi{96};
  Impl(std::function<ThemePalette()> p, std::function<void()> c)
      : palette(std::move(p)), changed(std::move(c)) {}
  ~Impl() {
    if (IsWindow(surface))
      DestroyWindow(surface);
    if (IsWindow(window))
      DestroyWindow(window);
    if (font)
      DeleteObject(font);
    if (mono)
      DeleteObject(mono);
    if (brush)
      DeleteObject(brush);
  }
  int S(int n) const { return MulDiv(n, dpi, 96); }
  int Width(size_t index) const {
    const auto value = index == 0 ? L"AI" : items[index - 1].name;
    auto dc = GetDC(window);
    auto old = SelectObject(dc, font);
    SIZE size{};
    GetTextExtentPoint32W(dc, value.c_str(), static_cast<int>(value.size()),
                          &size);
    SelectObject(dc, old);
    ReleaseDC(window, dc);
    return std::min(S(132),
                    static_cast<int>(size.cx) + S(index == 0 ? 24 : 48));
  }
  RECT Tab(size_t index) const {
    RECT client{};
    GetClientRect(window, &client);
    int x = -offset;
    for (size_t i = 0; i < index; ++i)
      x += Width(i);
    return {x, S(1), x + Width(index), client.bottom};
  }
  RECT Close(size_t index) const {
    auto rect = Tab(index);
    rect.left = rect.right - S(22);
    return rect;
  }
  RECT Plus() const {
    RECT client{};
    GetClientRect(window, &client);
    auto last = Tab(items.size());
    int x = std::min(static_cast<int>(client.right) - S(28),
                     static_cast<int>(last.right));
    return {x, S(1), x + S(28), client.bottom};
  }
  void Reveal(size_t index) {
    RECT client{};
    GetClientRect(window, &client);
    auto rect = Tab(index);
    if (rect.right > client.right - S(28))
      offset += rect.right - client.right + S(28);
    if (rect.left < 0)
      offset = std::max(0, offset + static_cast<int>(rect.left));
  }
  int Hit(POINT point) const {
    auto plus = Plus();
    if (PtInRect(&plus, point))
      return -3;
    auto ai = Tab(0);
    if (PtInRect(&ai, point))
      return -2;
    for (size_t i = 0; i < items.size(); ++i) {
      auto rect = Tab(i + 1);
      if (PtInRect(&rect, point)) {
        auto close = Close(i + 1);
        return PtInRect(&close, point) ? 1000 + static_cast<int>(i)
                                       : static_cast<int>(i);
      }
    }
    return -1;
  }
  void SelectAi() {
    expanded = false;
    active_command.clear();
    project_selection[project].clear();
    changed();
    Reveal(0);
    InvalidateRect(window, nullptr, FALSE);
  }
  void Activate(size_t index) {
    auto &item = items[index];
    if (item.command) {
      expanded = false;
      active_command = item.id;
      project_selection[project] = item.id;
      changed();
    } else
      Open(item.id);
    Reveal(index + 1);
    InvalidateRect(window, nullptr, FALSE);
  }
  void Open(std::string_view id) {
    if (id.empty())
      return;
    auto found = std::find_if(items.begin(), items.end(),
                              [&](const auto &item) { return item.id == id; });
    if (found == items.end()) {
      std::wstring name = L"服务";
      for (const auto &c : configs)
        if (c.value("id", std::string{}) == id)
          name = text::WideText(c.value("name", std::string{}));
      items.push_back({std::string(id), name, false});
    }
    if (terminal.prepare) {
      auto item =
          std::find_if(items.begin(), items.end(),
                       [&](const auto &entry) { return entry.id == id; });
      if (!terminal.prepare(TerminalId(id), item->name))
        return;
    }
    const bool different = selected != id || !active_command.empty();
    if (different) {
      selected = id;
      if (edit)
        SetWindowTextW(edit, L"");
    }
    active_command.clear();
    const bool show = !expanded;
    expanded = true;
    project_selection[project] = selected;
    if (different || show)
      changed();
    for (size_t i = 0; i < items.size(); ++i)
      if (items[i].id == id)
        Reveal(i + 1);
    InvalidateRect(window, nullptr, FALSE);
  }
  void AddCommand() {
    if (project.empty() || !create_command)
      return;
    auto id = "shell-" + std::to_string(++next_command);
    if (!create_command(id))
      return;
    unsigned number = 1;
    while (std::any_of(items.begin(), items.end(), [&](const auto &item) {
      return item.command &&
             item.name ==
                 (number == 1 ? L"本地" : L"本地" + std::to_wstring(number));
    }))
      ++number;
    items.push_back(
        {id, number == 1 ? L"本地" : L"本地" + std::to_wstring(number), true});
    Activate(items.size() - 1);
  }
  void CloseTab(size_t index, bool stopped = false) {
    if (index >= items.size())
      return;
    auto item = items[index];
    if (!item.command &&
        std::none_of(configs.begin(), configs.end(), [&](const auto &c) {
          return c.value("id", std::string{}) == item.id;
        }))
      stopped = true;
    if (!item.command && !stopped && stop_service) {
      if (closing_services.insert(TerminalId(item.id)).second)
        stop_service(project, item.id);
      return;
    }
    if (item.command && close_command)
      close_command(item.id);
    if (!item.command && terminal.close)
      terminal.close(TerminalId(item.id));
    closing_services.erase(TerminalId(item.id));
    const bool active = item.command ? active_command == item.id
                                     : expanded && selected == item.id;
    items.erase(items.begin() + index);
    if (active)
      SelectAi();
    offset = 0;
    InvalidateRect(window, nullptr, FALSE);
  }
  void Fonts() {
    const int next = GetDpiForWindow(window);
    if (font && dpi == next)
      return;
    dpi = next;
    auto old_font = font, old_mono = mono;
    font = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    mono = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Cascadia Mono");
    SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(mono), TRUE);
    if (old_font)
      DeleteObject(old_font);
    if (old_mono)
      DeleteObject(old_mono);
  }
  void PaintHighlight(HDC dc, RECT rect, COLORREF color) const {
    // The top joins the footer separator; only the lower corners are rounded.
    const float left = static_cast<float>(rect.left),
                top = static_cast<float>(rect.top);
    const float right = static_cast<float>(rect.right),
                bottom = static_cast<float>(rect.bottom);
    const float radius = static_cast<float>(S(5)), diameter = radius * 2;
    Gdiplus::Graphics graphics(dc);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::GraphicsPath path;
    path.AddLine(left, top, right, top);
    path.AddLine(right, top, right, bottom - radius);
    path.AddArc(right - diameter, bottom - diameter, diameter, diameter, 0, 90);
    path.AddLine(right - radius, bottom, left + radius, bottom);
    path.AddArc(left, bottom - diameter, diameter, diameter, 90, 90);
    path.AddLine(left, bottom - radius, left, top);
    path.CloseFigure();
    Gdiplus::SolidBrush highlight_brush(SmoothColor(color));
    graphics.FillPath(&highlight_brush, &path);
  }
  void Paint(HDC dc) {
    auto theme = palette();
    RECT client{};
    GetClientRect(window, &client);
    auto background_brush = CreateSolidBrush(theme.titlebar);
    FillRect(dc, &client, background_brush);
    DeleteObject(background_brush);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, font);
    auto ai = Tab(0);
    const bool ai_active = !expanded && active_command.empty();
    if (ai_active || hover == -2) {
      PaintHighlight(dc, ai, ai_active ? theme.selection : theme.hover);
    }
    SetTextColor(dc, ai_active ? theme.text : theme.muted);
    DrawTextW(dc, L"AI", -1, &ai, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    auto plus = Plus();
    int saved = SaveDC(dc);
    IntersectClipRect(dc, 0, 0, plus.left, client.bottom);
    for (size_t i = 0; i < items.size(); ++i) {
      auto tab = Tab(i + 1);
      const auto &item = items[i];
      const bool active = item.command ? active_command == item.id
                                       : expanded && selected == item.id;
      const bool hovered =
          hover == static_cast<int>(i) || hover == 1000 + static_cast<int>(i);
      if (active || hovered) {
        PaintHighlight(dc, tab, active ? theme.selection : theme.hover);
      }
      auto state = std::string("stopped");
      for (const auto &c : configs)
        if (c.value("id", std::string{}) == item.id)
          state = c.value("state", state);
      auto color =
          item.command                                  ? theme.accent
          : state == "running"                          ? theme.success
          : state == "failed" || state == "stop_failed" ? theme.danger
          : state == "starting" || state == "stopping" || state == "unready"
              ? theme.warning
              : theme.muted;
      auto dot = CreateSolidBrush(color);
      auto old = SelectObject(dc, dot);
      auto pen = SelectObject(dc, GetStockObject(NULL_PEN));
      int cy = (tab.top + tab.bottom) / 2;
      Ellipse(dc, tab.left + S(8), cy - S(3), tab.left + S(14), cy + S(3));
      SelectObject(dc, pen);
      SelectObject(dc, old);
      DeleteObject(dot);
      auto close = Close(i + 1);
      tab.left += S(22);
      tab.right = close.left;
      SetTextColor(dc, active ? theme.text : theme.muted);
      DrawTextW(dc, item.name.c_str(), -1, &tab,
                DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
      SetTextColor(dc, hover == 1000 + static_cast<int>(i) ? theme.text
                                                           : theme.muted);
      DrawTextW(dc, L"×", -1, &close, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    }
    RestoreDC(dc, saved);
    auto fill = CreateSolidBrush(hover == -3 ? theme.hover : theme.titlebar);
    FillRect(dc, &plus, fill);
    DeleteObject(fill);
    SetTextColor(dc, project.empty() ? theme.muted : theme.text);
    DrawTextW(dc, L"＋", -1, &plus, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
  }
  static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<Impl *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
      self = static_cast<Impl *>(
          reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
      SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
      return DefWindowProcW(h, m, w, l);
    if (m == WM_PAINT || m == WM_PRINTCLIENT) {
      PAINTSTRUCT ps{};
      auto dc = m == WM_PAINT ? BeginPaint(h, &ps) : reinterpret_cast<HDC>(w);
      RECT client{};
      GetClientRect(h, &client);
      {
        BufferedWindowPaint buffer(dc, client,
                                   m == WM_PAINT ? ps.rcPaint : client);
        if (h == self->window)
          self->Paint(buffer.dc());
        else {
          auto brush = CreateSolidBrush(self->palette().window);
          FillRect(buffer.dc(), &client, brush);
          DeleteObject(brush);
        }
      }
      if (m == WM_PAINT)
        EndPaint(h, &ps);
      return 0;
    }
    if (m == WM_ERASEBKGND)
      return 1;
    if (m == WM_CTLCOLORSTATIC || m == WM_CTLCOLOREDIT) {
      auto p = self->palette();
      auto dc = reinterpret_cast<HDC>(w);
      SetTextColor(dc, p.text);
      SetBkColor(dc, p.window);
      return reinterpret_cast<LRESULT>(self->brush);
    }
    if (m == WM_MOUSEMOVE || m == WM_MOUSELEAVE) {
      if (h != self->window)
        return DefWindowProcW(h, m, w, l);
      int hover = m == WM_MOUSELEAVE
                      ? -1
                      : self->Hit({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
      if (self->hover != hover) {
        self->hover = hover;
        RECT header{};
        GetClientRect(h, &header);
        header.bottom = self->S(30);
        InvalidateRect(h, &header, FALSE);
      }
      if (m == WM_MOUSEMOVE) {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, h, 0};
        TrackMouseEvent(&track);
      }
      return 0;
    }
    if (m == WM_LBUTTONUP) {
      if (h != self->window)
        return DefWindowProcW(h, m, w, l);
      int hit = self->Hit({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
      if (hit == -2)
        self->SelectAi();
      else if (hit == -3)
        self->AddCommand();
      else if (hit >= 1000)
        self->CloseTab(hit - 1000);
      else if (hit >= 0)
        self->Activate(hit);
      return 0;
    }
    if (m == WM_MOUSEWHEEL && h == self->window) {
      const auto last = self->Tab(self->items.size());
      RECT client{};
      GetClientRect(h, &client);
      const int maximum =
          std::max(0, static_cast<int>(last.right) + self->offset -
                          static_cast<int>(client.right) + self->S(28));
      self->offset = std::clamp(self->offset - GET_WHEEL_DELTA_WPARAM(w) /
                                                   WHEEL_DELTA * self->S(80),
                                0, maximum);
      InvalidateRect(h, nullptr, FALSE);
      return 0;
    }
    return DefWindowProcW(h, m, w, l);
  }
};
ServiceOutputPanel::ServiceOutputPanel(
    std::function<ThemePalette()> palette, std::function<void()> changed,
    std::function<bool(const std::string &)> create_command,
    std::function<void(const std::string &)> close_command,
    ServiceTerminalCallbacks terminal,
    std::function<void(const std::wstring &, const std::string &)> stop_service)
    : impl_(std::make_unique<Impl>(std::move(palette), std::move(changed))) {
  impl_->create_command = std::move(create_command);
  impl_->close_command = std::move(close_command);
  impl_->terminal = std::move(terminal);
  impl_->stop_service = std::move(stop_service);
}
ServiceOutputPanel::~ServiceOutputPanel() = default;
HWND ServiceOutputPanel::Attach(HWND owner) {
  auto &s = *impl_;
  WNDCLASSW cls{};
  cls.lpfnWndProc = Impl::Proc;
  cls.hInstance = GetModuleHandleW(nullptr);
  cls.lpszClassName = L"AiCliServiceOutputPanel";
  cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  RegisterClassW(&cls);
  s.window = CreateWindowExW(WS_EX_COMPOSITED, cls.lpszClassName, L"运行",
                             WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 1,
                             1, owner, nullptr, cls.hInstance, &s);
  s.surface = CreateWindowExW(WS_EX_COMPOSITED, cls.lpszClassName, L"服务输出",
                              WS_CHILD | WS_CLIPCHILDREN, 0, 0, 1, 1, owner,
                              nullptr, cls.hInstance, &s);
  s.edit = CreateWindowExW(0, L"EDIT", L"",
                           WS_CHILD | WS_CLIPCHILDREN | WS_TABSTOP |
                               ES_READONLY | ES_MULTILINE | ES_AUTOVSCROLL,
                           0, 0, 1, 1, s.surface, reinterpret_cast<HMENU>(101),
                           cls.hInstance, nullptr);
  s.Fonts();
  auto p = s.palette();
  p.field = p.window;
  s.brush = CreateSolidBrush(p.window);
  s.background = p.window;
  StyleServicePanelEdit(s.edit, p, L"启动服务后，输出会显示在这里");
  BindServicePanelScrollbar(s.edit, s.scrollbar, p);
  SendMessageW(s.edit, EM_SETLIMITTEXT, 131072, 0);
  return s.window;
}
void ServiceOutputPanel::SetProject(std::wstring_view project) {
  auto &s = *impl_;
  if (s.project == project)
    return;
  s.project_items[s.project] = s.items;
  s.project_configs[s.project] = s.configs;
  s.project_selection[s.project] = s.expanded ? s.selected : s.active_command;
  s.project = project;
  s.items = s.project_items[s.project];
  s.offset = 0;
  const auto saved = s.project_configs.find(s.project);
  s.configs = saved == s.project_configs.end() ? services::Json::array()
                                               : saved->second;
  s.selected.clear();
  const bool changed = s.expanded || !s.active_command.empty();
  s.expanded = false;
  s.active_command.clear();
  for (const auto &item : s.items)
    if (item.id == s.project_selection[s.project]) {
      if (item.command)
        s.active_command = item.id;
      else {
        s.selected = item.id;
        s.expanded = true;
      }
    }
  SetWindowTextW(s.edit, L"");
  InvalidateRect(s.window, nullptr, FALSE);
  if (changed)
    s.changed();
}
void ServiceOutputPanel::Update(const services::Json &configs) {
  auto &s = *impl_;
  const bool orphan =
      std::any_of(s.items.begin(), s.items.end(), [&](const auto &item) {
        return !item.command &&
               std::none_of(configs.begin(), configs.end(), [&](const auto &c) {
                 return c.value("id", std::string{}) == item.id;
               });
      });
  if (s.configs == configs && !orphan)
    return;
  const auto previous = s.configs;
  s.configs = configs;
  bool removedActive = false;
  for (size_t i = s.items.size(); i > 0; --i) {
    const auto &item = s.items[i - 1];
    if (!item.command &&
        std::none_of(configs.begin(), configs.end(), [&](const auto &c) {
          return c.value("id", std::string{}) == item.id;
        })) {
      removedActive |= s.expanded && s.selected == item.id;
      if (s.terminal.close)
        s.terminal.close(s.TerminalId(item.id));
      s.closing_services.erase(s.TerminalId(item.id));
      s.items.erase(s.items.begin() + i - 1);
    }
  }
  if (removedActive)
    s.SelectAi();
  for (auto &item : s.items)
    if (!item.command)
      for (const auto &c : configs)
        if (c.value("id", std::string{}) == item.id)
          item.name = text::WideText(c.value("name", std::string{}));
  for (const auto &c : configs) {
    const auto state = c.value("state", std::string{}),
               id = c.value("id", std::string{});
    bool was_live = false, had_run = false;
    for (const auto &old : previous)
      if (old.value("id", std::string{}) == id) {
        auto old_state = old.value("state", std::string{});
        was_live = old_state == "running" || old_state == "starting" ||
                   old_state == "unready" || old_state == "stopping";
        had_run = old.contains("exit_code");
      }
    if ((!was_live &&
         (state == "running" || state == "starting" || state == "unready")) ||
        (!had_run && c.contains("exit_code"))) {
      s.Open(id);
    }
  }
  InvalidateRect(s.window, nullptr, FALSE);
}
void ServiceOutputPanel::Open(std::string_view config) { impl_->Open(config); }
void ServiceOutputPanel::CompleteClose(std::wstring_view project,
                                       std::string_view config, bool stopped) {
  auto &s = *impl_;
  const auto terminal_id =
      "service:" + text::Utf8Text(project) + ":" + std::string(config);
  s.closing_services.erase(terminal_id);
  if (!stopped)
    return;
  if (s.project == project) {
    for (size_t i = 0; i < s.items.size(); ++i)
      if (!s.items[i].command && s.items[i].id == config) {
        s.CloseTab(i, true);
        return;
      }
  } else {
    auto &items = s.project_items[std::wstring(project)];
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const auto &item) {
                                 return !item.command && item.id == config;
                               }),
                items.end());
    if (s.project_selection[std::wstring(project)] == config)
      s.project_selection[std::wstring(project)].clear();
    if (s.terminal.close)
      s.terminal.close(terminal_id);
  }
}
void ServiceOutputPanel::SetLog(std::string_view config,
                                const std::wstring &log,
                                const std::wstring &generation) {
  auto &s = *impl_;
  if (!s.expanded || config != s.selected)
    return;
  if (s.terminal.log) {
    s.terminal.log(s.TerminalId(config), log, generation);
    return;
  }
  std::wstring old(GetWindowTextLengthW(s.edit) + 1, L'\0');
  GetWindowTextW(s.edit, old.data(), static_cast<int>(old.size()));
  old.resize(old.size() - 1);
  if (old == log)
    return;
  auto metrics = ServicePanelScrollMetrics(s.edit);
  DWORD begin{}, end{};
  SendMessageW(s.edit, EM_GETSEL, reinterpret_cast<WPARAM>(&begin),
               reinterpret_cast<LPARAM>(&end));
  bool follow =
      metrics.position + metrics.viewport_extent >= metrics.content_extent &&
      begin == end;
  SetWindowTextW(s.edit, log.c_str());
  if (follow) {
    SendMessageW(s.edit, EM_SETSEL, static_cast<WPARAM>(-1), -1);
    SendMessageW(s.edit, EM_SCROLLCARET, 0, 0);
  } else {
    SendMessageW(s.edit, EM_SETSEL, begin, end);
    SendMessageW(s.edit, EM_LINESCROLL, 0, metrics.position);
  }
}
std::string ServiceOutputPanel::ActiveId() const {
  return impl_->expanded ? impl_->selected : std::string{};
}
std::string ServiceOutputPanel::ActiveCommand() const {
  return impl_->active_command;
}
std::string ServiceOutputPanel::ActiveTerminal() const {
  return impl_->expanded && impl_->terminal.prepare
             ? impl_->TerminalId(impl_->selected)
             : impl_->active_command;
}
bool ServiceOutputPanel::Expanded() const { return impl_->expanded; }
HWND ServiceOutputPanel::Window() const { return impl_->window; }
int ServiceOutputPanel::Layout(const RECT &workspace, const RECT &tabs) {
  auto &s = *impl_;
  s.Fonts();
  RECT current{};
  GetWindowRect(s.window, &current);
  MapWindowPoints(HWND_DESKTOP, GetParent(s.window),
                  reinterpret_cast<POINT *>(&current), 2);
  auto desired = tabs;
  // Leave the existing main-window footer separator exposed. The tab panel
  // never redraws or covers the original chrome.
  desired.top = std::min(desired.bottom, desired.top + 1);
  if (!EqualRect(&current, &desired))
    SetWindowPos(s.window, nullptr, desired.left, desired.top,
                 std::max(1L, desired.right - desired.left),
                 desired.bottom - desired.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
  RECT client{};
  GetClientRect(s.window, &client);
  const auto last = s.Tab(s.items.size());
  s.offset =
      std::clamp(s.offset, 0,
                 std::max(0, static_cast<int>(last.right) + s.offset -
                                 static_cast<int>(client.right) + s.S(28)));
  RECT edit_bounds{};
  GetWindowRect(s.surface, &edit_bounds);
  MapWindowPoints(HWND_DESKTOP, GetParent(s.window),
                  reinterpret_cast<POINT *>(&edit_bounds), 2);
  const auto edit_desired = workspace;
  if (!EqualRect(&edit_bounds, &edit_desired))
    SetWindowPos(s.surface, HWND_TOP, workspace.left, workspace.top,
                 workspace.right - workspace.left,
                 workspace.bottom - workspace.top, SWP_NOACTIVATE);
  SetWindowPos(s.edit, nullptr, 0, 0, workspace.right - workspace.left,
               workspace.bottom - workspace.top, SWP_NOZORDER | SWP_NOACTIVATE);
  ShowWindow(s.edit, SW_SHOWNOACTIVATE);
  const bool legacy_output = s.expanded && !s.terminal.prepare;
  if (!!(GetWindowLongPtrW(s.surface, GWL_STYLE) & WS_VISIBLE) != legacy_output)
    ShowWindow(s.surface, legacy_output ? SW_SHOWNOACTIVATE : SW_HIDE);
  auto p = s.palette();
  p.field = p.window;
  if (s.background != p.window) {
    DeleteObject(s.brush);
    s.brush = CreateSolidBrush(p.window);
    s.background = p.window;
  }
  s.scrollbar.SetTheme(p, p.window);
  s.scrollbar.Layout();
  if (!EqualRect(&current, &desired))
    InvalidateRect(s.window, nullptr, FALSE);
  return 0;
}
} // namespace aicli::ui
