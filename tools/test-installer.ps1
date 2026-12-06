$ErrorActionPreference = 'Stop'

# 安装器会写入当前用户的安装记录，只在一次性的 CI Windows 环境验证。
if ($env:GITHUB_ACTIONS -ne 'true' -or $env:RUNNER_ENVIRONMENT -ne 'github-hosted' -or !$env:RUNNER_TEMP) {
    throw '请在 GitHub 托管的 Windows runner 上运行安装验收。'
}

$packages = @(Get-ChildItem -LiteralPath installer -Filter 'Hotaru-*-setup.exe' -File)
if ($packages.Count -ne 1 -or $packages[0].Name -notmatch '^Hotaru-(.+)-setup\.exe$') {
    throw '无法确定当前构建的安装包。'
}
$version = $Matches[1]
$package = $packages[0].FullName
$fixture = Join-Path $env:RUNNER_TEMP 'hotaru-installer-smoke'
$target = Join-Path $fixture 'app'
$env:LTOOL_DATA_DIR = Join-Path $fixture 'data'
New-Item -ItemType Directory -Path $fixture, $env:LTOOL_DATA_DIR | Out-Null

function Invoke-Setup([string]$File, [string]$Log, [switch]$Uninstall) {
    $logPath = Join-Path $fixture "$Log.log"
    $arguments = @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', "/LOG=`"$logPath`"")
    if (!$Uninstall) {
        $arguments += @('/SP-', '/NOCLOSEAPPLICATIONS', '/NORESTARTAPPLICATIONS', '/TASKS=""', "/DIR=`"$target`"")
    }
    $process = Start-Process -FilePath $File -ArgumentList $arguments -WindowStyle Hidden -PassThru
    if (!$process.WaitForExit(90000) -or $process.ExitCode -ne 0) {
        if (!$process.HasExited) { $process.Kill() }
        if (Test-Path -LiteralPath $logPath) { Get-Content -LiteralPath $logPath -Tail 50 }
        throw "安装器步骤失败：$Log"
    }
}

function Test-InstalledVersion([string]$Expected) {
    $app = Join-Path $target 'Hotaru.exe'
    $stdout = Join-Path $fixture 'channel.stdout'
    $stderr = Join-Path $fixture 'channel.stderr'
    $process = Start-Process -FilePath $app -ArgumentList '--hotaru-channel-info' -WorkingDirectory $target `
        -WindowStyle Hidden -RedirectStandardOutput $stdout -RedirectStandardError $stderr -PassThru
    if (!$process.WaitForExit(15000)) {
        $process.Kill()
        throw '安装后的程序启动超时。'
    }
    $output = ([string](Get-Content -LiteralPath $stdout -Raw)).Trim()
    if ($process.ExitCode -ne 0 -or $output -ne "Hotaru $Expected") {
        $errorOutput = ([string](Get-Content -LiteralPath $stderr -Raw)).Trim()
        throw "安装后程序版本不符或无法启动。退出码 $($process.ExitCode)，输出 $output，错误 $errorOutput"
    }
}

Invoke-Setup $package 'fresh'
Test-InstalledVersion $version
foreach ($file in 'msvcp140.dll', 'msvcp140_1.dll', 'vcruntime140.dll', 'vcruntime140_1.dll') {
    if (!(Test-Path -LiteralPath (Join-Path $target $file) -PathType Leaf)) {
        throw "安装目录缺少运行库：$file"
    }
}
Write-Output "PASS $version 首次安装、启动和运行库"

$upgradeFixtures = @{
    '1.1.1' = @{ Version = '1.1.0'; Hash = '726AA64E7948E879ADF3F52579FE5C1819121EA91DA2181D8936F58E925A0CB1' }
    '1.1.2' = @{ Version = '1.1.1'; Hash = '59ACAE33BD0A2D3958CD3BA9B4E93C06C470F5CF7B68CC880D69A1C15FBBFAA4' }
    '1.1.3' = @{ Version = '1.1.2'; Hash = '91C33081BE850891DE3AD29275EDA57037DC59199EEB03132459F8EA76B06440' }
}
$previousRelease = $upgradeFixtures[$version]
if ($previousRelease) {
    Invoke-Setup (Join-Path $target 'unins000.exe') 'uninstall-fresh' -Uninstall
    $previousVersion = $previousRelease.Version
    $previousName = "Hotaru-$previousVersion-setup.exe"
    $previous = Join-Path $fixture $previousName
    Invoke-WebRequest -Uri "https://github.com/EienSakura/hotaru-launcher/releases/download/v$previousVersion/$previousName" `
        -OutFile $previous -TimeoutSec 60 -MaximumRetryCount 2
    $previousHash = (Get-FileHash -LiteralPath $previous).Hash
    if ($previousHash -ne $previousRelease.Hash) {
        throw "用于升级验收的 $previousVersion 安装包摘要不符：$previousHash"
    }
    Invoke-Setup $previous 'previous'
    Test-InstalledVersion $previousVersion
    $config = Join-Path $env:LTOOL_DATA_DIR 'hotaru/config.json'
    $installedPlugin = Join-Path $target 'ltool-plugins/fixture.disabled'
    New-Item -ItemType Directory -Path (Split-Path $config) -Force | Out-Null
    Set-Content -LiteralPath $config -Value '{"layoutVersion":2,"gridRows":4,"gridColumns":7,"pages":2,"groups":[],"pinnedApps":[]}'
    Set-Content -LiteralPath $installedPlugin -Value 'Hotaru installer smoke test'
    $configHash = (Get-FileHash -LiteralPath $config).Hash
    $pluginHash = (Get-FileHash -LiteralPath $installedPlugin).Hash
    Invoke-Setup $package 'upgrade'
    Test-InstalledVersion $version
    if ((Get-FileHash -LiteralPath $config).Hash -ne $configHash -or (Get-FileHash -LiteralPath $installedPlugin).Hash -ne $pluginHash) {
        throw '覆盖安装修改了面板配置或插件目录中的原有文件。'
    }
    Write-Output "PASS $previousVersion 覆盖升级至 $version、启动及数据保留"
}
