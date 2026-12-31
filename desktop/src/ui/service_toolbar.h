#pragma once
#include "services/service_manager.h"
#include "ui/service_output_panel.h"
#include "ui/theme.h"
#include <functional>
#include <memory>
namespace aicli::ui {
class ServiceToolbar {
public:
  ServiceToolbar(services::Manager &manager,
                 std::function<ThemePalette()> palette);
  ~ServiceToolbar();
  HWND Attach(HWND owner);
  void
  EnableOutput(std::function<void()> layout_changed,
               std::function<bool(const std::string &)> create_command = {},
               std::function<void(const std::string &)> close_command = {},
               ServiceTerminalCallbacks terminal = {});
  int LayoutOutput(const RECT &workspace, const RECT &tabs);
  bool ShowingOutput() const;
  std::string ActiveCommand() const;
  std::string ActiveTerminal() const;
  void SetProject(const Project *project);
  void Refresh();
  void ShowPanel();
  bool PreTranslateMessage(MSG &message);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace aicli::ui
