#include "app/diagnostics.h"
#include <roerrorapi.h>
#include <roapi.h>
#include <restrictederrorinfo.h>
#include <oleauto.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void Require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
std::vector<std::filesystem::path> Logs(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> result;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
        if (entry.path().extension() == L".log") result.push_back(entry.path());
    return result;
}
std::string Read(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--native-crash") {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        aicli::diagnostics::Start(argv[2]);
        RaiseException(0xE0424242, EXCEPTION_NONCONTINUABLE, 0, nullptr);
        return 2;
    }
    const auto root = std::filesystem::temp_directory_path() /
        (L"aicli-diagnostics-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    try {
        (void)RoInitialize(RO_INIT_SINGLETHREADED);
        aicli::diagnostics::Start(root);
        aicli::diagnostics::Breadcrumb(L"remote.input.begin", L"PRIVATE_PROJECT_TOKEN", 37);
        constexpr HRESULT original = static_cast<HRESULT>(0x80040201);
        constexpr wchar_t message[] = L"原始 XAML 测试异常";
        Require(RoOriginateErrorW(original, static_cast<UINT>(std::size(message) - 1), message), "originate restricted error");
        aicli::diagnostics::RecordXamlException(original, L"事件消息\r\n第二行");
        IRestrictedErrorInfo* restored{};
        Require(SUCCEEDED(GetRestrictedErrorInfo(&restored)) && restored, "original restricted info survives logging");
        BSTR description{}, restricted{}, capability{};
        HRESULT restored_error{};
        const auto result = restored->GetErrorDetails(&description, &restored_error, &restricted, &capability);
        const bool preserved = SUCCEEDED(result) && restored_error == original &&
            ((description && std::wstring_view(description, SysStringLen(description)).find(message) != std::wstring_view::npos) ||
             (restricted && std::wstring_view(restricted, SysStringLen(restricted)).find(message) != std::wstring_view::npos));
        SysFreeString(description); SysFreeString(restricted); SysFreeString(capability); restored->Release();
        Require(preserved, "original HRESULT and description preserved");
        auto logs = Logs(root);
        Require(logs.size() == 1, "one session log");
        auto content = Read(logs.front());
        Require(content.find("hresult=0x80040201") != std::string::npos, "original exception HRESULT recorded before shutdown");
        Require(content.find("restricted_info=present") != std::string::npos, "restricted error captured");
        Require(content.find("stack=") != std::string::npos && content.find(".exe+0x") != std::string::npos, "module and offsets recorded");
        Require(content.find("PRIVATE_PROJECT_TOKEN") == std::string::npos, "project identity hashed");
        Require(content.find("a=37") != std::string::npos, "input length breadcrumb recorded");
        Require(content.find("\\r\\n") != std::string::npos, "multiline message escaped");
        aicli::diagnostics::Stop();
        std::ofstream(root / L"unrelated.txt") << "retain";
        for (int index = 0; index < 14; ++index) {
            aicli::diagnostics::Start(root); aicli::diagnostics::Stop();
        }
        Require(Logs(root).size() == 12, "old sessions pruned to twelve logs");
        Require(std::filesystem::exists(root / L"unrelated.txt"), "unrelated evidence preserved");
        const auto rotated = root / L"rotation";
        aicli::diagnostics::Start(rotated);
        const std::wstring event(2048, L'x');
        for (int index = 0; index < 2500; ++index) aicli::diagnostics::Breadcrumb(event);
        aicli::diagnostics::Stop();
        Require(Logs(rotated).size() >= 2, "size limit rotates log");
        for (const auto& log : Logs(rotated)) Require(std::filesystem::file_size(log) <= 4 * 1024 * 1024, "log bounded to four MiB");
        const auto crash = root / L"native";
        wchar_t executable[32768]{};
        GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));
        const std::wstring quote(1, static_cast<wchar_t>(34));
        std::wstring command = quote + executable + quote + L" --native-crash " + quote + crash.wstring() + quote;
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        Require(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process), "start isolated native crash");
        const auto wait = WaitForSingleObject(process.hProcess, 20000);
        DWORD exit_code{}; GetExitCodeProcess(process.hProcess, &exit_code);
        CloseHandle(process.hThread); CloseHandle(process.hProcess);
        Require(wait == WAIT_OBJECT_0 && exit_code == 0xE0424242, "native crash not swallowed");
        logs = Logs(crash);
        Require(logs.size() == 1 && Read(logs.front()).find("code=0xE0424242") != std::string::npos, "fatal log survives process crash without Stop");
        RoUninitialize();
        std::filesystem::remove_all(root);
        std::cout << "Diagnostics tests passed: original error, durable log, privacy, retention and rotation\n";
        return 0;
    } catch (const std::exception& error) {
        aicli::diagnostics::Stop();
        std::cerr << error.what() << "\nEvidence: " << root << std::endl;
        return 1;
    }
}
