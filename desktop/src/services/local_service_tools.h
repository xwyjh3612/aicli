#pragma once
#include "services/service_manager.h"
#include <functional>
#include <thread>
#include <windows.h>
namespace aicli::services {
std::wstring PipeName();
Json CallLocal(const Json &request);
int RunMcp(std::wstring_view project);
int RunServiceHost(const std::filesystem::path &configuration);
class LocalTools {
public:
  ~LocalTools();
  bool Start(Manager &manager, std::function<void()> changed);
  void Stop();

private:
  std::thread worker_;
  HANDLE stop_{};
};
} // namespace aicli::services
