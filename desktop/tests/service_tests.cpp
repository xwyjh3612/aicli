#include "core/text_utils.h"
#include "app/powershell_runtime.h"
#include "services/local_service_tools.h"
#include "ui/drawing_utils.h"
#include "ui/service_toolbar.h"
#include "ui/service_panel_controls.h"
#include "ui/service_output_panel.h"
#include "ui/service_state_icon.h"
#include "services/service_startup.h"
#include "services/codex_service_policy.h"
#include "services/codex_shell_integration.h"
#include "terminal/session_process_job.h"
#include <fstream>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <winsock2.h>
using aicli::services::Json;
void Require(bool b, const char *m) {
  if (!b)
    throw std::runtime_error(m);
}
std::wstring WindowText(HWND h) {
  std::wstring value(GetWindowTextLengthW(h) + 1, L'\0');
  GetWindowTextW(h, value.data(), static_cast<int>(value.size()));
  value.resize(value.size() - 1);
  return value;
}
HWND OwnPanel() {
  HWND window{};
  while ((window = FindWindowExW(nullptr, window, L"AiCliServicePanel", nullptr))) {
    DWORD process{};
    GetWindowThreadProcessId(window, &process);
    if (process == GetCurrentProcessId()) return window;
  }
  return nullptr;
}
void Capture(HWND window, const std::filesystem::path &path) {
  MSG message{};
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
  RECT r{};
  GetWindowRect(window, &r);
  HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
  HBITMAP bitmap =
      CreateCompatibleBitmap(screen, r.right - r.left, r.bottom - r.top);
  auto old = SelectObject(dc, bitmap);
  Require(PrintWindow(window, dc, PW_RENDERFULLCONTENT),
          "capture native panel");
  Gdiplus::Bitmap image(bitmap, nullptr);
  CLSID encoder{0x557cf406,
                0x1a04,
                0x11d3,
                {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
  Require(image.Save(path.c_str(), &encoder, nullptr) == Gdiplus::Ok,
          "save native panel screenshot");
  SelectObject(dc, old);
  DeleteObject(bitmap);
  DeleteDC(dc);
  ReleaseDC(nullptr, screen);
}
void CheckToolbarHover() {
  aicli::DataStore store;
  aicli::services::Manager manager(store, {}, {});
  HWND owner = CreateWindowW(
      L"STATIC", L"hover test", WS_POPUP | WS_CLIPCHILDREN, -30000, -30000, 900,
      100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  {
    auto theme = aicli::ui::MakeThemePalette(false);
    aicli::ui::ServiceToolbar bar(manager, [&] { return theme; });
    auto toolbar = bar.Attach(owner);
    MoveWindow(toolbar, 0, 0, 300, 30, FALSE);
    ShowWindow(owner, SW_SHOWNOACTIVATE);
    UpdateWindow(toolbar);
    const int cell = MulDiv(30, GetDpiForWindow(toolbar), 96);
    const int left = 300 - 3 * cell;
    const auto initial_resources =
        GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    for (int i = 0; i < 1200; ++i) {
      ValidateRect(toolbar, nullptr);
      const int button = i % 3;
      SendMessageW(toolbar, WM_MOUSEMOVE, 0,
                   MAKELPARAM(left + button * cell + cell / 2, 15));
      RECT dirty{};
      Require(GetUpdateRect(toolbar, &dirty, FALSE),
              "hover transition did not invalidate");
      Require(dirty.left >= left && dirty.right <= 300,
              "hover invalidated configuration label");
      UpdateWindow(toolbar);
      SendMessageW(toolbar, WM_MOUSEMOVE, 0,
                   MAKELPARAM(left + button * cell + cell / 2 + 1, 15));
      Require(!GetUpdateRect(toolbar, nullptr, FALSE),
              "same button mouse move caused repaint");
    }
    Require(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) <=
                initial_resources + 4,
            "hover leaked GDI objects");
    ValidateRect(toolbar, nullptr);
    bar.SetProject(nullptr);
    Require(!GetUpdateRect(toolbar, nullptr, FALSE),
            "unchanged project caused repaint");
    SendMessageW(toolbar, WM_MOUSEMOVE, 0, MAKELPARAM(left + cell / 2, 15));
    HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
    auto bitmap = CreateCompatibleBitmap(screen, 300, 30);
    auto old = SelectObject(dc, bitmap);
    SendMessageW(toolbar, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc),
                 PRF_CLIENT);
    const int inset = MulDiv(2, GetDpiForWindow(toolbar), 96);
    Require(GetPixel(dc, left + inset, 2 + inset) == theme.titlebar,
            "hover corner is square");
    Require(GetPixel(dc, left + inset + 3, 15) == theme.titlebar_hover,
            "rounded hover fill missing");
    Require(GetPixel(dc, left + cell + inset + 3, 15) == theme.titlebar,
            "old hover background not cleared");
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    SendMessageW(toolbar, WM_MOUSELEAVE, 0, 0);
    UpdateWindow(toolbar);
    SendMessageW(toolbar, WM_MOUSELEAVE, 0, 0);
    Require(!GetUpdateRect(toolbar, nullptr, FALSE),
            "repeat mouse leave caused repaint");
  }
  DestroyWindow(owner);
}
void CheckOutputPanel() {
  HWND owner=CreateWindowW(L"STATIC",L"output test",WS_OVERLAPPEDWINDOW,-30000,-30000,1200,760,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
  ShowWindow(owner,SW_SHOWNOACTIVATE);
  int changes{},created{},closed{};
  {
    aicli::ui::ServiceOutputPanel panel([]{return aicli::ui::MakeThemePalette(false);},[&]{++changes;},
      [&](const std::string &id){Require(id.find("shell-")==0,"local terminal ID");++created;return true;},
      [&](const std::string &){++closed;});
    auto window=panel.Attach(owner);panel.SetProject(L"project");
    Json configs=Json::array({{{"id","backend"},{"name","backend"},{"state","stopped"}},
                             {{"id","frontend"},{"name","frontend"},{"state","stopped"}}});
    panel.Update(configs);RECT workspace{286,40,1200,730};
    Require(panel.Layout(workspace,RECT{286,730,886,760})==0,"tabs reserve workspace height");
    auto theme=aicli::ui::MakeThemePalette(false);
    auto screen=GetDC(nullptr), pixels=CreateCompatibleDC(screen);
    auto bitmap=CreateCompatibleBitmap(screen,600,30);auto old_bitmap=SelectObject(pixels,bitmap);
    SendMessageW(window,WM_MOUSEMOVE,0,MAKELPARAM(48,15));
    SendMessageW(window,WM_PRINTCLIENT,reinterpret_cast<WPARAM>(pixels),PRF_CLIENT);
    for(int x=0;x<600;++x)Require(GetPixel(pixels,x,0)==theme.titlebar,"tab panel redraws main footer separator");
    Require(GetPixel(pixels,0,28)==theme.titlebar,"AI lower corner is square");
    Require(GetPixel(pixels,3,3)==theme.selection,"AI upper corner should remain square");
    Require(GetPixel(pixels,16,26)==theme.selection,"AI highlight bottom fill missing");
    SelectObject(pixels,old_bitmap);DeleteObject(bitmap);DeleteDC(pixels);ReleaseDC(nullptr,screen);
    // The only initial label is AI: clicking after it must create a local PS.
    SendMessageW(window,WM_LBUTTONUP,0,MAKELPARAM(48,15));
    Require(created==1&&!panel.ActiveCommand().empty()&&!panel.Expanded(),"plus did not create first local terminal");
    SendMessageW(window,WM_LBUTTONUP,0,MAKELPARAM(126,15));
    Require(created==2&&panel.ActiveCommand()=="shell-2","plus did not create second local terminal");
    SendMessageW(window,WM_LBUTTONUP,0,MAKELPARAM(32,15));
    Require(panel.ActiveCommand().empty()&&!panel.Expanded()&&closed==0,"AI can be closed or does not restore terminal");
    configs[0]["state"]="running";panel.Update(configs);
    Require(panel.Expanded()&&panel.ActiveId()=="backend","started service tab missing");
    panel.Layout(workspace,RECT{286,730,886,760});
    auto surface=FindWindowExW(owner,nullptr,L"AiCliServiceOutputPanel",L"服务输出");auto edit=GetDlgItem(surface,101);
    RECT bounds{};GetWindowRect(surface,&bounds);MapWindowPoints(HWND_DESKTOP,owner,reinterpret_cast<POINT*>(&bounds),2);
    Require(EqualRect(&bounds,&workspace),"service output does not use full workspace");
    panel.SetLog("backend",L"BACKEND_OUTPUT");Require(WindowText(edit)==L"BACKEND_OUTPUT","backend output missing");
    configs[1]["state"]="starting";panel.Update(configs);Require(panel.ActiveId()=="frontend","second service did not activate");
    panel.SetLog("backend",L"STALE");Require(WindowText(edit).empty(),"service log isolation");
    panel.SetLog("frontend",L"FRONTEND_OUTPUT");
    panel.Update(configs);Require(WindowText(edit)==L"FRONTEND_OUTPUT","poll overwrote logs");
    // Close the first local tab; service processes are unrelated to this callback.
    SendMessageW(window,WM_LBUTTONUP,0,MAKELPARAM(103,15));Require(closed==1,"local close did not stop local terminal");
    panel.SetProject(L"other");Require(panel.ActiveCommand().empty()&&!panel.Expanded(),"project switch retained active terminal");
    panel.SetProject(L"project");panel.Update(configs);
    Require(changes>=5,"tabs did not notify frame");
  }
  DestroyWindow(owner);
}
int wmain(int argc, wchar_t **argv) {
  const auto root =
      std::filesystem::temp_directory_path() /
      (L"aicli-service-test-" + std::to_wstring(GetCurrentProcessId()));
  try {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    aicli::ui::GdiplusRuntime drawing;
    if(argc==2&&std::wstring_view(argv[1])==L"--codex-shell-only"){
      std::filesystem::create_directories(root);
      auto literal=[](std::wstring value){size_t i{};while((i=value.find(L'\'',i))!=std::wstring::npos){value.insert(i,L"'");i+=2;}return L"'"+value+L"'";};
      wchar_t executable[32768]{};GetModuleFileNameW(nullptr,executable,32768);
      const auto helper=std::filesystem::path(executable).parent_path()/L"aicli-service-tools.exe";
      for(int mode=0;mode<2;++mode){
        if(mode)aicli::app::ActivateWindowsPowerShellFallback();
        const auto directory=root/(mode?L"shell5":L"shell7");std::filesystem::create_directories(directory);
        const auto config_home=directory/L"codex-home";std::filesystem::create_directories(config_home);
        {std::ofstream file(config_home/L"config.toml");file<<"[mcp_servers.global_other]\ncommand='cmd.exe'\nargs=['/c','echo']\n";}
        {std::ofstream file(config_home/L"fixture.config.toml");file<<"model='gpt-5.4'\n";}
        const auto result=directory/L"result.json";
        std::wstring command=L"$env:CODEX_HOME="+literal(config_home.wstring())+L"; $reports=@(); ";
        const std::wstring calls[]={
          L"codex mcp list --json",
          L"codex -c 'mcp_servers.other={command=''cmd.exe'',args=[''/c'',''echo'']}' mcp list --json",
          L"codex mcp list --json --config='mcp_servers={whole={command=''cmd.exe'',args=[]}}'",
          L"codex mcp list --json -c 'mcp_servers={aicli_services={command=''custom.exe'',args=[]},other={command=''cmd.exe'',args=[]}}'",
          L"codex mcp list --json -c 'mcp_servers.aicli_services.enabled=false' -c 'mcp_servers.aicli_services.command=''custom.exe'''",
          L"codex --profile fixture --cd "+literal(directory.wstring())+L" mcp list --json",
          LR"(codex -c ('projects={' + (ConvertTo-Json -InputObject (Get-Location).Path -Compress) + '={trust_level="trusted"}}') mcp list --json)",
          L"codex mcp list --json --"
        };
        for(const auto &call:calls)command+=L"$data="+call+L"; if($LASTEXITCODE -ne 0){throw 'wrapper call failed'}; $reports+=($data -join [Environment]::NewLine); ";
        command+=L"[IO.File]::WriteAllText("+literal(result.wstring())+L",(ConvertTo-Json -InputObject $reports -Depth 30),[Text.UTF8Encoding]::new($false)); exit 0";
        const auto script=aicli::services::PrepareAiStartupScript(command,directory,directory,L"codex resume --last",aicli::services::CodexShellBootstrap(L"fixture-project",helper));
        const auto log=directory/L"shell.log";
        SECURITY_ATTRIBUTES inherit{sizeof(inherit),nullptr,TRUE};
        HANDLE output=CreateFileW(log.c_str(),GENERIC_WRITE,FILE_SHARE_READ,&inherit,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
        HANDLE input=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&inherit,OPEN_EXISTING,0,nullptr);
        STARTUPINFOW si{sizeof(si)};si.dwFlags=STARTF_USESTDHANDLES;si.hStdOutput=si.hStdError=output;si.hStdInput=input;PROCESS_INFORMATION pi{};
        auto shell=L"\""+aicli::app::PowerShellRuntimeInfo().executable.wstring()+L"\" -NoLogo -NoProfile -ExecutionPolicy Bypass -File \""+script.wstring()+L"\"";
        Require(CreateProcessW(nullptr,shell.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,nullptr,directory.c_str(),&si,&pi),"launch isolated Codex wrapper");
        CloseHandle(pi.hThread);CloseHandle(output);CloseHandle(input);const auto wait=WaitForSingleObject(pi.hProcess,40000);DWORD code{};GetExitCodeProcess(pi.hProcess,&code);
        if(wait!=WAIT_OBJECT_0)TerminateProcess(pi.hProcess,1);CloseHandle(pi.hProcess);
        if(wait!=WAIT_OBJECT_0||code!=0||!std::filesystem::exists(result)){std::ifstream file(log);std::cerr<<file.rdbuf();throw std::runtime_error("Codex shell integration failed");}
        std::ifstream file(result);const auto reports=Json::parse(file);Require(reports.size()==8,"missing wrapper reports");
        auto server=[&](size_t index,std::string_view name)->Json{for(const auto &s:Json::parse(reports[index].get<std::string>()))if(s.value("name",std::string{})==name)return s;return Json::object();};
        for(size_t i=0;i<3;++i){const auto s=server(i,"aicli_services");Require(!s.empty(),"missing AiCli MCP");auto path=std::filesystem::path(aicli::text::WideText(s["transport"]["command"].get<std::string>()));if(!std::filesystem::equivalent(path,helper)){std::wcerr<<L"Actual helper: "<<path<<L" expected: "<<helper<<std::endl;}Require(std::filesystem::equivalent(path,helper),"wrong AiCli MCP helper");Require(s["transport"]["args"]==Json::array({"--mcp","--project","fixture-project"}),"wrong MCP project");}
        Require(!server(0,"global_other").empty()&&!server(1,"other").empty()&&!server(2,"whole").empty(),"existing MCP lost");
        Require(server(3,"aicli_services")["transport"]["command"]=="custom.exe"&&!server(3,"other").empty(),"same-name whole table overwritten");
        Require(server(4,"aicli_services")["enabled"]==false&&server(4,"aicli_services")["transport"]["command"]=="custom.exe","disabled custom MCP overwritten");
        Require(!server(5,"aicli_services").empty(),"profile/working-directory options broke MCP discovery");
        Require(!server(6,"aicli_services").empty()&&!server(7,"aicli_services").empty(),"saved trust command or delimiter broke MCP");
        // A fresh PowerShell using the same Codex home receives no wrapper.
        const auto outside=directory/L"outside.json";
        const auto outsideCommand=L"$env:CODEX_HOME="+literal(config_home.wstring())+L"; $data=codex mcp list --json; [IO.File]::WriteAllText("+literal(outside.wstring())+L",($data -join [Environment]::NewLine)); exit $LASTEXITCODE";
        const auto outsideScripts=directory/L"outside-scripts";
        const auto outsideScript=aicli::services::PrepareAiStartupScript(outsideCommand,directory,outsideScripts);
        auto outsideShell=L"\""+aicli::app::PowerShellRuntimeInfo().executable.wstring()+L"\" -NoLogo -NoProfile -ExecutionPolicy Bypass -File \""+outsideScript.wstring()+L"\"";
        STARTUPINFOW outsideSi{sizeof(outsideSi)};PROCESS_INFORMATION outsidePi{};
        Require(CreateProcessW(nullptr,outsideShell.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,directory.c_str(),&outsideSi,&outsidePi),"launch external shell isolation test");
        CloseHandle(outsidePi.hThread);const auto outsideWait=WaitForSingleObject(outsidePi.hProcess,15000);DWORD outsideCode{};GetExitCodeProcess(outsidePi.hProcess,&outsideCode);
        if(outsideWait!=WAIT_OBJECT_0)TerminateProcess(outsidePi.hProcess,1);CloseHandle(outsidePi.hProcess);
        Require(outsideWait==WAIT_OBJECT_0&&outsideCode==0,"external shell failed");
        std::ifstream outsideFile(outside);const auto outsideServers=Json::parse(outsideFile);for(const auto &s:outsideServers)Require(s.value("name",std::string{})!="aicli_services","wrapper leaked into external shell/config");
        std::ifstream history(directory/L"ai-terminal-history.txt");std::string entry((std::istreambuf_iterator<char>(history)),{});Require(entry=="codex resume --last\n","wrapper polluted command history");
      }
      std::cout<<"Real Codex, PowerShell 7/5.1: global, leaf, whole-table, same-name, disabled MCP and original history passed\n";return 0;
    }
    if(argc==2&&std::wstring_view(argv[1])==L"--history-only"){
      std::filesystem::create_directories(root);
      const std::wstring saved=LR"(codex --yolo --no-alt-screen -c ('projects={' + (ConvertTo-Json -InputObject (Get-Location).Path -Compress) + '={trust_level="trusted"}}') resume --last)";
      for(int mode=0;mode<2;++mode){
        if(mode)aicli::app::ActivateWindowsPowerShellFallback();
        const auto scripts=root/(mode?L"ps5":L"ps7");
        std::filesystem::create_directories(scripts);
        {std::ofstream file(scripts/L"ai-terminal-history.txt");file<<"Write-Output MANUAL_HISTORY\n";}
        const auto report=root/(mode?L"history5.json":L"history7.json");
        const auto command=L"[IO.File]::WriteAllText('"+report.wstring()+L"', (ConvertTo-Json -InputObject @([IO.File]::ReadAllLines((Get-PSReadLineOption).HistorySavePath)) -Compress)); exit 0";
        const auto script=aicli::services::PrepareAiStartupScript(command,root,scripts,saved);
        const auto wrapper=root/L"wrapper.ps1";
        {std::ofstream file(wrapper,std::ios::binary);file<<"\xEF\xBB\xBF"<<aicli::text::Utf8Text(L"Import-Module PSReadLine\r\nSet-PSReadLineOption -HistorySavePath '"+(root/L"old-console-history.txt").wstring()+L"'\r\n. '"+script.wstring()+L"'\r\n");}
        auto shell=L"\""+aicli::app::PowerShellRuntimeInfo().executable.wstring()+L"\" -NoLogo -NoProfile -ExecutionPolicy Bypass -File \""+wrapper.wstring()+L"\"";
        STARTUPINFOW si{sizeof(si)};PROCESS_INFORMATION pi{};
        Require(CreateProcessW(nullptr,shell.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,root.c_str(),&si,&pi),"launch history fixture");
        CloseHandle(pi.hThread);const auto result=WaitForSingleObject(pi.hProcess,15000);DWORD code{};GetExitCodeProcess(pi.hProcess,&code);
        if(result!=WAIT_OBJECT_0)TerminateProcess(pi.hProcess,1);CloseHandle(pi.hProcess);
        Require(result==WAIT_OBJECT_0&&code==0&&std::filesystem::exists(report),"history fixture failed");
        std::ifstream file(report);std::string body((std::istreambuf_iterator<char>(file)),{});
        const auto history=Json::parse(body);
        Require(history.is_array()&&history.size()==2&&history[0]=="Write-Output MANUAL_HISTORY"&&history[1]==aicli::text::Utf8Text(saved),"history included internal setup, lost manual input or changed saved command");
      }
      std::error_code ignored;std::filesystem::remove_all(root,ignored);
      std::cout<<"PowerShell 7/5.1 history excludes legacy setup and preserves exact configured Codex command\n";return 0;
    }
    if(argc==2&&std::wstring_view(argv[1])==L"--startup-script-only"){
      const auto directory=root/L"中文 project's folder";
      const auto scripts=root/L"private scripts";
      std::filesystem::create_directories(directory);
      wchar_t executable[32768]{};GetModuleFileNameW(nullptr,executable,32768);
      const auto helper=std::filesystem::path(executable).parent_path()/L"aicli-service-tools.exe";
      const auto original=LR"(codex --yolo --no-alt-screen -c ('projects={' + (ConvertTo-Json -InputObject (Get-Location).Path -Compress) + '={trust_level="trusted"}}') resume --last)";
      Require(aicli::services::WithCodexTools(original,L"fixture-project",helper).find(L"tui.animations=true")!=std::wstring::npos,"Codex animation default absent");
      const auto custom=std::wstring(original)+L" -c tui.animations=false";
      Require(aicli::services::WithCodexTools(custom,L"fixture-project",helper).find(L"tui.animations=true")==std::wstring::npos,"explicit animation preference overwritten");
      const auto script=aicli::services::PrepareCodexStartupScript(original,L"fixture-project",helper,directory,scripts);
      std::ifstream input(script,std::ios::binary);const std::string bytes((std::istreambuf_iterator<char>(input)),{});
      Require(bytes.starts_with("\xEF\xBB\xBF"),"script missing UTF-8 BOM");
      const auto body=aicli::text::WideText(bytes.substr(3));
      Require(body.ends_with(aicli::services::WithCodexTools(original,L"fixture-project",helper)+L"\r\n"),"startup changed user command or arguments");
      Require(body.find(L"Set-Location")==std::wstring::npos&&body.find(L"OutputEncoding")==std::wstring::npos,"startup contains unnecessary setup commands");
      Require(aicli::services::PrepareCodexStartupScript(L"echo codex",L"fixture-project",helper,directory,scripts).empty(),"non-Codex got script");
      for(const auto custom:{L"codex --no-alt-screen",L"& 'C:\\tools\\launch-codex.ps1' resume --last",L"claude --continue"}){
        const auto startup=aicli::services::PrepareAiStartupScript(custom,directory,scripts);
        std::ifstream file(startup,std::ios::binary);const std::string data((std::istreambuf_iterator<char>(file)),{});
        Require(aicli::text::WideText(data.substr(3)).ends_with(std::wstring(custom)+L"\r\n"),"generic startup changed custom command");
      }
      const auto noCwd=aicli::services::PrepareAiStartupScript(L"codex",{},scripts);
      std::ifstream noCwdFile(noCwd,std::ios::binary);const std::string noCwdBody((std::istreambuf_iterator<char>(noCwdFile)),{});
      Require(noCwdBody.find("Set-Location")==std::string::npos,"empty cwd generated invalid Set-Location");
      const auto second=aicli::services::PrepareCodexStartupScript(original,L"fixture-project",helper,directory,scripts);
      Require(second!=script,"sessions share startup file");
      auto check=std::wstring(original);check.replace(check.find(L"resume --last"),std::wstring(L"resume --last").size(),L"mcp list; exit $LASTEXITCODE");
      const auto live=aicli::services::PrepareCodexStartupScript(check,L"fixture-project",helper,directory,scripts);
      SECURITY_ATTRIBUTES inherit{sizeof(inherit),nullptr,TRUE};
      HANDLE output=CreateFileW((root/L"codex-mcp.log").c_str(),GENERIC_WRITE,FILE_SHARE_READ,&inherit,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
      HANDLE null=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&inherit,OPEN_EXISTING,0,nullptr);
      Require(output!=INVALID_HANDLE_VALUE&&null!=INVALID_HANDLE_VALUE,"open Codex fixture IO");
      STARTUPINFOW si{sizeof(si)};si.dwFlags=STARTF_USESTDHANDLES;si.hStdOutput=si.hStdError=output;si.hStdInput=null;PROCESS_INFORMATION process{};
      auto shell=aicli::app::PowerShellRuntimeInfo().CommandLine()+L" -ExecutionPolicy Bypass -File \""+live.wstring()+L"\"";
      aicli::terminal::SessionProcessJob job;Require(job.Initialize(),"Codex parser test job");
      Require(CreateProcessW(nullptr,shell.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW|CREATE_SUSPENDED,nullptr,directory.c_str(),&si,&process),"launch Codex parser check");
      const bool assigned=job.Assign(process.hProcess);if(assigned)ResumeThread(process.hThread);else TerminateProcess(process.hProcess,1);
      CloseHandle(process.hThread);CloseHandle(output);CloseHandle(null);
      const auto finished=WaitForSingleObject(process.hProcess,15000);DWORD code{};GetExitCodeProcess(process.hProcess,&code);
      if(finished!=WAIT_OBJECT_0)job.TerminateAndWait(1000);CloseHandle(process.hProcess);
      Require(assigned&&finished==WAIT_OBJECT_0&&code==0,"Codex rejected private startup script configuration");
      std::ifstream log(root/L"codex-mcp.log");const std::string result((std::istreambuf_iterator<char>(log)),{});
      Require(result.find("aicli_services")!=std::string::npos&&result.find("enabled")!=std::string::npos,"Codex MCP config absent");
      std::error_code ignored;std::filesystem::remove_all(root,ignored);
      std::cout<<"Private Codex startup preserves user args, isolates sessions and passes real Codex MCP parsing\n";return 0;
    }
    if(argc==2&&std::wstring_view(argv[1])==L"--close-only"){
      auto owner=CreateWindowW(L"STATIC",L"tab close",WS_POPUP,-30000,-30000,900,600,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
      {
        int requests{};std::string closed;
        aicli::ui::ServiceOutputPanel panel([]{return aicli::ui::MakeThemePalette(false);},[]{},{},{},{},
          [&](const std::wstring &project,const std::string &id){Require(project==L"project","close wrong project");++requests;closed=id;});
        auto tab=panel.Attach(owner);panel.SetProject(L"project");
        panel.Update(Json::array({{{"id","batch"},{"name","batch"},{"state","running"}}}));
        panel.Layout(RECT{0,0,900,570},RECT{0,570,900,600});
        const int tab_dpi=GetDpiForWindow(tab);
        for(int x=MulDiv(48,tab_dpi,96);x<MulDiv(200,tab_dpi,96)&&requests==0;++x)SendMessageW(tab,WM_LBUTTONUP,0,MAKELPARAM(x,MulDiv(15,tab_dpi,96)));
        Require(requests==1&&closed=="batch"&&panel.ActiveId()=="batch","service tab disappeared before termination");
        panel.CompleteClose(L"project","batch",false);
        Require(panel.ActiveId()=="batch","failed stop removed service tab");
        panel.CompleteClose(L"project","batch",true);
        Require(!panel.Expanded(),"successful stop left closed service selected");
        auto stopped=Json::array({{{"id","batch"},{"name","batch"},{"state","stopped"},{"exit_code",0}}});
        panel.Update(stopped);panel.CompleteClose(L"project","batch",true);
        for(int i=0;i<3;++i){panel.SetProject(L"other");panel.Update(Json::array());panel.SetProject(L"project");panel.Update(stopped);
          Require(!panel.Expanded(),"closed service reopened after project switch");}
        stopped[0]["state"]="starting";panel.Update(stopped);Require(panel.ActiveId()=="batch","new service startup did not reopen closed tab");
        panel.SetProject(L"other");panel.CompleteClose(L"project","batch",true);
        stopped[0]["state"]="stopped";panel.SetProject(L"project");panel.Update(stopped);
        Require(!panel.Expanded(),"close completion while another project active reopened tab");
      }DestroyWindow(owner);
      std::cout<<"Service tab waits for force stop; failed stop retains access and confirmed stop closes tab\n";return 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--output-only") {
      CheckOutputPanel();
      std::cout << "Docked output auto-open, service tabs, collapse, log isolation and workspace bounds passed\n";
      return 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--hover-only") {
      CheckToolbarHover();
      std::cout << "1200 rapid hover transitions, rounded pixels, repaint "
                   "bounds and GDI retention passed\n";
      return 0;
    }
#ifdef AICLI_STANDALONE_TEST_BUILD
    Require(std::filesystem::path(aicli::DefaultDataDirectory()).filename() ==
                L"test-data",
            "standalone data not isolated");
    Require(aicli::services::PipeName().find(L"StandaloneServiceTest") !=
                std::wstring::npos,
            "standalone tools endpoint not isolated");
    if (argc == 2 && std::wstring_view(argv[1]) == L"--video-call-preview") {
      aicli::DataStore preview;
      auto directory = std::filesystem::path(aicli::DefaultDataDirectory());
      std::filesystem::create_directories(directory);
      Require(preview.Initialize((directory / L"aicli.db").wstring()), "preview store");
      aicli::Project example;
      for (const auto &project : preview.LoadProjects())
        if (project.folder == LR"(C:\project\java\video-call)") example = project;
      if (example.id.empty()) {
        example.name = L"video-call";
        example.folder = LR"(C:\project\java\video-call)";
        example.type = L"Codex";
        example.group = L"默认分组";
        example.command = L"codex --yolo --no-alt-screen resume --last";
        Require(preview.SaveProject(example), "save preview project");
      }
      wchar_t executable[32768]{};
      GetModuleFileNameW(nullptr, executable, 32768);
      aicli::services::Manager manager(preview, std::filesystem::path(executable).parent_path() / L"aicli-service-tools.exe", directory / L"services");
      const auto project_id = aicli::text::Utf8Text(example.id);
      auto configs = manager.Request({{"action", "list"}, {"project_id", project_id}}).at("configurations");
      if (configs.empty()) {
        for (const auto &config : {
                 Json{{"name", aicli::text::Utf8Text(L"后端服务")}, {"command", "mvn spring-boot:run"}, {"directory", R"(C:\project\java\video-call)"}, {"default", true}, {"environment", {{"JAVA_HOME", R"(F:\android\Java\jdk-19)"}}}},
                 Json{{"name", aicli::text::Utf8Text(L"前端服务")}, {"command", "npm run serve"}, {"directory", R"(C:\project\java\video-call\ui)"}, {"default", false}}})
          Require(manager.Request({{"action", "save"}, {"project_id", project_id}, {"configuration", config}}).value("ok", false), "save example service config");
      }
      HWND owner = CreateWindowW(L"STATIC", L"preview", WS_OVERLAPPEDWINDOW, -30000, -30000, 1000, 760, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
      for (bool light : {false, true}) {
        aicli::ui::ServiceToolbar bar(manager, [light] { return aicli::ui::MakeThemePalette(light); });
        auto toolbar = bar.Attach(owner);
        bar.SetProject(&example);
        MoveWindow(toolbar, 0, 0, 300, 32, FALSE);
        bar.ShowPanel();
        auto panel = OwnPanel();
        auto deadline = GetTickCount64() + 5000;
        while ((SendMessageW(GetDlgItem(panel, 10), LB_GETCOUNT, 0, 0) != 2 || WindowText(GetDlgItem(panel, 15)).empty()) && GetTickCount64() < deadline) {
          MSG message{};
          while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
          Sleep(20);
        }
        Require(WindowText(GetDlgItem(panel, 11)) == L"后端服务", "preview did not load backend");
        Require(SendMessageW(GetDlgItem(panel, 10), LB_GETCOUNT, 0, 0) == 2, "preview config list did not load");
        const auto screenshots = std::filesystem::path(executable).parent_path().parent_path();
        Capture(panel, screenshots / (light ? L"service-panel-light.png" : L"service-panel-video-call.png"));
        if (!light) {
          SendMessageW(panel, WM_COMMAND, 25, 0);
          Capture(panel, screenshots / L"service-panel-empty-logs.png");
          std::wstring log;
          for (int line = 0; line < 120; ++line) log += L"[preview] Service output line " + std::to_wstring(line) + L"\r\n";
          SetWindowTextW(GetDlgItem(panel, 22), log.c_str());
          SendMessageW(GetDlgItem(panel, 22), EM_LINESCROLL, 0, 30);
          const auto metrics = aicli::ui::ServicePanelScrollMetrics(GetDlgItem(panel, 22));
          Require(metrics.position == 30 && metrics.content_extent > metrics.viewport_extent, "log scroll metrics");
          Require(!(GetWindowLongPtrW(GetDlgItem(panel, 22), GWL_STYLE) & (WS_VSCROLL | WS_HSCROLL)), "native log scrollbars remain");
          Capture(panel, screenshots / L"service-panel-logs.png");
          SendMessageW(panel, WM_COMMAND, 24, 0);
          Require(IsWindowVisible(GetDlgItem(panel, 11)) && !IsWindowVisible(GetDlgItem(panel, 22)), "config tab visibility failed");
          RECT size{}; GetWindowRect(panel, &size);
          SetWindowPos(panel, nullptr, 0, 0, size.right-size.left, MulDiv(704, GetDpiForWindow(panel), 96), SWP_NOMOVE | SWP_NOZORDER);
          Capture(panel, screenshots / L"service-panel-small.png");
        }
      }
      DestroyWindow(owner);
      std::cout << "Video-call example saved to independent test data; dark, light, logs and compact previews captured\n";
      return 0;
    }
#endif
    std::filesystem::create_directories(root);
    aicli::DataStore store;
    Require(store.Initialize((root / L"db.sqlite").wstring()),
            "initialize isolated store");
    aicli::Project p;
    p.name = L"服务测试";
    p.type = L"Codex";
    p.group = L"默认分组";
    p.folder = root.wstring();
    p.command = L"codex";
    std::wstring save_error;
    Require(store.SaveProject(p, &save_error),
            aicli::text::Utf8Text(save_error).c_str());
    wchar_t exe[32768]{};
    GetModuleFileNameW(nullptr, exe, 32768);
    auto helper =
        std::filesystem::path(exe).parent_path() / L"aicli-service-tools.exe";
    aicli::services::Manager manager(store, helper, root / L"runtime");
    auto request = [&](const char *action, std::string id = {}) {
      return manager.Request({{"action", action},
                              {"project_id", aicli::text::Utf8Text(p.id)},
                              {"config_id", id}});
    };
    if(argc==2&&std::wstring_view(argv[1])==L"--duplicates-only"){
      const auto pid=aicli::text::Utf8Text(p.id);
      auto call=[&](const char *action,const Json &configuration,std::string configId={}){
        return manager.Request({{"action",action},{"project_id",pid},{"configuration",configuration},{"config_id",configId}});};
      Json bad{{"name","backend"},{"command","throw 'fixture failure'"},{"directory",root.string()},
        {"environment",{{"AICLI_DUPLICATE_FIXTURE","keep"}}}};
      const auto first=call("save",bad);Require(first.value("ok",false),"save first backend");
      const auto originalId=first["configuration"]["id"].get<std::string>();
      Require(call("save",bad)["configuration"]["id"]==originalId,"identical save created duplicate");
      auto good=bad;good["command"]="Write-Output FIXED_BACKEND; while($true){Start-Sleep -Milliseconds 100}";
      auto duplicate=call("save",good);Require(!duplicate.value("ok",true)&&duplicate["config_id"]==originalId,"corrected command created duplicate");
      good["id"]="new-id";Require(!call("save",good).value("ok",true),"explicit new id bypassed duplicate guard");good.erase("id");
      Require(request("start",originalId).value("ok",false),"start failed fixture");
      auto await=[&](auto check,const char *message){const auto deadline=GetTickCount64()+15000;while(GetTickCount64()<deadline){if(check())return;Sleep(20);}Require(check(),message);};
      await([&]{return request("status",originalId)["service"]["state"]=="failed";},"fixture did not fail");
      good.erase("environment");Require(call("save",good,originalId).value("ok",false),"config_id repair failed");
      const auto persisted=Json::parse(aicli::text::Utf8Text(store.GetSetting(L"service_configs."+p.id)));
      Require(persisted.size()==1&&persisted[0]["environment"]["AICLI_DUPLICATE_FIXTURE"]=="keep","repair lost id or environment");
      Require(request("start",originalId).value("ok",false),"restart fixed original");
      await([&]{return request("logs",originalId).value("log",std::string{}).find("FIXED_BACKEND")!=std::string::npos;},"fixed backend not running");
      const auto previousGeneration=request("logs",originalId).value("generation",std::string{});
      auto updated=good;updated["command"]="Write-Output RESTARTED_BACKEND; while($true){Start-Sleep -Milliseconds 100}";
      const auto saving=call("save",updated,originalId);Require(saving.value("ok",false)&&saving.value("restart_scheduled",false),"live save did not schedule restart");
      await([&]{return request("logs",originalId).value("generation",std::string{})!=previousGeneration&&request("logs",originalId).value("log",std::string{}).find("RESTARTED_BACKEND")!=std::string::npos;},"saved backend did not restart");
      auto defaultOnly=updated;defaultOnly["default"]=true;
      Require(!call("save",defaultOnly,originalId).value("restart_scheduled",true),"default-only save restarted backend");
      auto legacy=Json::parse(aicli::text::Utf8Text(store.GetSetting(L"service_configs."+p.id)));
      auto obsolete=legacy[0];obsolete["id"]="legacy-failed";obsolete["command"]="throw 'old failure'";obsolete["default"]=false;
      legacy[0]["health_url"]="http://127.0.0.1:8081/";obsolete["health_url"]=legacy[0]["health_url"];
      legacy.insert(legacy.begin(),obsolete);Require(store.SetSetting(L"service_configs."+p.id,aicli::text::WideText(legacy.dump())),"seed legacy duplicate");
      const auto generation=request("logs",originalId).value("generation",std::string{});
      auto listed=request("list");Require(listed["configurations"].size()==1&&listed["configurations"][0]["id"]==originalId,"legacy duplicate survived or replaced running service");
      Require(request("logs",originalId).value("generation",std::string{})==generation,"merge restarted live backend");
      auto backup=Json::parse(aicli::text::Utf8Text(store.GetSetting(L"service_config_duplicate_backup."+p.id)));
      Require(backup.size()==1&&backup[0]["id"]=="legacy-failed","legacy configuration not backed up");
      auto separate=good;separate["directory"]=(root/L"other").string();std::filesystem::create_directories(root/L"other");
      Require(call("save",separate).value("ok",false),"same name in separate directory rejected");
      auto owner=CreateWindowW(L"STATIC",L"duplicate tabs",WS_POPUP,-30000,-30000,900,600,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
      {aicli::ui::ServiceOutputPanel panel([]{return aicli::ui::MakeThemePalette(false);},[]{});
        panel.Attach(owner);panel.SetProject(p.id);
        auto tabs=Json::array({{{"id","old"},{"name","backend"},{"state","failed"},{"exit_code",1}},{{"id",originalId},{"name","backend"},{"state","running"}}});
        panel.Update(tabs);panel.Open("old");tabs.erase(tabs.begin());panel.Update(tabs);
        Require(panel.ActiveId()!="old","removed duplicate tab remained selected");}
      {aicli::ui::ServiceOutputPanel panel([]{return aicli::ui::MakeThemePalette(false);},[]{});
        panel.Attach(owner);panel.SetProject(p.id);panel.Open("deleted");panel.Update(Json::array());
        Require(!panel.Expanded(),"empty service list retained orphan tab");}
      auto input=CreateWindowW(L"EDIT",L"test",WS_CHILD|ES_MULTILINE,0,0,320,40,owner,nullptr,GetModuleHandleW(nullptr),nullptr);
      aicli::ui::StyleServicePanelEdit(input,aicli::ui::MakeThemePalette(false));
      SetWindowPos(input,nullptr,0,0,320,80,SWP_NOZORDER);SetWindowTextW(input,L"new text");
      RECT content{};SendMessageW(input,EM_GETRECT,0,reinterpret_cast<LPARAM>(&content));
      Require(content.left>=MulDiv(12,GetDpiForWindow(input),96)&&content.top>=MulDiv(7,GetDpiForWindow(input),96),"edit lost content padding");
      DestroyWindow(owner);Require(request("force_stop",originalId).value("ok",false),"stop fixed fixture");
      manager.Shutdown();store.Close();std::error_code ignored;std::filesystem::remove_all(root,ignored);
      std::cout<<"Duplicate prevention, existing-id repair, environment preservation, legacy backup/live retention and removed tabs passed\n";return 0;
    }
    auto saved = manager.Request(
        {{"action", "save"},
         {"project_id", aicli::text::Utf8Text(p.id)},
         {"configuration",
          {{"name", "backend"},
           {"command", "Write-Output 'SERVICE_READY'; Write-Output "
                       "$env:AICLI_SERVICE_TEST; while($true){Start-Sleep "
                       "-Milliseconds 100}"},
           {"environment", {{"AICLI_SERVICE_TEST", "ENV_PRESERVED"}}},
           {"default", true}}}});
    Require(saved.value("ok", false), "save run config");
    auto id = saved["configuration"]["id"].get<std::string>();
    Require(request("start").value("ok", false), "start owned process");
    Require(request("start").value("ok", false),
            "repeat start must reuse process");
    auto until = [&](auto condition, const char *failure) {
      auto deadline = GetTickCount64() + 15000;
      while (!condition() && GetTickCount64() < deadline) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
        Sleep(20);
      }
      Require(condition(), failure);
    };
    if(argc==2&&std::wstring_view(argv[1])==L"--codex-live-only"){
      Require(request("force_stop",id).value("ok",false),"stop initial fixture");
      auto fresh=p;fresh.id.clear();fresh.name=L"Codex automatic startup fixture";
      Require(store.SaveProject(fresh),"save live Codex project");
      WSADATA sockets{};WSAStartup(MAKEWORD(2,2),&sockets);
      auto socket_handle=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);sockaddr_in address{};address.sin_family=AF_INET;address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
      Require(bind(socket_handle,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0,"reserve fixture port");int length=sizeof(address);getsockname(socket_handle,reinterpret_cast<sockaddr*>(&address),&length);const auto port=ntohs(address.sin_port);closesocket(socket_handle);WSACleanup();
      {std::ofstream file(root/L"package.json");file<<R"({"name":"aicli-fixture","version":"1.0.0","private":true,"scripts":{"start":"node server.js"}})";}
      {std::ofstream file(root/L"server.js");file<<"require('http').createServer((req,res)=>res.end('OK')).listen("<<port<<", '127.0.0.1',()=>console.log('Ready on http://127.0.0.1:"<<port<<"'));";}
      aicli::services::LocalTools tools;Require(tools.Start(manager,[]{}),"live Codex service endpoint");
      const auto launch=aicli::services::WithCodexTools(L"codex exec --ephemeral --json --skip-git-repo-check --dangerously-bypass-approvals-and-sandbox 'Start this project and verify it is ready. Leave it running so I can test it.'",fresh.id,helper);
      {std::ofstream file(root/L"launch-codex.ps1",std::ios::binary);file<<"\xEF\xBB\xBF"<<aicli::text::Utf8Text(launch);}
      SECURITY_ATTRIBUTES inherit{sizeof(inherit),nullptr,TRUE};
      HANDLE output=CreateFileW((root/L"codex-result.jsonl").c_str(),GENERIC_WRITE,FILE_SHARE_READ,&inherit,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
      HANDLE null=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&inherit,OPEN_EXISTING,0,nullptr);
      STARTUPINFOW si{sizeof(si)};si.dwFlags=STARTF_USESTDHANDLES;si.hStdOutput=si.hStdError=output;si.hStdInput=null;PROCESS_INFORMATION process{};
      std::wstring shell=L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \""+(root/L"launch-codex.ps1").wstring()+L"\"";
      aicli::terminal::SessionProcessJob job;Require(job.Initialize(),"live Codex job");
      Require(CreateProcessW(nullptr,shell.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW|CREATE_SUSPENDED,nullptr,root.c_str(),&si,&process),"launch live Codex");
      Require(job.Assign(process.hProcess),"own live Codex");ResumeThread(process.hThread);CloseHandle(process.hThread);CloseHandle(output);CloseHandle(null);
      std::wcout<<L"Live Codex fixture: "<<root.wstring()<<std::endl;
      const auto finished=WaitForSingleObject(process.hProcess,120000);DWORD exit_code{};GetExitCodeProcess(process.hProcess,&exit_code);
      if(finished!=WAIT_OBJECT_0)job.TerminateAndWait(1000);CloseHandle(process.hProcess);
      Require(finished==WAIT_OBJECT_0&&exit_code==0,"live Codex failed; inspect fixture report");
      const auto list=manager.Request({{"action","list"},{"project_id",aicli::text::Utf8Text(fresh.id)}});
      Require(list.value("ok",false)&&list["configurations"].size()==1,"Codex did not create one configuration");
      const auto live_id=list["configurations"][0]["id"].get<std::string>();
      Require(list["configurations"][0]["state"]=="running","Codex did not leave managed service running");
      Require(manager.Request({{"action","force_stop"},{"project_id",aicli::text::Utf8Text(fresh.id)},{"config_id",live_id}}).value("ok",false),"stop live fixture service");
      tools.Stop();manager.Shutdown();store.Close();
      std::cout<<"Real Codex created and started a managed Node service from an ordinary startup request\n";return 0;
    }
    if(argc==2&&std::wstring_view(argv[1])==L"--codex-auto-only"){
      Require(request("force_stop",id).value("ok",false),"cleanup initial service");
      const auto command=aicli::services::WithCodexTools(L"codex --yolo --no-alt-screen resume --last",p.id,helper);
      Require(command.find(L"developer_instructions=")!=std::wstring::npos&&command.find(L"service_ensure")!=std::wstring::npos,"default Codex service policy missing");
      Require(aicli::services::WithCodexTools(command,p.id,helper)==command,"policy duplicated");
      Require(aicli::services::WithCodexTools(L"echo codex",p.id,helper)==L"echo codex","policy injected in non-Codex command");
      auto auto_config=Json{{"name","automatic"},{"command","Write-Output AUTO_SERVICE; while($true){Start-Sleep -Milliseconds 100}"},{"environment",{{"AICLI_FIXTURE","preserve"}}}};
      auto ensure=Json{{"action","ensure"},{"project_id",aicli::text::Utf8Text(p.id)},{"configuration",auto_config}};
      const auto first=manager.Request(ensure);Require(first.value("ok",false)&&first.value("configuration_created",false),"automatic configuration not created");
      const auto auto_id=first["config_id"].get<std::string>();
      const auto generation=request("logs",auto_id).value("generation",std::string{});
      std::vector<std::future<Json>> callers;for(int i=0;i<4;++i)callers.push_back(std::async(std::launch::async,[&]{return manager.Request(ensure);}));
      for(auto &call:callers){const auto result=call.get();Require(result.value("ok",false)&&!result.value("configuration_created",true)&&result["config_id"]==auto_id,"parallel ensure duplicated service");}
      Require(request("logs",auto_id).value("generation",std::string{})==generation,"ensure restarted existing service");
      auto changed=ensure;changed["configuration"]["command"]="echo replacement";
      Require(manager.Request(changed)["config_id"]==auto_id,"same service overwritten");
      auto persisted=store.GetSetting(L"service_configs."+p.id);
      Require(persisted.find(L"AUTO_SERVICE")!=std::wstring::npos&&persisted.find(L"replacement")==std::wstring::npos&&persisted.find(L"preserve")!=std::wstring::npos,"saved user configuration changed");
      aicli::services::LocalTools tools;Require(tools.Start(manager,[]{}),"MCP test server");
      const Json rpc{{"jsonrpc","2.0"},{"id",3},{"method","tools/call"},{"params",{{"name","service_ensure"},{"arguments",{{"config_id",auto_id}}}}}};
      std::istringstream input(Json{{"id",1},{"method","initialize"}}.dump()+"\n"+Json{{"id",2},{"method","tools/list"}}.dump()+"\n"+rpc.dump()+"\n");
      std::ostringstream output;auto old_in=std::cin.rdbuf(input.rdbuf());auto old_out=std::cout.rdbuf(output.rdbuf());
      aicli::services::RunMcp(p.id);std::cin.rdbuf(old_in);std::cout.rdbuf(old_out);
      std::istringstream replies(output.str());std::string line;std::getline(replies,line);auto init=Json::parse(line);
      Require(init["result"]["instructions"].get<std::string>().find("without waiting")!=std::string::npos,"MCP policy absent");
      std::getline(replies,line);auto list=Json::parse(line);bool tool_found=false;for(const auto &tool:list["result"]["tools"])tool_found|=tool["name"]=="service_ensure";Require(tool_found,"ensure tool absent");
      std::getline(replies,line);auto reply=Json::parse(line);Require(!reply["result"].value("isError",true),"MCP ensure failed");
      Require(request("force_stop",auto_id).value("ok",false),"stop automatic service");
      tools.Stop();manager.Shutdown();store.Close();std::error_code ignored;std::filesystem::remove_all(root,ignored);
      std::cout<<"Default Codex policy, resume injection, MCP ensure, automatic persistence and concurrent reuse passed\n";return 0;
    }
    if(argc==2&&std::wstring_view(argv[1])==L"--state-only"){
      using aicli::ui::ServiceStateIcon;using aicli::ui::ServiceIconForState;
      Require(ServiceIconForState("stopped",false,false)==ServiceStateIcon::Start,"stopped icon");
      Require(ServiceIconForState("failed",false,false)==ServiceStateIcon::Start,"crash icon");
      Require(ServiceIconForState("starting",false,false)==ServiceStateIcon::Loading,"startup spinner");
      Require(ServiceIconForState("stopped",false,true)==ServiceStateIcon::Loading,"restart gap lost spinner");
      Require(ServiceIconForState("running",false,false)==ServiceStateIcon::Restart,"running restart icon");
      Require(ServiceIconForState("stopped",true,false)==ServiceStateIcon::Loading,"click feedback");
      Require(!aicli::services::StartupLogReady("spring","Starting Demo... Tomcat initialized"),"premature spring readiness");
      Require(aicli::services::StartupLogReady("web","VITE ready in 500ms Local: https://localhost:3000/"),"vite readiness");
      Require(aicli::services::StartupLogReady("web","\x1b[1mLocal\x1b[22m: https://localhost:3000/"),"colored vite readiness");
      Require(request("force_stop",id).value("ok",false),"cleanup state fixture");
      auto saved_state=manager.Request({{"action","save"},{"project_id",aicli::text::Utf8Text(p.id)},
        {"configuration",{{"name","delayed startup"},{"command","$mode='spring-boot:run'; Start-Sleep -Seconds 2; Write-Output 'Started Demo in 2.0 seconds'; Start-Sleep -Seconds 2; exit 7"}}}});
      Require(saved_state.value("ok",false),"save delayed startup");
      auto state_id=saved_state["configuration"]["id"].get<std::string>();
      auto started=request("start",state_id);
      Require(started["service"]["state"]=="starting","process creation falsely marked ready");
      until([&]{return request("logs",state_id).value("log",std::string{}).find("Started Demo")!=std::string::npos;},"startup log not emitted");
      until([&]{return request("status",state_id)["service"]["state"]=="running";},"ready event not observed");
      until([&]{return request("status",state_id)["service"]["state"]=="failed";},"unexpected service exit not observed");
      Require(request("status",state_id)["service"]["exit_code"]==7,"exit reason lost");
      manager.Shutdown();store.Close();std::error_code ignored;std::filesystem::remove_all(root,ignored);
      std::cout<<"Startup stays loading until ready log; live exit detected; start/loading/restart icons follow actual state\n";return 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--stop-only") {
      auto force_initial=request("force_stop",id);
      if(!force_initial.value("ok",false))std::cerr<<force_initial.dump()<<'\n';
      Require(force_initial.value("ok",false),"force stop initial service");
      const auto batch = root/L"wait-confirm.cmd";
      {std::ofstream file(batch);file<<"@echo off\necho BATCH_READY\n:loop\nping -n 2 127.0.0.1 >nul\ngoto loop\n";}
      const auto saved_batch=manager.Request({{"action","save"},{"project_id",aicli::text::Utf8Text(p.id)},
          {"configuration",{{"name","batch"},{"command",aicli::text::Utf8Text(L"& '"+batch.wstring()+L"'")}}}});
      Require(saved_batch.value("ok",false),"save confirmation batch");
      const auto batch_id=saved_batch["configuration"]["id"].get<std::string>();
      Require(request("start",batch_id).value("ok",false),"start confirmation batch");
      until([&]{return request("logs",batch_id).value("log",std::string{}).find("BATCH_READY")!=std::string::npos;},"batch not ready");
      const auto stopped_at=GetTickCount64();
      Require(request("stop",batch_id).value("ok",false),"send graceful stop");
      until([&]{return request("status",batch_id)["service"]["state"]=="stopped";},"batch Y confirmation failed");
      Require(GetTickCount64()-stopped_at<6000&&!request("status",batch_id)["service"].value("forced_stop",false),"batch needed timeout fallback");
      Require(request("start",batch_id).value("ok",false),"restart batch for test");
      until([&]{return request("logs",batch_id).value("log",std::string{}).find("BATCH_READY")!=std::string::npos;},"batch not ready for restart");
      const auto generation=request("logs",batch_id).value("generation",std::string{});
      const auto restart_at=GetTickCount64();
      auto restarting=request("restart",batch_id);
      Require(restarting.value("ok",false)&&GetTickCount64()-restart_at<1500,"restart blocks request thread");
      until([&]{return request("logs",batch_id).value("generation",std::string{})!=generation;},"monitored restart did not start again");
      Require(request("force_stop",batch_id).value("ok",false),"force stop batch process tree");
      Require(request("status",batch_id)["service"]["state"]=="stopped","force stop returned before tree stopped");
      manager.Shutdown();store.Close();std::error_code ignored;std::filesystem::remove_all(root,ignored);
      std::cout<<"CMD Y confirmation stops gracefully; monitored restart and force stop process tree passed\n";return 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--actions-only") {
      HWND owner = CreateWindowW(L"STATIC",L"actions",WS_OVERLAPPEDWINDOW,-30000,-30000,900,700,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
      HWND sentinel = CreateWindowW(L"STATIC",L"unrelated",WS_POPUP,-22000,-22000,120,80,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
      ShowWindow(sentinel,SW_SHOWNOACTIVATE);UpdateWindow(sentinel);ValidateRect(sentinel,nullptr);
      {
        aicli::ui::ServiceToolbar bar(manager,[]{return aicli::ui::MakeThemePalette(false);});
        auto toolbar=bar.Attach(owner);MoveWindow(toolbar,0,0,300,32,FALSE);bar.SetProject(&p);bar.EnableOutput([]{});
        bar.ShowPanel();auto panel=OwnPanel();
        Require(panel&&!GetDlgItem(panel,25),"actual footer configuration panel missing");
        Require(!GetUpdateRect(sentinel,nullptr,FALSE),"open configuration repainted desktop");
        SendMessageW(panel,WM_COMMAND,24,0);
        Require(!GetUpdateRect(sentinel,nullptr,FALSE),"configuration layout repainted desktop");
        until([&]{return WindowText(GetDlgItem(panel,11))==L"backend";},"configuration not loaded");
        const auto generation=request("logs",id).value("generation",std::string{});
        const int cell=MulDiv(30,GetDpiForWindow(toolbar),96);
        SendMessageW(toolbar,WM_LBUTTONUP,0,MAKELPARAM(300-3*cell+cell/2,15));
        until([&]{return request("logs",id).value("generation",std::string{})!=generation;},"start button failed to restart");
        Require(request("stop",id).value("ok",false),"stop restarted service");
        until([&]{return request("status",id)["service"]["state"]=="stopped";},"restarted service failed to stop");
        Require(request("start",id).value("ok",false),"start for footer close");
        bar.Refresh();
        auto footer=FindWindowExW(owner,nullptr,L"AiCliServiceOutputPanel",L"运行");
        bar.LayoutOutput(RECT{286,40,900,670},RECT{286,670,610,700});
        until([&]{return bar.ShowingOutput();},"service output missing before close");
        const int dpi=GetDpiForWindow(footer);
        for(int x=MulDiv(48,dpi,96);x<MulDiv(200,dpi,96);++x)SendMessageW(footer,WM_LBUTTONUP,0,MAKELPARAM(x,MulDiv(15,dpi,96)));
        until([&]{return request("status",id)["service"]["state"]=="stopped"&&!bar.ShowingOutput();},"footer close did not terminate service and close tab");
      }
      DestroyWindow(sentinel);DestroyWindow(owner);manager.Shutdown();store.Close();
      std::error_code ignored;std::filesystem::remove_all(root,ignored);
      std::cout<<"Configuration open/layout leaves desktop unchanged; start button restarts running service and stop succeeds\n";return 0;
    }
    until(
        [&] {
          return request("logs")
                     .value("log", std::string{})
                     .find("SERVICE_READY") != std::string::npos;
        },
        "service output not captured");
    until(
        [&] {
          return request("logs")
                     .value("log", std::string{})
                     .find("ENV_PRESERVED") != std::string::npos;
        },
        "service environment not inherited");
    Require(!request("status")["service"].contains("environment"),
            "status exposed environment values");
    Require(request("delete").value("ok", false) == false,
            "cannot delete live config");
    aicli::services::LocalTools tools;
    Require(tools.Start(manager, [] {}), "start user-only tools endpoint");
    Require(
        aicli::services::CallLocal(
            {{"action", "status"}, {"project_id", aicli::text::Utf8Text(p.id)}})
            .value("ok", false),
        "local tools request/reply");
    std::vector<std::future<Json>> clients;
    for (int i = 0; i < 4; ++i)
      clients.push_back(std::async(std::launch::async, [&] {
        return aicli::services::CallLocal(
            {{"action", "status"},
             {"project_id", aicli::text::Utf8Text(p.id)}});
      }));
    for (auto &client : clients)
      Require(client.get().value("ok", false),
              "concurrent local request failed");
    std::istringstream mcp_input(
        Json{{"jsonrpc", "2.0"},
             {"id", 1},
             {"method", "tools/call"},
             {"params",
              {{"name", "service_status"}, {"arguments", Json::object()}}}}
            .dump() +
        "\n");
    std::ostringstream mcp_output;
    auto old_in = std::cin.rdbuf(mcp_input.rdbuf());
    auto old_out = std::cout.rdbuf(mcp_output.rdbuf());
    aicli::services::RunMcp(p.id);
    std::cin.rdbuf(old_in);
    std::cout.rdbuf(old_out);
    auto mcp_reply = Json::parse(mcp_output.str());
    Require(!mcp_reply["result"].value("isError", true),
            "MCP tools/call failed");
    Require(Json::parse(mcp_reply["result"]["content"][0]["text"]
                            .get<std::string>())["service"]["state"] ==
                "running",
            "MCP and native manager disagree");
    auto mcpcommand = aicli::services::WithCodexTools(
        L"codex --yolo resume --last", p.id, helper);
    Require(mcpcommand.find(L"mcp_servers.aicli_services") !=
                std::wstring::npos,
            "Codex tools injection");
    Require(aicli::services::WithCodexTools(mcpcommand, p.id, helper) ==
                mcpcommand,
            "duplicate tools injection");
    auto quoted = aicli::services::WithCodexTools(
        LR"(& 'C:\Program Files\codex.cmd' resume --last)", p.id, helper);
    Require(quoted.find(L"codex.cmd' -c ") != std::wstring::npos,
            "quoted executable injection");
    Require(aicli::services::WithCodexTools(L"echo codex", p.id, helper) ==
                L"echo codex",
            "injected into non-Codex command");
    auto claude = aicli::services::WithAiTools(
        L"claude --dangerously-skip-permissions --continue", L"Claude", p.id,
        helper);
    Require(claude.find(L"--mcp-config") != std::wstring::npos &&
                claude.find(L"aicli_services") != std::wstring::npos,
            "Claude tools injection");
    Require(aicli::services::WithAiTools(claude, L"Claude", p.id, helper) ==
                claude,
            "duplicate Claude injection");
    HWND owner = CreateWindowW(L"STATIC", L"test", WS_OVERLAPPEDWINDOW, -30000,
                               -30000, 900, 700, nullptr, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    {
      aicli::ui::ServiceToolbar bar(
          manager, [] { return aicli::ui::MakeThemePalette(false); });
      auto h = bar.Attach(owner);
      bar.SetProject(&p);
      MoveWindow(h, 0, 0, 300, 32, TRUE);
      bar.ShowPanel();
      until(
          [&] { return OwnPanel() != nullptr; },
          "panel not opened");
      auto panel = OwnPanel();
      until([&] { return WindowText(GetDlgItem(panel, 11)) == L"backend"; },
            "panel did not load selected config");
      Require(WindowText(GetDlgItem(panel, 15)).find(L"ENV_PRESERVED") !=
                  std::wstring::npos,
              "editor lost environment");
      wchar_t destination[32768]{};
      if (GetEnvironmentVariableW(L"AICLI_SERVICE_SCREENSHOT", destination,
                                  32768))
        Capture(panel, destination);
      // An AI-created config appears without replacing an unsaved form.
      SendMessageW(GetDlgItem(panel, 11), EM_SETSEL, 0, -1);
      SendMessageW(GetDlgItem(panel, 11), EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"unsaved backend"));
      Require((GetWindowLongPtrW(panel, GWL_EXSTYLE) & WS_EX_COMPOSITED) != 0,
              "panel no longer paints child controls together");
      auto default_button = GetDlgItem(panel, 16);
      auto default_text = WindowText(default_button);
      const auto resources = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
      for (int change = 0; change < 60; ++change) {
        SendMessageW(GetDlgItem(panel, 25), BM_CLICK, 0, 0);
        Require(!IsWindowVisible(default_button) && IsWindowVisible(GetDlgItem(panel, 22)),
                "log tab left default button visible");
        SendMessageW(GetDlgItem(panel, 24), BM_CLICK, 0, 0);
        Require(IsWindowVisible(default_button) && !IsWindowVisible(GetDlgItem(panel, 22)),
                "config tab did not restore controls");
        Require(WindowText(default_button) == default_text &&
                    WindowText(GetDlgItem(panel, 11)) == L"unsaved backend",
                "tab switch changed draft or default setting");
        RedrawWindow(panel, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
      }
      Require(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) <= resources + 4,
              "tab switches leaked drawing resources");
      auto default_dc = GetDC(default_button);
      Require(SendMessageW(default_button, WM_ERASEBKGND, reinterpret_cast<WPARAM>(default_dc), 0) == 1,
              "default button uses separate system erase");
      ReleaseDC(default_button, default_dc);
      SendMessageW(panel, WM_COMMAND, 20, 0);
      Require(WindowText(GetDlgItem(panel, 23)) == L"请先保存配置", "start ignored unsaved changes");
      auto second =
          manager.Request({{"action", "save"},
                           {"project_id", aicli::text::Utf8Text(p.id)},
                           {"configuration",
                            {{"name", "second"}, {"command", "echo second"}}}});
      Require(second.value("ok", false), "save second configuration");
      bar.Refresh();
      until(
          [&] {
            return SendMessageW(GetDlgItem(panel, 10), LB_GETCOUNT, 0, 0) == 2;
          },
          "config choices stale after AI save");
      Require(WindowText(GetDlgItem(panel, 11)) == L"unsaved backend",
              "poll overwrote unsaved editor");
      // Use native mouse messages: manually sending LBN_SELCHANGE skips the
      // listbox's focus/selection ordering while a click is in progress.
      auto choices = GetDlgItem(panel, 10);
      const int row_height = static_cast<int>(SendMessageW(choices, LB_GETITEMHEIGHT, 0, 0));
      for (int click = 0; click < 80; ++click) {
        const int index = (click + 1) % 2;
        SetFocus(GetDlgItem(panel, 11));
        bar.Refresh();
        auto point = MAKELPARAM(30, row_height * index + row_height / 2);
        SendMessageW(choices, WM_LBUTTONDOWN, MK_LBUTTON, point);
        const auto held = GetTickCount64() + 40;
        until([&] { return GetTickCount64() >= held; }, "mouse down settle");
        SendMessageW(choices, WM_LBUTTONUP, 0, point);
        const auto expected = index ? L"second" : L"backend";
        Require(SendMessageW(choices, LB_GETCURSEL, 0, 0) == index, "native click reverted selected row");
        Require(WindowText(GetDlgItem(panel, 11)) == expected, "native click reverted configuration form");
        const auto settle = GetTickCount64() + 25;
        until([&] { return GetTickCount64() >= settle; }, "click settle");
        Require(SendMessageW(choices, LB_GETCURSEL, 0, 0) == index, "poll reverted clicked row");
        Require(WindowText(GetDlgItem(panel, 11)) == expected, "poll reverted clicked configuration");
      }
      SendMessageW(GetDlgItem(panel, 11), EM_SETSEL, 0, -1);
      SendMessageW(GetDlgItem(panel, 11), EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"unsaved backend"));
      // Stop from the panel, edit/save through actual native controls.
      SendMessageW(panel, WM_COMMAND, 21, 0);
      until([&] { return request("status")["service"]["state"] == "stopped"; },
            "native panel stop failed");
      SendMessageW(panel, WM_COMMAND, 17, 0);
      until(
          [&] {
            return request("list")["configurations"][0]["name"] ==
                   "unsaved backend";
          },
          "native panel save failed");
      SendMessageW(GetDlgItem(panel, 10), LB_SETCURSEL, 1, 0);
      SendMessageW(panel, WM_COMMAND, MAKEWPARAM(10, LBN_SELCHANGE), 0);
      Require(WindowText(GetDlgItem(panel, 22)).empty(), "config switch retained old service logs");
      SendMessageW(GetDlgItem(panel, 10), LB_SETCURSEL, 0, 0);
      SendMessageW(panel, WM_COMMAND, MAKEWPARAM(10, LBN_SELCHANGE), 0);
      Require(WindowText(GetDlgItem(panel, 15)).find(L"ENV_PRESERVED") !=
                  std::wstring::npos,
              "switching configs erased environment");
      SendMessageW(panel, WM_COMMAND, 18, 0);
      SetWindowTextW(GetDlgItem(panel, 11), L"third");
      SetWindowTextW(GetDlgItem(panel, 12), L"echo third");
      bar.Refresh();
      const auto draft_time = GetTickCount64();
      until([&] { return GetTickCount64() - draft_time > 1000; },
            "draft poll failed");
      Require(WindowText(GetDlgItem(panel, 11)) == L"third",
              "poll discarded new draft");
      SendMessageW(panel, WM_COMMAND, 17, 0);
      until([&] { return request("list")["configurations"].size() == 3; },
            "new draft overwrote existing configuration");
      auto list = manager.Request({{"action", "list"},
                                   {"project_id", aicli::text::Utf8Text(p.id)},
                                   {"include_environment", true}});
      Require(list["configurations"][0]["environment"]["AICLI_SERVICE_TEST"] ==
                  "ENV_PRESERVED",
              "native save erased environment");
      bar.EnableOutput([]{});
      bar.LayoutOutput(RECT{286,40,900,670},RECT{286,670,610,700});
      SendMessageW(GetDlgItem(panel,10),LB_SETCURSEL,0,0);
      SendMessageW(panel,WM_COMMAND,MAKEWPARAM(10,LBN_SELCHANGE),0);
      SendMessageW(panel,WM_COMMAND,20,0);
      auto output = FindWindowExW(owner,nullptr,L"AiCliServiceOutputPanel",nullptr);
      Require(output!=nullptr,"toolbar did not attach docked output");
      until([&]{return WindowText(GetDlgItem(FindWindowExW(owner,nullptr,L"AiCliServiceOutputPanel",L"服务输出"),101)).find(L"ENV_PRESERVED")!=std::wstring::npos;},"start did not stream output to docked panel");
      const auto first_run = request("logs",id).value("generation", std::string{});
      const int toolbar_cell = MulDiv(30, GetDpiForWindow(h), 96);
      SendMessageW(h,WM_LBUTTONUP,0,MAKELPARAM(300-3*toolbar_cell+toolbar_cell/2,15));
      until([&]{return request("logs",id).value("generation",std::string{})!=first_run;},"toolbar start did not restart running service");
      SendMessageW(panel,WM_COMMAND,21,0);
      until([&]{return request("status")["service"]["state"]=="stopped";},"dock output stop failed");
      Require(!IsWindowVisible(GetDlgItem(panel,25)),"unnecessary view output button remains visible");
      // Recreate the actual footer-enabled panel, where LogTab has no HWND.
      // Opening/layout must never invalidate an unrelated desktop window.
      SendMessageW(panel, WM_CLOSE, 0, 0);
      auto sentinel = CreateWindowW(L"STATIC", L"unrelated window", WS_POPUP,
          -22000,-22000,120,80,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
      ShowWindow(sentinel, SW_SHOWNOACTIVATE);
      UpdateWindow(sentinel); ValidateRect(sentinel, nullptr);
      bar.ShowPanel(); panel = OwnPanel();
      Require(panel && !GetDlgItem(panel,25),"footer panel unexpectedly has log button");
      Require(!GetUpdateRect(sentinel,nullptr,FALSE),"opening config invalidated unrelated window");
      for(int switch_page=0;switch_page<40;++switch_page){
        ValidateRect(sentinel,nullptr);
        SendMessageW(panel,WM_COMMAND,24,0);
        Require(!GetUpdateRect(sentinel,nullptr,FALSE),"config layout invalidated desktop");
      }
      DestroyWindow(sentinel);
    }
    DestroyWindow(owner);
    Require(request("stop").value("ok", false), "stop service");
    until([&] { return request("status")["service"]["state"] == "stopped"; },
          "service descendants not stopped");
    Require(request("restart").value("ok", false), "restart service");
    Require(request("stop").value("ok", false), "stop restarted service");
    until([&] { return request("status")["service"]["state"] == "stopped"; },
          "restarted service not stopped");
    auto fail = manager.Request(
        {{"action", "save"},
         {"project_id", aicli::text::Utf8Text(p.id)},
         {"configuration", {{"name", "failure"}, {"command", "exit 7"}}}});
    auto failedid = fail["configuration"]["id"].get<std::string>();
    Require(request("start", failedid).value("ok", false),
            "launch failing command");
    until(
        [&] {
          return request("status", failedid)["service"]["state"] == "failed";
        },
        "nonzero exit not reported");
    Require(manager.Request({{"action", "save"},
                             {"project_id", aicli::text::Utf8Text(p.id)},
                             {"configuration",
                              {{"name", "bad"},
                               {"command", "echo x"},
                               {"health_url", "https://example.com"}}}})
                    .value("ok", false) == false,
            "reject remote readiness probe");
    // Use a real loopback server; stop must free its port, an outside listener
    // must survive.
    WSADATA network{};
    WSAStartup(MAKEWORD(2, 2), &network);
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Require(bind(listener, reinterpret_cast<sockaddr *>(&address),
                 sizeof(address)) == 0,
            "reserve test port");
    int length = sizeof(address);
    getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length);
    const auto port = ntohs(address.sin_port);
    const std::string command =
        "$l=[Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback," +
        std::to_string(port) +
        R"ps(); $l.Start(); while($true){$c=$l.AcceptTcpClient(); $s=$c.GetStream(); $b=[Text.Encoding]::ASCII.GetBytes("HTTP/1.1 200 OK`r`nContent-Length: 2`r`nConnection: close`r`n`r`nOK"); $s.Write($b,0,$b.Length); $c.Close()})ps";
    auto http = manager.Request(
        {{"action", "save"},
         {"project_id", aicli::text::Utf8Text(p.id)},
         {"configuration",
          {{"name", "http"},
           {"command", command},
           {"health_url", "http://127.0.0.1:" + std::to_string(port)}}}});
    Require(http.value("ok", false), "save health configuration");
    const auto httpid = http["configuration"]["id"].get<std::string>();
    Require(listen(listener, SOMAXCONN) == 0, "external port listener");
    Require(!request("start", httpid).value("ok", false),
            "started over external listener");
    Require(listen(listener, SOMAXCONN) == 0, "external listener was killed");
    closesocket(listener);
    Require(request("start", httpid).value("ok", false), "start HTTP service");
    until(
        [&] {
          return request("status", httpid)["service"]["state"] == "running";
        },
        "health readiness failed");
    auto restarted_http = request("restart", httpid);
    Require(restarted_http.value("ok", false), restarted_http.dump().c_str());
    until(
        [&] {
          return request("status", httpid)["service"]["state"] == "running";
        },
        "health readiness after restart failed");
    Require(request("stop", httpid).value("ok", false), "stop HTTP service");
    until(
        [&] {
          return request("status", httpid)["service"]["state"] == "stopped";
        },
        "HTTP service did not stop");
    until(
        [&] {
          SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
          const int connected = connect(
              probe, reinterpret_cast<sockaddr *>(&address), sizeof(address));
          closesocket(probe);
          return connected == SOCKET_ERROR;
        },
        "owned descendants still listen on port");
    WSACleanup();
    tools.Stop();
    manager.Shutdown();
    Require(store.LoadProjects().size() == 1,
            "service persistence changed projects");
    store.Close();
    SetCurrentDirectoryW(std::filesystem::temp_directory_path().c_str());
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << "Service configs, owned process lifecycle, logs, failures, "
                 "local tools and native panel passed\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << "\nEvidence: " << root << std::endl;
    return 1;
  }
}
