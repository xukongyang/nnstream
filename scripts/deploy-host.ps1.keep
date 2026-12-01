# nnStream Host 远程部署脚本(CIM/WMI 方案,无需 WinRM——新 Windows 11 已移除该服务)
# 用法:
#   .\scripts\deploy-host.ps1                          # 默认 192.168.1.128 + dist 最新包
#   .\scripts\deploy-host.ps1 -TargetIp 192.168.1.128 -PackagePath dist\xxx.exe
#
# 首次运行保存目标主机管理员凭据(DPAPI 加密,仅本机本用户可解),之后免输密码。
#
# 原理:安装包经 SMB 上传到目标机 C:\Temp,然后通过 CIM Win32_Process 远程静默安装
# (以 SYSTEM 运行,自动:停 nnStream 服务 → 杀残留 → 覆盖 → 重装并启动服务),最后轮询等待完成。

param(
    [string]$TargetIp = "192.168.1.128",
    [string]$PackagePath = "",
    [string]$CredentialPath = ""
)

$ErrorActionPreference = "Stop"

# ---- 包路径:未指定时取 dist 下最新的 nnStream-Host-Setup 包 ----
if (-not $PackagePath) {
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $PackagePath = Get-ChildItem (Join-Path $repoRoot "dist") -Filter "nnStream-Host-Setup-*.exe" |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not (Test-Path $PackagePath)) {
    Write-Host "错误: 安装包不存在: $PackagePath" -ForegroundColor Red
    exit 1
}
$pkg = Get-Item $PackagePath
Write-Host "安装包: $($pkg.FullName) ($([math]::Round($pkg.Length/1MB,1)) MB, $($pkg.LastWriteTime))"

# ---- 凭据:首次交互输入并 DPAPI 加密落盘,之后自动加载 ----
if (-not $CredentialPath) {
    $credDir = Join-Path $env:USERPROFILE ".nnstream-deploy"
    $CredentialPath = Join-Path $credDir "$TargetIp-cred.xml"
}
if (Test-Path $CredentialPath) {
    $cred = Import-Clixml $CredentialPath
    Write-Host "已加载保存的凭据: $CredentialPath"
} else {
    Write-Host "首次部署到 $TargetIp,请输入其管理员账号密码(将 DPAPI 加密保存到 $CredentialPath)" -ForegroundColor Yellow
    $cred = Get-Credential -Message "$TargetIp 管理员账号" -UserName "$TargetIp\Administrator"
    if (-not $cred) { Write-Host "未输入凭据,退出" -ForegroundColor Red; exit 1 }
    New-Item (Split-Path $CredentialPath) -ItemType Directory -Force | Out-Null
    $cred | Export-Clixml $CredentialPath
}

# ---- CIM 会话(DCOM;128 默认可用)----
Write-Host "`n[1/4] 连接 $TargetIp (CIM/WMI)..." -ForegroundColor Cyan
$opt = New-CimSessionOption -Protocol DCOM
try {
    $cim = New-CimSession -ComputerName $TargetIp -Credential $cred -SessionOption $opt -ErrorAction Stop
} catch {
    Write-Host "连接失败: $_" -ForegroundColor Red
    exit 1
}

# ---- 上传安装包(BITS 传输,自带断线重试;同 CIM 凭据)----
Write-Host "[2/4] 上传安装包(BITS)..." -ForegroundColor Cyan
Invoke-CimMethod -ClassName Win32_Process -MethodName Create -CimSession $cim `
    -Arguments @{ CommandLine = "cmd /c if not exist C:\Temp mkdir C:\Temp" } | Out-Null
Start-Sleep -Seconds 1
try {
    Start-BitsTransfer -Source $PackagePath `
        -Destination "\\$TargetIp\C$\Temp\$(Split-Path $PackagePath -Leaf)" `
        -Credential $cred -RetryInterval 60 -RetryTimeout 600
    $remotePkg = "C:\Temp\$(Split-Path $PackagePath -Leaf)"
} catch {
    Write-Host "上传失败: $_" -ForegroundColor Red
    exit 1
}

# ---- 远程静默安装(SYSTEM 运行;自动停服务→覆盖→重装并启动)----
Write-Host "[3/4] 远程静默安装(等待完成,最长 180 秒)..." -ForegroundColor Cyan
$launch = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -CimSession $cim `
    -Arguments @{ CommandLine = "cmd /c `"$remotePkg`" /VERYSILENT /NORESTART /SUPPRESSMSGBOXES /CLOSEAPPLICATIONS" }
if ($launch.ReturnValue -ne 0 -or -not $launch.ProcessId) {
    Write-Host "远程启动失败,ReturnValue=$($launch.ReturnValue)" -ForegroundColor Red
    exit 1
}
$installPid = $launch.ProcessId
$deadline = (Get-Date).AddSeconds(180)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds 3
    $still = Get-CimInstance -ClassName Win32_Process -Filter "ProcessId=$installPid" -CimSession $cim -ErrorAction SilentlyContinue
    if (-not $still) { break }
}
if ((Get-Date) -ge $deadline) {
    Write-Host "警告: 安装进程 180 秒未结束" -ForegroundColor Red
}

# ---- 验证服务 ----
Write-Host "[4/4] 验证 nnStreamService 状态..." -ForegroundColor Cyan
$svc = Get-CimInstance -ClassName Win32_Service -Filter "Name='nnStreamService'" -CimSession $cim -ErrorAction SilentlyContinue
if ($svc -and $svc.State -eq "Running") {
    Write-Host "部署完成: nnStreamService 正在运行 ($($svc.StartMode))" -ForegroundColor Green
    Remove-CimSession $cim
    exit 0
} else {
    Write-Host "警告: nnStreamService 状态异常 ($($svc | Out-String));服务可能在安装后延迟启动" -ForegroundColor Red
    Remove-CimSession $cim
    exit 1
}
