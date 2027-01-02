#include "terminal/session_process_job.h"
#include "terminal/conpty_connection_bridge.h"
#include "app/powershell_runtime.h"
#include "services/codex_shell_integration.h"
#include "services/service_manager.h"
#include "core/text_utils.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <mutex>

namespace {
namespace fs = std::filesystem;
using aicli::terminal::SessionProcessJob;

void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Process {
    HANDLE handle{};
    DWORD id{};
    Process() = default;
    Process(HANDLE value, DWORD pid) : handle(value), id(pid) {}
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    Process(Process&& other) noexcept : handle(other.handle), id(other.id) { other.handle = nullptr; }
    ~Process() {
        if (handle) {
            // Every instance is a process launched/opened by this isolated test.
            if (WaitForSingleObject(handle, 0) == WAIT_TIMEOUT) {
                TerminateProcess(handle, 99);
                WaitForSingleObject(handle, 5000);
            }
            CloseHandle(handle);
        }
    }
    bool Exited(DWORD timeout = 5000) const { return WaitForSingleObject(handle, timeout) == WAIT_OBJECT_0; }
};

fs::path Executable() {
    wchar_t path[32768]{};
    Require(GetModuleFileNameW(nullptr, path, 32768) != 0, "Get executable path");
    return path;
}

std::wstring Quote(const fs::path& path) { return L"\"" + path.wstring() + L"\""; }

fs::path HelperExecutable() {
    const auto executable = Executable();
    return executable.filename() == L"aicli.exe" ? executable.parent_path() / L"helper.exe" : executable;
}

Process Spawn(const fs::path& executable, const std::wstring& arguments, SessionProcessJob* job = nullptr,
              const fs::path& output = {}) {
    auto command = Quote(executable) + L" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    HANDLE log = INVALID_HANDLE_VALUE;
    HANDLE input = INVALID_HANDLE_VALUE;
    if (!output.empty()) {
        SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
        log = CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security,
                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(log != INVALID_HANDLE_VALUE && input != INVALID_HANDLE_VALUE, "Create helper log handles");
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = startup.hStdError = log;
        startup.hStdInput = input;
    }
    PROCESS_INFORMATION info{};
    const auto created = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, !output.empty(),
                           CREATE_NO_WINDOW | (job ? CREATE_SUSPENDED : 0), nullptr, nullptr,
                           &startup, &info);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    Require(created != FALSE, "Create isolated helper process");
    Process process(info.hProcess, info.dwProcessId);
    if (job) {
        const bool assigned = job->Assign(info.hProcess);
        if (!assigned) { CloseHandle(info.hThread); Require(false, "Assign suspended shell to job"); }
        const auto resumed = ResumeThread(info.hThread);
        CloseHandle(info.hThread);
        Require(resumed != static_cast<DWORD>(-1), "Resume owned shell");
    } else {
        CloseHandle(info.hThread);
    }
    return process;
}

void Signal(const fs::path& directory, const char* name, DWORD value = GetCurrentProcessId()) {
    std::ofstream file(directory / name);
    file << value;
    Require(static_cast<bool>(file), "Write helper signal");
}

DWORD AwaitSignal(const fs::path& directory, const char* name) {
    const auto deadline = GetTickCount64() + 10000;
    do {
        std::ifstream file(directory / name);
        DWORD value{};
        if (file >> value) return value;
        Sleep(20);
    } while (GetTickCount64() < deadline);
    throw std::runtime_error(std::string("Timed out awaiting ") + name);
}

Process OpenHelper(DWORD id) {
    HANDLE handle = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    Require(handle != nullptr, "Open isolated descendant process");
    return {handle, id};
}

bool LockAvailable(const fs::path& directory) {
    HANDLE lock = CreateFileW((directory / "session.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                              0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) return false;
    CloseHandle(lock);
    return true;
}

std::wstring PowerShellLiteral(const fs::path& path) {
    std::wstring result = L"'";
    for (const auto c : path.wstring()) {
        result += c;
        if (c == L'\'') result += c;
    }
    return result + L"'";
}

auto StartBridge(const fs::path& directory) {
    auto connection = winrt::make_self<aicli::terminal::ConPtyConnectionBridge>(
        directory.wstring(),
        L"[IO.File]::WriteAllText(" + PowerShellLiteral(directory / "shell.pid") + L", [string]$PID); "
        L"$nodeProbe='not-installed'; if (Get-Command node -ErrorAction SilentlyContinue) { "
        L"$nodeProbe = & node -e \"process.stdout.write('node-runtime-ok')\" }; "
        L"[IO.File]::WriteAllText(" + PowerShellLiteral(directory / "node.result") + L", [string]$nodeProbe); & " +
            PowerShellLiteral(directory.parent_path() / L"helper.exe") + L" --root " + PowerShellLiteral(directory));
    connection->Start();
    Require(connection->State() == winrt::Microsoft::Terminal::TerminalConnection::ConnectionState::Connected,
            "Real ConPTY shell starts with process ownership");
    return connection;
}

int Helper(int argc, wchar_t** argv) {
    const std::wstring mode = argv[1];
    const fs::path directory = argv[2];
    if (mode == L"--leaf") {
        HANDLE lock = CreateFileW((directory / "session.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                                  0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(lock != INVALID_HANDLE_VALUE, "Acquire simulated Codex session lock");
        Signal(directory, "leaf.pid");
        Sleep(INFINITE);
    } else if (mode == L"--branch") {
        auto leaf = Spawn(HelperExecutable(), L"--leaf " + Quote(directory));
        Signal(directory, "branch.pid");
        Sleep(INFINITE);
    } else if (mode == L"--root" || mode == L"--installer-root") {
        auto branch = Spawn(HelperExecutable(), L"--branch " + Quote(directory));
        Signal(directory, "root.pid");
        if (mode == L"--installer-root") {
            Require(argc == 5, "Installer root helper arguments");
            auto updater = Spawn(HelperExecutable(), L"--updater " + Quote(directory) + L" " + Quote(argv[3]) + L" " + Quote(argv[4]));
            Sleep(INFINITE);
        }
        Sleep(INFINITE);
    } else if (mode == L"--job-owner") {
        SessionProcessJob job;
        Require(job.Initialize(), "Initialize owner session job");
        auto root = Spawn(Executable(), L"--root " + Quote(directory), &job);
        Signal(directory, "owner.ready");
        Sleep(INFINITE);
    } else if (mode == L"--bridge-owner") {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        auto connection = StartBridge(directory);
        Signal(directory, "owner.ready");
        Sleep(INFINITE);
    } else if (mode == L"--updater") {
        Require(argc == 5, "Updater helper arguments");
        Signal(directory, "updater.pid");
        // The test runner opens all descendant handles before allowing cleanup.
        AwaitSignal(directory, "cleanup.go");
        wchar_t system[MAX_PATH]{};
        Require(GetSystemDirectoryW(system, MAX_PATH) != 0, "Get PowerShell directory");
        auto script = Spawn(fs::path(system) / "WindowsPowerShell/v1.0/powershell.exe",
            L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + Quote(argv[3]) +
            L" -InstallDirectory " + Quote(argv[4]) + L" -IncludeProcessTrees", nullptr, directory / "cleanup.log");
        Require(script.Exited(20000), "Installer cleanup finishes");
        DWORD code{};
        GetExitCodeProcess(script.handle, &code);
        Signal(directory, "cleanup.result", code);
        // A successful write proves both the installer and its calling process
        // survived termination of their AiCli ancestor.
        return static_cast<int>(code);
    }
    return 1;
}

struct Tree {
    Process root;
    Process branch;
    Process leaf;
    Tree(Process process, const fs::path& directory) : root(std::move(process)),
        branch(OpenHelper(AwaitSignal(directory, "branch.pid"))),
        leaf(OpenHelper(AwaitSignal(directory, "leaf.pid"))) {
        Require(!LockAvailable(directory), "Running grandchild holds the session lock");
    }
    void RequireClosed(const fs::path& directory) {
        const bool root_exited = root.Exited();
        const bool branch_exited = branch.Exited();
        const bool leaf_exited = leaf.Exited();
        if (!root_exited || !branch_exited || !leaf_exited)
            std::cerr << "Exit states root/branch/leaf: " << root_exited << '/' << branch_exited << '/' << leaf_exited << '\n';
        Require(root_exited && branch_exited && leaf_exited, "Entire terminal process tree exits");
        Require(LockAvailable(directory), "Session lock released for the next launch");
    }
};

void Run(const fs::path& base, const fs::path& cleanup_script) {
    const auto make_directory = [&](const wchar_t* name) {
        const auto directory = base / name;
        fs::create_directories(directory);
        return directory;
    };
    const auto unrelated_directory = make_directory(L"unrelated");
    auto unrelated = Spawn(Executable(), L"--leaf " + Quote(unrelated_directory));
    AwaitSignal(unrelated_directory, "leaf.pid");

    const auto normal = make_directory(L"normal");
    const auto independent = make_directory(L"independent");
    SessionProcessJob first;
    SessionProcessJob second;
    Require(first.Initialize() && second.Initialize(), "Create independent terminal jobs");
    Tree first_tree(Spawn(Executable(), L"--root " + Quote(normal), &first), normal);
    Tree second_tree(Spawn(Executable(), L"--root " + Quote(independent), &second), independent);
    Require(first.TerminateAndWait(), "Normal terminal close completes synchronously");
    first.Reset();
    first_tree.RequireClosed(normal);
    Require(!second_tree.leaf.Exited(0) && !LockAvailable(independent), "Closing one tab preserves the other tab");
    // Closing the last non-inherited handle alone must also kill descendants.
    second.Reset();
    second_tree.RequireClosed(independent);
    std::cout << "Normal close and independent terminal jobs passed\n";

    for (bool nested : {false, true}) {
        const auto forced = make_directory(nested ? L"nested-forced" : L"forced");
        SessionProcessJob outer;
        if (nested) Require(outer.Initialize(), "Initialize inherited outer job");
        auto owner = Spawn(Executable(), L"--job-owner " + Quote(forced), nested ? &outer : nullptr);
        AwaitSignal(forced, "owner.ready");
        Tree tree(OpenHelper(AwaitSignal(forced, "root.pid")), forced);
        Require(TerminateProcess(owner.handle, 0) != FALSE, "Simulate installer forcing AiCli to exit");
        Require(owner.Exited(), "Forced owner exits");
        tree.RequireClosed(forced);
    }
    std::cout << "Forced application exit and nested job ownership passed\n";

    const auto conpty = make_directory(L"conpty");
    // Real CLIs live outside AiCli's sparse package directory. A helper inside
    // that directory would activate a different MSIX package when launched by
    // Store PowerShell, which deliberately breaks Windows job inheritance.
    fs::copy_file(Executable(), base / "helper.exe");
    fs::copy_file(Executable().parent_path() / "conpty.dll", base / "conpty.dll");
    auto connection = StartBridge(conpty);
    auto shell = OpenHelper(AwaitSignal(conpty, "shell.pid"));
    Tree conpty_tree(OpenHelper(AwaitSignal(conpty, "root.pid")), conpty);
    std::ifstream node_result(conpty / "node.result");
    std::string node_probe;
    node_result >> node_probe;
    Require(node_probe == "node-runtime-ok" || node_probe == "not-installed", "Node runtime remains executable from the owned shell");
    BOOL in_job{};
    IsProcessInJob(conpty_tree.root.handle, nullptr, &in_job);
    Require(in_job != FALSE, "Store PowerShell descendants remain in the owning job");
    connection->Close();
    Require(shell.Exited(), "ConPTY PowerShell shell exits");
    conpty_tree.RequireClosed(conpty);
    const auto forced_conpty = make_directory(L"forced-conpty");
    auto bridge_owner = Spawn(Executable(), L"--bridge-owner " + Quote(forced_conpty));
    AwaitSignal(forced_conpty, "owner.ready");
    auto forced_shell = OpenHelper(AwaitSignal(forced_conpty, "shell.pid"));
    Tree forced_tree(OpenHelper(AwaitSignal(forced_conpty, "root.pid")), forced_conpty);
    Require(TerminateProcess(bridge_owner.handle, 0) != FALSE && bridge_owner.Exited(), "Force exit real ConPTY owner");
    Require(forced_shell.Exited(), "Forced app exit releases real PowerShell shell");
    forced_tree.RequireClosed(forced_conpty);
    std::cout << "Real ConPTY/PowerShell normal and forced cleanup passed\n";

    aicli::app::ActivateWindowsPowerShellFallback();
    const auto fallback = make_directory(L"windows-powershell");
    auto fallback_connection = StartBridge(fallback);
    auto fallback_shell = OpenHelper(AwaitSignal(fallback, "shell.pid"));
    Tree fallback_tree(OpenHelper(AwaitSignal(fallback, "root.pid")), fallback);
    fallback_connection->Close();
    Require(fallback_shell.Exited(), "Windows PowerShell 5.1 shell exits");
    fallback_tree.RequireClosed(fallback);
    std::cout << "Windows PowerShell 5.1 fallback cleanup passed\n";

    Require(fs::is_regular_file(cleanup_script), "Legacy installer cleanup script exists");
    const auto install = make_directory(L"legacy-install");
    const auto legacy_state = make_directory(L"legacy-state");
    fs::copy_file(Executable(), install / "aicli.exe");
    fs::copy_file(Executable(), install / "helper.exe");
    fs::copy_file(Executable().parent_path() / "conpty.dll", install / "conpty.dll");
    Tree legacy(Spawn(install / "aicli.exe", L"--installer-root " + Quote(legacy_state) +
                      L" " + Quote(cleanup_script) + L" " + Quote(install)), legacy_state);
    auto updater = OpenHelper(AwaitSignal(legacy_state, "updater.pid"));
    // Same filenames in a different install path must survive cleanup.
    const auto other_install = make_directory(L"other-install");
    const auto other_state = make_directory(L"other-state");
    fs::copy_file(Executable(), other_install / "aicli.exe");
    fs::copy_file(Executable(), other_install / "helper.exe");
    fs::copy_file(Executable().parent_path() / "conpty.dll", other_install / "conpty.dll");
    Tree other(Spawn(other_install / "aicli.exe", L"--root " + Quote(other_state)), other_state);
    Signal(legacy_state, "cleanup.go", 1);
    Require(AwaitSignal(legacy_state, "cleanup.result") == 0, "Legacy installer cleanup succeeds");
    Require(updater.Exited(), "Updater survives to report completion");
    legacy.RequireClosed(legacy_state);
    Require(!other.root.Exited(0) && !other.leaf.Exited(0) && !LockAvailable(other_state),
            "Other install path and its CLI remain running");
    Require(!unrelated.Exited(0) && !LockAvailable(unrelated_directory), "Unrelated CLI remains running");
    std::cout << "Legacy upgrade cleanup, protected updater and unrelated processes passed\n";
}
}

int wmain(int argc, wchar_t** argv) {
    fs::path base;
    try {
        if(argc==2&&std::wstring_view(argv[1])==L"--codex-shell-only"){
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            base=fs::temp_directory_path()/(L"aicli-shell-"+std::to_wstring(GetCurrentProcessId()));fs::create_directories(base);
            for(int mode=0;mode<2;++mode){
                if(mode)aicli::app::ActivateWindowsPowerShellFallback();
                const auto directory=base/(mode?L"ps5":L"ps7");fs::create_directories(directory);
                const auto codex_home=directory/L"codex-home";fs::create_directories(codex_home);
                {std::ofstream file(codex_home/L"config.toml");file<<"";}
                const auto helper=fs::current_path()/L"desktop/bin/Release/aicli-service-tools.exe";
                const auto bootstrap=L"$env:CODEX_HOME="+PowerShellLiteral(codex_home)+L"\r\n"+
                    aicli::services::CodexShellBootstrap(L"fixture-project",helper);
                const auto script=aicli::services::PrepareAiStartupScript(L"",directory,directory,L"",bootstrap);
                std::mutex mutex;std::wstring output;
                auto bridge=winrt::make_self<aicli::terminal::ConPtyConnectionBridge>(directory.wstring(),L"",
                    [&](std::wstring_view value){std::scoped_lock lock(mutex);output+=value;},
                    std::function<void(uint32_t,uint32_t)>{},std::function<void(std::wstring_view)>{},false,false,script.wstring(),true);
                auto wait=[&](std::wstring_view marker){const auto deadline=GetTickCount64()+15000;while(GetTickCount64()<deadline){
                    {std::scoped_lock lock(mutex);if(output.find(marker)!=std::wstring::npos)return;}Sleep(20);}{std::scoped_lock lock(mutex);std::ofstream file(directory/L"failed-output.txt");file<<aicli::text::Utf8Text(output);}throw std::runtime_error("interactive Codex wrapper timed out");};
                auto send=[&](const std::wstring &value){bridge->WriteInput({reinterpret_cast<const char16_t*>(value.data()),static_cast<uint32_t>(value.size())});};
                bridge->Start();wait(L"> ");
                const std::wstring command=L"codex mcp get aicli_services --json";
                send(command+L"\r");wait(L"fixture-project");
                send(L"[Console]::WriteLine(('AICLI_'+'SHELL_CONTINUES'))\r");wait(L"AICLI_SHELL_CONTINUES");
                send(L"codex --aicli-invalid-option\r");wait(L"unexpected argument");
                send(L"if ($LASTEXITCODE -ne 0) { [Console]::WriteLine(('AICLI_'+'EXITCODE_OK')) }\r");wait(L"AICLI_EXITCODE_OK");
                send(L"\x1b[A\r");Sleep(150);
                send(L"[Console]::WriteLine(('AICLI_'+'HISTORY_FINISHED'))\r");wait(L"AICLI_HISTORY_FINISHED");
                bridge->Close();
                Require(!fs::exists(script),"local shell bootstrap file retained after close");
                Require(output.find(L"function global:codex")==std::wstring::npos&&output.find(L"mcp_servers.aicli_services={")==std::wstring::npos,"internal bootstrap echoed");
                const auto history=directory/L"ai-terminal-history.txt";std::ifstream file(history);std::string entries((std::istreambuf_iterator<char>(file)),{});
                Require(entries.find(aicli::text::Utf8Text(command))!=std::string::npos&&entries.find("mcp_servers.aicli_services") == std::string::npos&&entries.find("function global:codex")==std::string::npos,"local terminal history polluted");
            }
            std::cout<<"Interactive PowerShell 7/5.1: manual Codex MCP, return to shell, original history, silent setup and cleanup passed\n";return 0;
        }
        if(argc==2&&std::wstring_view(argv[1])==L"--codex-motion-only"){
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            base=fs::temp_directory_path()/(L"aicli-codex-motion-"+std::to_wstring(GetCurrentProcessId()));fs::create_directories(base);
            const auto script=base/L"motion.ps1";
            {std::ofstream file(script);file<<"codex --yolo --no-alt-screen -c tui.animations=true 'Reply only OK without using tools.'\n";}
            std::mutex mutex;std::wstring output;size_t chunks{};std::vector<ULONGLONG> times;
            auto bridge=winrt::make_self<aicli::terminal::ConPtyConnectionBridge>(base.wstring(),L"codex",
                [&](std::wstring_view value){std::scoped_lock lock(mutex);output+=value;++chunks;
                    if(value.find(L"\x1b]0;")!=std::wstring_view::npos)times.push_back(GetTickCount64());},
                std::function<void(uint32_t,uint32_t)>{},std::function<void(std::wstring_view)>{},false,false,script.wstring());
            bridge->Start();const auto deadline=GetTickCount64()+45000;
            while(GetTickCount64()<deadline){bool done;{std::scoped_lock lock(mutex);done=output.find(L"OK")!=std::wstring::npos&&output.find(L"Worked for")!=std::wstring::npos;}if(done)break;Sleep(20);}
            bridge->Close();
            const int bytes=WideCharToMultiByte(CP_UTF8,0,output.data(),static_cast<int>(output.size()),nullptr,0,nullptr,nullptr);
            std::string utf8(bytes,'\0');WideCharToMultiByte(CP_UTF8,0,output.data(),static_cast<int>(output.size()),utf8.data(),bytes,nullptr,nullptr);
            {std::ofstream file(base/L"output.vt",std::ios::binary);file<<utf8;}
            std::cout<<"Real Codex output chunks="<<chunks<<" status frames="<<times.size()<<"\n";
            Require(times.size()>10&&output.find(L"state=working:app=codex")!=std::wstring::npos&&output.find(L"state=done:app=codex")!=std::wstring::npos,
                "Codex status did not animate or finish; inspect captured output");
            size_t fastFrames{};for(size_t i=1;i<times.size();++i)if(times[i]-times[i-1]<300)++fastFrames;
            Require(fastFrames>5,"Codex animation refresh slowed");
            std::wcout<<L"Captured TUI: "<<base.wstring()<<std::endl;return 0;
        }
        if(argc==2&&std::wstring_view(argv[1])==L"--tty-only"){
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            base=fs::temp_directory_path()/(L"aicli-tty-tests-"+std::to_wstring(GetCurrentProcessId()));fs::create_directories(base);
            {std::ofstream file(base/L"probe.js");file<<"console.log('TTY_PROBE '+JSON.stringify({stdin:process.stdin.isTTY,stdout:process.stdout.isTTY,stderr:process.stderr.isTTY}));";}
            {std::ofstream file(base/L"probe.ps1");file<<"& node '"<<(base/L"probe.js").string()<<"'\n";}
            const auto command=L"& '"+(base/L"probe.ps1").wstring()+L"'";
            {std::ofstream file(base/L"startup.ps1");file<<"& '"<<(base/L"probe.ps1").string()<<"'\n";}
            for(bool script:{false,true}){
                std::mutex mutex;std::wstring output;
                auto bridge=winrt::make_self<aicli::terminal::ConPtyConnectionBridge>(base.wstring(),command,
                    [&](std::wstring_view value){std::scoped_lock lock(mutex);output+=value;},
                    std::function<void(uint32_t,uint32_t)>{},std::function<void(std::wstring_view)>{},false,false,
                    script?(base/L"startup.ps1").wstring():L"");
                bridge->Start();const auto deadline=GetTickCount64()+15000;while(GetTickCount64()<deadline){
                    {std::scoped_lock lock(mutex);if(output.find(L"TTY_PROBE {")!=std::wstring::npos)break;}Sleep(20);}
                bridge->Close();std::wcout<<(script?L"SCRIPT: ":L"INLINE: ")<<output<<std::endl;
            }
            return 0;
        }
        if(argc==2&&std::wstring_view(argv[1])==L"--script-only"){
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            base=fs::temp_directory_path()/(L"aicli-script-tests-"+std::to_wstring(GetCurrentProcessId()));
            const auto directory=base/L"中文 project's folder";
            fs::create_directories(directory);
            for(int mode=0;mode<2;++mode){
                if(mode)aicli::app::ActivateWindowsPowerShellFallback();
                fs::remove(directory/L"cwd.marker");
                const auto script=directory/L"startup script.ps1";
                // BOM is required for non-ASCII paths in Windows PowerShell 5.1.
                const auto location=PowerShellLiteral(directory);
                const std::wstring body=L"Import-Module PSReadLine\r\n"
                    L"Set-PSReadLineOption -HistorySavePath "+PowerShellLiteral(directory/L"history.txt")+L"\r\n"
                    L"[IO.File]::WriteAllText("+PowerShellLiteral(directory/L"history.txt")+L", \"[Console]::WriteLine(('AICLI_'+'HISTORY_OK'))\"+[char]10)\r\n"
                    L"[Console]::WriteLine(('AICLI_'+'SCRIPT_OK'))\r\n"
                    L"[IO.File]::WriteAllText((Join-Path (Get-Location).Path 'cwd.marker'),'ok')\r\n"
                    L"[Console]::WriteLine(('AICLI_'+'CWD_OK'))\r\n";
                const int size=WideCharToMultiByte(CP_UTF8,0,body.data(),static_cast<int>(body.size()),nullptr,0,nullptr,nullptr);
                std::string utf8(size,'\0');WideCharToMultiByte(CP_UTF8,0,body.data(),static_cast<int>(body.size()),utf8.data(),size,nullptr,nullptr);
                {std::ofstream file(script,std::ios::binary);file<<"\xEF\xBB\xBF"<<utf8;Require(static_cast<bool>(file),"write startup fixture");}
                std::mutex mutex;std::wstring output;
                auto bridge=winrt::make_self<aicli::terminal::ConPtyConnectionBridge>(directory.wstring(),
                    L"SHOULD_NOT_BE_SENT_TO_TERMINAL",
                    [&](std::wstring_view value){std::scoped_lock lock(mutex);output+=value;},
                    std::function<void(uint32_t,uint32_t)>{},std::function<void(std::wstring_view)>{},false,false,script.wstring());
                auto await=[&](std::wstring_view marker){const auto deadline=GetTickCount64()+15000;while(GetTickCount64()<deadline){
                    {std::scoped_lock lock(mutex);if(output.find(marker)!=std::wstring::npos)return;}Sleep(20);}
                    {std::scoped_lock lock(mutex);std::wcerr<<L"Script output (mode "<<mode<<L"): "<<output<<std::endl;}
                    throw std::runtime_error("script output marker not received");};
                bridge->Start();Require(bridge->State()==winrt::Microsoft::Terminal::TerminalConnection::ConnectionState::Connected,"script ConPTY launch");
                await(L"AICLI_SCRIPT_OK");await(L"AICLI_CWD_OK");
                Require(fs::exists(directory/L"cwd.marker"),"script used wrong working directory");
                const std::wstring up=L"\x1b[A\r";
                bridge->WriteInput(winrt::array_view<const char16_t>{reinterpret_cast<const char16_t*>(up.data()),static_cast<uint32_t>(up.size())});
                await(L"AICLI_HISTORY_OK");
                const std::wstring input=L"[Console]::WriteLine(('AICLI_'+'INPUT_OK'))\r";
                bridge->WriteInput(winrt::array_view<const char16_t>{reinterpret_cast<const char16_t*>(input.data()),static_cast<uint32_t>(input.size())});
                await(L"AICLI_INPUT_OK");bridge->Close();
                Require(!fs::exists(script),"closed session retained startup script");
                Require(output.find(L"OutputEncoding")==std::wstring::npos&&output.find(L"Set-Location")==std::wstring::npos&&
                    output.find(L"SHOULD_NOT_BE_SENT")==std::wstring::npos&&output.find(L"ParserError")==std::wstring::npos,"startup script commands echoed or failed");
            }
            std::error_code cleanupError;
            for(int attempt=0;attempt<50;++attempt){fs::remove_all(base,cleanupError);if(!cleanupError)break;Sleep(20);}
            Require(!cleanupError,"script fixture cleanup failed");
            std::cout<<"PowerShell 7 and 5.1 startup scripts: no command echo, Unicode/apostrophe cwd, subsequent input and cleanup passed\n";return 0;
        }
        if(argc==2&&std::wstring_view(argv[1])==L"--output-only"){
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            std::wstring emitted;
            auto bridge=winrt::make_self<aicli::terminal::ConPtyConnectionBridge>(L"",L"",
                [&](std::wstring_view value){emitted+=value;},
                std::function<void(uint32_t,uint32_t)>{},std::function<void(std::wstring_view)>{},false,true);
            bridge->SyncOutputLog(L"first\n",L"run1");bridge->Start();
            Require(emitted.find(L"first\r\n")!=std::wstring::npos,"initial pending service output lost");
            emitted.clear();bridge->SyncOutputLog(L"first\n\x1b[31mred\x1b[0m\n",L"run1");
            Require(emitted==L"\x1b[31mred\x1b[0m\r\n","service output not appended with VT colors");
            emitted.clear();bridge->SyncOutputLog(L"first\n\x1b[31mred\x1b[0m\n",L"run1");
            Require(emitted.empty(),"unchanged poll repainted service");
            bridge->SyncOutputLog(L"\x1b[31mred\x1b[0m\nnext\n",L"run1");
            Require(emitted==L"next\r\n","bounded log tail duplicated or reset terminal");
            emitted.clear();bridge->SyncOutputLog(L"restarted\n",L"run2");
            Require(emitted.starts_with(L"\x1b[0m\x1b[2J\x1b[3J\x1b[H")&&emitted.ends_with(L"restarted\r\n"),"restart mixed old and new logs");
            bridge->Close();emitted.clear();bridge->SyncOutputLog(L"late",L"run2");
            Require(emitted.empty(),"closed output viewer received logs");
            std::cout<<"Service VT log append, pending initialization, unchanged polling, bounded tail and restart passed\n";return 0;
        }
        if(argc==2&&std::wstring_view(argv[1])==L"--direct-only"){
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            std::mutex mutex;std::wstring output;

            const auto directory=fs::temp_directory_path();
            auto bridge=winrt::make_self<aicli::terminal::ConPtyConnectionBridge>(directory.wstring(),
                aicli::app::PowerShellRuntimeInfo().CommandLine(),
                [&](std::wstring_view value){std::scoped_lock lock(mutex);output+=value;},
                std::function<void(uint32_t,uint32_t)>{},std::function<void(std::wstring_view)>{},true);
            bridge->Start();Require(bridge->State()==winrt::Microsoft::Terminal::TerminalConnection::ConnectionState::Connected,"direct PowerShell launch");
            const std::wstring input=L"Write-Output AICLI_DIRECT_PS_OK\r(Get-Location).Path\r";
            bridge->WriteInput(winrt::array_view<const char16_t>{reinterpret_cast<const char16_t*>(input.data()),static_cast<uint32_t>(input.size())});
            const auto deadline=GetTickCount64()+10000;
            while(GetTickCount64()<deadline){bool done;{std::scoped_lock lock(mutex);done=output.find(L"AICLI_DIRECT_PS_OK")!=std::wstring::npos&&output.find(directory.wstring().substr(0,directory.wstring().size()-1))!=std::wstring::npos;}if(done)break;Sleep(20);}
            bridge->Close();
            Require(output.find(L"AICLI_DIRECT_PS_OK")!=std::wstring::npos,"direct PowerShell does not accept input");
            Require(output.find(L"OutputEncoding")==std::wstring::npos&&output.find(L"Set-Location")==std::wstring::npos&&output.find(L"ParserError")==std::wstring::npos,"direct PowerShell received PowerShell startup commands");
            std::cout<<"Direct PowerShell accepts input in its working directory without injected startup commands\n";return 0;
        }
        if (argc >= 3 && std::wstring(argv[1]).starts_with(L"--")) return Helper(argc, argv);
        Require(argc == 2, "Pass close-running-terminals.ps1 path");
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        auto temp_root = fs::absolute(fs::temp_directory_path()).lexically_normal();
        if (temp_root.filename().empty()) temp_root = temp_root.parent_path();
        base = temp_root / (L"aicli-session-tests-" + std::to_wstring(GetCurrentProcessId()) +
                            L"-" + std::to_wstring(GetTickCount64()));
        Require(base.parent_path() == temp_root, "Test directory stays within the temporary workspace");
        fs::create_directory(base);
        Run(base, fs::absolute(argv[1]));
        fs::remove_all(base);
        std::cout << "Session process lifecycle tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        if (!base.empty()) std::wcerr << L"Test artifacts: " << base.wstring() << L'\n';
        return 1;
    }
}
