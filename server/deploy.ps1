<# Деплой NAS Monitor: копирует server-файлы, пересоздаёт SYSTEM-задачу
   локально или через WinRM, настраивает доступ из LAN и перезапускает задачу. #>
param(
    [switch]$Local,
    [string]$ComputerName = "VAULT.lan",
    [string]$CredPath     = (Join-Path $HOME "vault-admin.xml"),
    [string]$DestDir      = "C:\NASMonitor",
    [string]$TaskName     = "NASMonitor",
    [switch]$Timing
)
$ErrorActionPreference = "Stop"
$Port = (Get-Content (Join-Path $PSScriptRoot "nas-monitor-config.json") -Raw | ConvertFrom-Json).port

$Install = {
    param($DestDir, $TaskName, $Port, $Timing)
    $ErrorActionPreference = "Stop"

    $arg = "-NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $DestDir 'nas-monitor-server.ps1')`""
    if ($Timing) { $arg += " -Timing" }
    Register-ScheduledTask -TaskName $TaskName -Force `
        -Action    (New-ScheduledTaskAction -Execute "powershell.exe" -Argument $arg) `
        -Trigger   (New-ScheduledTaskTrigger -AtStartup) `
        -Principal (New-ScheduledTaskPrincipal -UserId "SYSTEM" -RunLevel Highest -LogonType ServiceAccount) `
        -Settings  (New-ScheduledTaskSettingsSet -ExecutionTimeLimit ([TimeSpan]::Zero)) | Out-Null

    # ACL пересоздаём: с прошлых деплоев там мог остаться user=Everyone.
    # sddl вместо user: имя учётки NT AUTHORITY\SYSTEM зависит от языка Windows.
    netsh http delete urlacl url=http://+:$Port/ 2>$null | Out-Null
    netsh http add urlacl url=http://+:$Port/ sddl="D:(A;;GX;;;SY)" | Out-Null

    $firewallName = "$TaskName API"
    Get-NetFirewallRule -DisplayName $firewallName -ErrorAction SilentlyContinue |
        Remove-NetFirewallRule
    New-NetFirewallRule -DisplayName $firewallName -Direction Inbound -Action Allow `
        -Protocol TCP -LocalPort $Port -RemoteAddress LocalSubnet | Out-Null

    Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    while ((Get-ScheduledTask -TaskName $TaskName).State -eq "Running") {
        Start-Sleep -Milliseconds 500
    }
    Start-ScheduledTask -TaskName $TaskName
}

if ($Local) {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "Локальную установку нужно запустить из PowerShell от имени администратора"
    }

    New-Item -ItemType Directory -Force $DestDir | Out-Null
    foreach ($f in "nas-monitor-server.ps1", "nas-monitor-config.json") {
        $source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot $f))
        $destination = [IO.Path]::GetFullPath((Join-Path $DestDir $f))
        if ($source -ne $destination) { Copy-Item $source $destination -Force }
    }
    & $Install $DestDir $TaskName $Port $Timing
    $HealthHost = "localhost"
} else {
    $s = New-PSSession -ComputerName $ComputerName -Credential (Import-Clixml $CredPath)
    try {
        Invoke-Command -Session $s {
            param($d)
            New-Item -ItemType Directory -Force $d | Out-Null
        } -ArgumentList $DestDir
        foreach ($f in "nas-monitor-server.ps1", "nas-monitor-config.json") {
            Copy-Item -ToSession $s (Join-Path $PSScriptRoot $f) (Join-Path $DestDir $f) -Force
        }
        Invoke-Command -Session $s -ScriptBlock $Install `
            -ArgumentList $DestDir, $TaskName, $Port, $Timing
    }
    finally { Remove-PSSession $s }
    $HealthHost = $ComputerName
}

Start-Sleep -Seconds 12
$h = Invoke-RestMethod "http://${HealthHost}:$Port/api/v1/health" -TimeoutSec 5
if ($h.uptimeSeconds -gt 60) { throw "отвечает старый процесс: uptime $($h.uptimeSeconds) с" }
Write-Host "DEPLOYED OK (uptime $($h.uptimeSeconds) с)"
