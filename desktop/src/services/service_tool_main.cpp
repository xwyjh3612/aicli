#include "services/local_service_tools.h"
#include <iostream>
int wmain(int argc, wchar_t **argv) {
  if (argc == 3 && std::wstring_view(argv[1]) == L"--host")
    return aicli::services::RunServiceHost(argv[2]);
  if (argc == 4 && std::wstring_view(argv[1]) == L"--mcp" &&
      std::wstring_view(argv[2]) == L"--project")
    return aicli::services::RunMcp(argv[3]);
  std::cerr << "AiCli local project services helper" << std::endl;
  return 2;
}
