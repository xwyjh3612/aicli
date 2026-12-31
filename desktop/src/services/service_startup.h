#pragma once
#include <string>
#include <string_view>

namespace aicli::services {
// Known service launchers stay in Starting until their own ready message.
// Other commands can prove only that the shell launched and remains alive;
// an explicit health URL always takes precedence in the manager.
inline std::string_view StartupMode(std::string_view command) {
  if (command.find("spring-boot:run") != std::string_view::npos)
    return "spring";
  if (command.find("npm run dev") != std::string_view::npos ||
      command.find("npm run serve") != std::string_view::npos ||
      command.find("vite") != std::string_view::npos ||
      command.find("vue-cli-service serve") != std::string_view::npos)
    return "web";
  return "process";
}
inline bool StartupLogReady(std::string_view mode, std::string_view log) {
  // Vite inserts SGR styling between "Local" and ":". Parse readiness
  // from plain text without changing the colored terminal output itself.
  std::string plain;
  for (size_t i = 0; i < log.size(); ++i) {
    if (log[i] == '\x1b' && i + 1 < log.size() && log[i + 1] == '[') {
      i += 2;
      while (i < log.size() && (log[i] < '@' || log[i] > '~'))
        ++i;
    } else
      plain += log[i];
  }
  log = plain;
  if (mode == "spring") {
    const auto started = log.rfind("Started ");
    return started != std::string_view::npos &&
           log.find(" in ", started) != std::string_view::npos &&
           log.find(" seconds", started) != std::string_view::npos;
  }
  if (mode == "web")
    return (log.find("Local:") != std::string_view::npos &&
            (log.find("http://") != std::string_view::npos ||
             log.find("https://") != std::string_view::npos)) ||
           log.find("App running at:") != std::string_view::npos;
  return false;
}
} // namespace aicli::services
