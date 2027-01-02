#include "services/codex_shell_integration.h"
#include "core/text_utils.h"
#include <nlohmann/json.hpp>

namespace aicli::services {
namespace {
std::wstring Literal(std::wstring value) {
    size_t pos{};
    while ((pos = value.find(L'\'', pos)) != std::wstring::npos) {
        value.insert(pos, L"'"); pos += 2;
    }
    return L"'" + value + L"'";
}
}
std::wstring CodexShellBootstrap(std::wstring_view project,
                                 const std::filesystem::path &helper) {
    if (project.empty() || helper.empty()) return {};
    auto toml = [](const std::wstring &value) {
        if (value.find(L'\'') == std::wstring::npos) return L"'" + value + L"'";
        return text::WideText(nlohmann::json(text::Utf8Text(value)).dump());
    };
    const auto config = L"mcp_servers.aicli_services={command=" +
        toml(helper.wstring()) + L",args=['--mcp','--project'," +
        toml(std::wstring(project)) + L"],tool_timeout_sec=30}";
    auto result = std::wstring(LR"PS(
function global:codex {
    $aicliArguments = @($args)
    $aicliProgram = Get-Command codex -CommandType Application,ExternalScript -ErrorAction SilentlyContinue | Select-Object -First 1
    if (!$aicliProgram) {
        Write-Error '未找到 Codex，请先安装并确认它在 PATH 中。'
        $global:LASTEXITCODE = 127
        return
    }
    # npm's PowerShell/.cmd shims add another argument-marshalling layer.
    # Prefer the native binary from that same installation when available.
    $aicliExecutable = $aicliProgram.Source
    if ([IO.Path]::GetExtension($aicliExecutable) -in @('.ps1','.cmd')) {
        $aicliBase = Split-Path -LiteralPath $aicliExecutable
        $aicliArchitecture = if ([Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString() -eq 'Arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
        $aicliPackage = if ($aicliArchitecture -eq 'aarch64-pc-windows-msvc') { 'codex-win32-arm64' } else { 'codex-win32-x64' }
        foreach ($aicliRelative in @(
            ('node_modules/@openai/codex/node_modules/@openai/'+$aicliPackage+'/vendor/'+$aicliArchitecture+'/bin/codex.exe'),
            ('node_modules/@openai/codex/vendor/'+$aicliArchitecture+'/codex/codex.exe'))) {
            $aicliNative = Join-Path $aicliBase $aicliRelative
            if (Test-Path -LiteralPath $aicliNative -PathType Leaf) { $aicliExecutable = $aicliNative; break }
        }
    }
    # This variable is local to the wrapper, including when a user's profile
    # selected Legacy mode. Windows PowerShell 5.1 needs explicit quote escaping.
    if ($PSVersionTable.PSVersion.Major -ge 7) { $PSNativeCommandArgumentPassing = 'Standard' }
    # Resolve configuration with Codex itself: preserve TOML tables, profiles,
    # project/user configuration, disabled servers and same-name overrides.
    $aicliProbe = @()
    for ($aicliIndex = 0; $aicliIndex -lt $aicliArguments.Count; ++$aicliIndex) {
        $aicliArg = [string]$aicliArguments[$aicliIndex]
        if ($aicliArg -eq '--') { break }
        if ($aicliArg -in @('-c','--config','-C','--cd','-p','--profile','--enable','--disable')) {
            $aicliProbe += $aicliArg
            if ($aicliIndex + 1 -lt $aicliArguments.Count) { $aicliProbe += $aicliArguments[++$aicliIndex] }
        } elseif ($aicliArg -match '^(--(config|cd|profile|enable|disable)=|-c.+|-C.+|-p.+)') {
            $aicliProbe += $aicliArg
        }
    }
    $aicliProbe += @('mcp', 'list', '--json')
    if ($PSVersionTable.PSVersion.Major -lt 7) { $aicliProbe = @($aicliProbe | ForEach-Object { ([string]$_).Replace('"','\"') }) }
    $aicliSavedExit = $global:LASTEXITCODE
    $aicliProbeText = & $aicliExecutable @aicliProbe 2>$null
    $aicliProbeExit = $global:LASTEXITCODE
    $global:LASTEXITCODE = $aicliSavedExit
    if ($aicliProbeExit -ne 0) {
        # Let Codex report the original configuration/argument error normally.
        if ($PSVersionTable.PSVersion.Major -lt 7) { $aicliArguments = @($aicliArguments | ForEach-Object { ([string]$_).Replace('"','\"') }) }
        if ($MyInvocation.ExpectingInput) { $input | & $aicliExecutable @aicliArguments }
        else { & $aicliExecutable @aicliArguments }
        return
    }
    try { $aicliServers = ConvertFrom-Json -InputObject ($aicliProbeText -join [Environment]::NewLine) -ErrorAction Stop }
    catch {
        Write-Error '无法读取 Codex MCP 配置，本次未启动；请检查 Codex 版本。'
        $global:LASTEXITCODE = 1
        return
    }
    $aicliForward = @($aicliArguments)
    if (!(@($aicliServers) | Where-Object { $_.name -eq 'aicli_services' })) {
        # Global options must precede the literal argument delimiter. Place the
        # new leaf after user overrides so a whole mcp_servers table keeps both.
        $aicliDelimiter = [Array]::IndexOf($aicliArguments, '--')
        if ($aicliDelimiter -lt 0) { $aicliDelimiter = $aicliArguments.Count }
        $aicliForward = @()
        for ($aicliIndex = 0; $aicliIndex -lt $aicliDelimiter; ++$aicliIndex) { $aicliForward += $aicliArguments[$aicliIndex] }
        $aicliForward += @('-c', )PS");
    result += Literal(config);
    result += LR"PS()
        for ($aicliIndex = $aicliDelimiter; $aicliIndex -lt $aicliArguments.Count; ++$aicliIndex) { $aicliForward += $aicliArguments[$aicliIndex] }
    }
    # Keep user animation options authoritative, including overrides in a table.
    if ($PSVersionTable.PSVersion.Major -lt 7) { $aicliForward = @($aicliForward | ForEach-Object { ([string]$_).Replace('"','\"') }) }
    if ($MyInvocation.ExpectingInput) { $input | & $aicliExecutable -c tui.animations=true @aicliForward }
    else { & $aicliExecutable -c tui.animations=true @aicliForward }
}
)PS";
    return result;
}
}
