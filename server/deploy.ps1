<# Деплой NAS Monitor: копирует server-файлы, пересоздаёт SYSTEM-задачу
   планировщика и перезапускает её. #>
param(
    [string]$ComputerName = "VAULT.lan",
    [string]$CredPath     = (Join-Path $HOME "vault-admin.xml"),
    [string]$DestDir      = "C:\NASMonitor",
    [string]$TaskName     = "NASMonitor",
    [switch]$Timing
)
$ErrorActionPreference = "Stop"
$Port = (Get-Content (Join-Path $PSScriptRoot "nas-monitor-config.json") -Raw | ConvertFrom-Json).port

$s = New-PSSession -ComputerName $ComputerName -Credential (Import-Clixml $CredPath)
try {
    Invoke-Command -Session $s { param($d) New-Item -ItemType Directory -Force $d | Out-Null } -ArgumentList $DestDir
    foreach ($f in "nas-monitor-server.ps1", "nas-monitor-config.json") {
        Copy-Item -ToSession $s (Join-Path $PSScriptRoot $f) (Join-Path $DestDir $f) -Force
    }
    Invoke-Command -Session $s -ArgumentList $DestDir, $TaskName, $Port, $Timing -ScriptBlock {
        param($DestDir, $TaskName, $Port, $Timing)
        $ErrorActionPreference = "Stop"
        $arg = "-NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $DestDir 'nas-monitor-server.ps1')`""
        if ($Timing) { $arg += " -Timing" }
        Register-ScheduledTask -TaskName $TaskName -Force `
            -Action    (New-ScheduledTaskAction -Execute "powershell.exe" -Argument $arg) `
            -Trigger   (New-ScheduledTaskTrigger -AtStartup) `
            -Principal (New-ScheduledTaskPrincipal -UserId "SYSTEM" -RunLevel Highest -LogonType ServiceAccount) `
            -Settings  (New-ScheduledTaskSettingsSet -ExecutionTimeLimit ([TimeSpan]::Zero)) | Out-Null
        # ACL пересоздаём: с прошлых деплоев там мог остаться user=Everyone
        netsh http delete urlacl url=http://+:$Port/ | Out-Null
        netsh http add urlacl url=http://+:$Port/ user="NT AUTHORITY\SYSTEM" | Out-Null
        Stop-ScheduledTask -TaskName $TaskName
        while ((Get-ScheduledTask -TaskName $TaskName).State -eq "Running") { Start-Sleep -Milliseconds 500 }
        Start-ScheduledTask -TaskName $TaskName
    }
}
finally { Remove-PSSession $s }

Start-Sleep -Seconds 12
$h = Invoke-RestMethod "http://${ComputerName}:$Port/api/v1/health" -TimeoutSec 5
if ($h.uptimeSeconds -gt 60) { throw "отвечает старый процесс: uptime $($h.uptimeSeconds) с" }
Write-Host "DEPLOYED OK (uptime $($h.uptimeSeconds) с)"
