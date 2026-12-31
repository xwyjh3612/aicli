#pragma once
#include "services/service_manager.h"
#include "ui/theme.h"
#include <functional>
#include <memory>
namespace aicli::ui {
struct ServiceTerminalCallbacks {
  std::function<bool(const std::string &, const std::wstring &)> prepare;
  std::function<void(const std::string &, const std::wstring &,
                     const std::wstring &)>
      log;
  std::function<void(const std::string &)> close;
};
// Footer tabs switch the whole workspace without changing the AI session.
class ServiceOutputPanel {
public:
  ServiceOutputPanel(
      std::function<ThemePalette()> palette, std::function<void()> changed,
      std::function<bool(const std::string &)> create_command = {},
      std::function<void(const std::string &)> close_command = {},
      ServiceTerminalCallbacks terminal = {},
      std::function<void(const std::wstring &, const std::string &)>
          stop_service = {});
  ~ServiceOutputPanel();
  HWND Attach(HWND owner);
  void SetProject(std::wstring_view project);
  void Update(const services::Json &configs);
  void Open(std::string_view config);
  void CompleteClose(std::wstring_view project, std::string_view config,
                     bool stopped);
  void SetLog(std::string_view config, const std::wstring &log,
              const std::wstring &generation = {});
  std::string ActiveTerminal() const;
  std::string ActiveId() const;
  bool Expanded() const;
  std::string ActiveCommand() const;
  int Layout(const RECT &workspace, const RECT &tabs);
  HWND Window() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace aicli::ui
