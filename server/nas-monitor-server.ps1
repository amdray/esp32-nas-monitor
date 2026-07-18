<#
NAS Monitor Server — реализация PROTOCOL.md (api/v1).

Запуск:  powershell -NoProfile -ExecutionPolicy Bypass -File nas-monitor-server.ps1
Отладка: ... -Once            (один цикл сбора, JSON в stdout, без HTTP)

HTTP на http://+:PORT/ требует прав администратора либо разовой команды:
  netsh http add urlacl url=http://+:9187/ user=Everyone

Автозапуск: запускать под учёткой владельца CoreTemp — права на его MMF выданы только
создавшей учётке:
  schtasks /Create /TN "NASMonitor" /SC ONSTART /RU SYSTEM /RL HIGHEST `
    /TR "powershell -NoProfile -ExecutionPolicy Bypass -File C:\NASMonitor\nas-monitor-server.ps1"

Ключевое правило (см. PROTOCOL.md, «Стратегия опроса»): диск без I/O не
трогаем ВООБЩЕ — любая команда, включая IDENTIFY, сбрасывает таймер сна
Windows. Состояние выводится из дельт сырых perf-счётчиков.
#>
param(
    [switch]$Once,
    [switch]$Timing,     # логировать по-компонентный тайминг цикла одной строкой (TIMING ...)
    [string]$ConfigPath = (Join-Path $PSScriptRoot "nas-monitor-config.json")
)

$ErrorActionPreference = "Continue"
$Utc = [System.Globalization.CultureInfo]::InvariantCulture

# ============================================================
# Config (валидация до всего остального: логгер зависит от конфига)
# ============================================================
$Config = $null
try {
    $Config = Get-Content $ConfigPath -Raw -Encoding UTF8 -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
} catch {
    Write-Host "FATAL: config '$ConfigPath' unreadable: $($_.Exception.Message)"
    exit 1
}
$Defaults = @{
    port                    = 9187
    cycleSeconds            = 10
    smartctl                = "C:\Program Files\smartmontools\bin\smartctl.exe"
    mftDir                  = "C:\Program Files\Mellanox\WinMFT"
    logFile                 = (Join-Path $PSScriptRoot "nas-monitor.log")
    logMaxBytes             = 5242880
    smartctlTimeoutMs       = 15000
    smartMinIntervalSeconds = 60
    nicTempIntervalSeconds  = 60
    thresholdCacheSeconds   = 300
}
foreach ($k in $Defaults.Keys) {
    if ($null -eq $Config.PSObject.Properties[$k]) {
        $Config | Add-Member -NotePropertyName $k -NotePropertyValue $Defaults[$k]
    }
}

function Write-Log {
    param([string]$Message)
    try {
        $f = $Config.logFile
        $dir = Split-Path $f -Parent
        if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
        if ((Test-Path $f) -and (Get-Item $f).Length -gt $Config.logMaxBytes) {
            Move-Item $f "$f.1" -Force
        }
        Add-Content -Path $f -Value "$([DateTime]::Now.ToString('s')) $Message" -Encoding UTF8
    } catch { }
}

function NowUtcString {
    return [DateTime]::UtcNow.ToString("yyyy-MM-dd'T'HH:mm:ss'Z'", $Utc)
}

# Монотонные часы для отсчёта тишины: скачок NTP-синхронизации не должен
# «усыплять» диски в отчёте
$script:Clock = [System.Diagnostics.Stopwatch]::StartNew()

# ============================================================
# smartctl — только через жёсткий таймаут: умирающий диск может
# держать SMART-команду десятками секунд и повесил бы весь цикл
# ============================================================
function Invoke-Smartctl {
    # Возвращает @{ Json; Exit; Standby; TimedOut }
    param([string[]]$SmartArgs)
    $result = @{ Json = $null; Exit = -1; Standby = $false; TimedOut = $false }
    $p = $null
    try {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $Config.smartctl
        $psi.Arguments = ($SmartArgs -join " ")
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.CreateNoWindow = $true
        $p = [System.Diagnostics.Process]::Start($psi)
        $outTask = $p.StandardOutput.ReadToEndAsync()
        $errTask = $p.StandardError.ReadToEndAsync()
        if (-not $p.WaitForExit([int]$Config.smartctlTimeoutMs)) {
            $result.TimedOut = $true
            try { $p.Kill() } catch { }
            Write-Log "smartctl TIMEOUT $($Config.smartctlTimeoutMs) ms: $($SmartArgs -join ' ')"
            return $result
        }
        $result.Exit = $p.ExitCode
        $out = $outTask.Result
        $errText = $errTask.Result
        if (-not [string]::IsNullOrWhiteSpace($out)) { $result.Json = $out | ConvertFrom-Json }
        # Пропустив чтение из-за -n, smartctl пишет "Device is in STANDBY (OS) mode".
        $smartMsgs = ""
        if ($result.Json -and $result.Json.smartctl.messages) {
            $smartMsgs = ($result.Json.smartctl.messages | ForEach-Object { $_.string }) -join " "
        }
        $result.Standby = ($smartMsgs -match "STANDBY")
        if ($null -eq $result.Json -and -not $result.Standby -and -not [string]::IsNullOrWhiteSpace($errText)) {
            Write-Log "smartctl exit=$($result.Exit) stderr: $($errText.Substring(0, [Math]::Min(160, $errText.Length)))"
        }
    } catch {
        Write-Log "smartctl $($SmartArgs -join ' ') failed: $($_.Exception.Message)"
    } finally {
        if ($p) { try { $p.Dispose() } catch { } }
    }
    return $result
}

function Normalize-Serial {
    param([string]$Serial)
    if ($null -eq $Serial) { return "" }
    return (($Serial -replace "\s+", "").Trim()).ToUpperInvariant()
}

# ============================================================
# Источники данных, не касающиеся дисков
# ============================================================
# Порог сна диска резолвится из ОДНОГО источника — WMI (root\cimv2\power). Резолв не
# дешёвый (CIM-запрос), но порог меняется редко — кэшируем на thresholdCacheSeconds.
$script:ThresholdCache = @{ atMono = -1e9; value = 0; warned = $false }

function Resolve-DiskIdleThresholdSeconds {
    # Порог перехода диска в сон («от сети»), секунды. 0 = не усыплять. $null = не удалось.
    # Win32_PowerSettingDataIndex отдаёт эффективное значение и при дефолте, и при
    # переопределении (реестровой ветки при дефолте нет), адресация по GUID, без локали.
    $diskIdle = "6738e2c4-e8a5-4a42-b16a-e040e769756e"   # DISKIDLE
    $schemes  = "HKLM:\SYSTEM\CurrentControlSet\Control\Power\User\PowerSchemes"
    try {
        # активная схема (GUID) — её канонический адрес, читается без прав и без локали
        $active = (Get-ItemProperty $schemes -ErrorAction Stop).ActivePowerScheme
        $idx = @(Get-CimInstance -Namespace root\cimv2\power -ClassName Win32_PowerSettingDataIndex -ErrorAction Stop |
                    Where-Object { $_.InstanceID -like "*{$active}\AC\{$diskIdle}" })
        if ($idx.Count -gt 0 -and $null -ne $idx[0].SettingIndexValue) { return [int]$idx[0].SettingIndexValue }
    } catch { }
    return $null
}

function Get-DiskIdleThresholdSeconds {
    $nowMono = $script:Clock.Elapsed.TotalSeconds
    if (($nowMono - $script:ThresholdCache.atMono) -lt $Config.thresholdCacheSeconds) {
        return $script:ThresholdCache.value
    }
    $v = Resolve-DiskIdleThresholdSeconds
    if ($null -ne $v) {
        if ($script:ThresholdCache.warned) { Write-Log "DISKIDLE resolved again: $v s" }
        $script:ThresholdCache.warned = $false
        $script:ThresholdCache.value = $v
    } else {
        # WMI-провайдер питания не ответил: порог 0 = standby не заявляется, диски идут как
        # idle. Warning один раз при смене состояния.
        if (-not $script:ThresholdCache.warned) {
            Write-Log "WARNING: DISKIDLE unresolved (power WMI provider down?) - reporting disks as idle, NOT standby"
            $script:ThresholdCache.warned = $true
        }
        $script:ThresholdCache.value = 0
    }
    $script:ThresholdCache.atMono = $nowMono
    return $script:ThresholdCache.value
}

function Get-CpuStatic {
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    return @{
        model   = (($cpu.Name -replace "\s+", " ").Trim())
        cores   = [int]$cpu.NumberOfCores
        threads = [int]$cpu.NumberOfLogicalProcessors
    }
}

$script:CpuRawPrev = $null   # @{ proc; ts } прошлого цикла для дельты CPU%

function Get-CpuLoadPct {
    # raw PerfOS_Processor(_Total): %ProcTime — PERF_100NSEC_TIMER_INV (считает idle),
    # cpu% = 100*(1 - Δproc/Δts). _Total нормирован на ядра. Первый цикл -> null.
    try {
        $c = Get-CimInstance Win32_PerfRawData_PerfOS_Processor | Where-Object { $_.Name -eq "_Total" } | Select-Object -First 1
        if (-not $c) { return $null }
        $proc = [uint64]$c.PercentProcessorTime
        $ts   = [uint64]$c.Timestamp_Sys100NS
        $prev = $script:CpuRawPrev
        $script:CpuRawPrev = @{ proc = $proc; ts = $ts }
        if ($null -eq $prev) { return $null }
        $dts = Get-DeltaUnsigned $ts $prev.ts ([uint64]::MaxValue)
        if ($dts -le 0) { return $null }
        $dproc = Get-DeltaUnsigned $proc $prev.proc ([uint64]::MaxValue)
        return [math]::Round([math]::Max(0, [math]::Min(100, 100 * (1 - [double]$dproc / [double]$dts))), 1)
    } catch { return $null }
}

# CORE_TEMP_SHARED_DATA (CoreTemp SDK): layout для чтения shared memory по именам полей
if (-not ('CoreTempData' -as [type])) {
    Add-Type @"
using System.Runtime.InteropServices;
[StructLayout(LayoutKind.Sequential)]
public struct CoreTempData {
    [MarshalAs(UnmanagedType.ByValArray, SizeConst=256)] public uint[]  uiLoad;
    [MarshalAs(UnmanagedType.ByValArray, SizeConst=128)] public uint[]  uiTjMax;
    public uint  uiCoreCnt;
    public uint  uiCPUCnt;
    [MarshalAs(UnmanagedType.ByValArray, SizeConst=256)] public float[] fTemp;
    public float fVID;
    public float fCPUSpeed;
    public float fFSBSpeed;
    public float fMultiplier;
    [MarshalAs(UnmanagedType.ByValArray, SizeConst=100)] public byte[]  sCPUName;
    public byte  ucFahrenheit;
    public byte  ucDeltaToTjMax;
}
"@
}

function Get-CoreTempC {
    # Максимум температуры по ядрам. Флаги F/dTjMax конвертируются; вне 5..120 °C -> null.
    try {
        $mmf = $null
        try   { $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting("Global\CoreTempMappingObjectEx") }
        catch { $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting("CoreTempMappingObjectEx") }
        $view = $mmf.CreateViewStream()
        $size = [System.Runtime.InteropServices.Marshal]::SizeOf([type]'CoreTempData')
        $bytes = New-Object byte[] $size
        [void]$view.Read($bytes, 0, $size)
        $view.Close(); $mmf.Dispose()

        $gch = [System.Runtime.InteropServices.GCHandle]::Alloc($bytes, 'Pinned')
        try   { $d = [System.Runtime.InteropServices.Marshal]::PtrToStructure($gch.AddrOfPinnedObject(), [type]'CoreTempData') }
        finally { $gch.Free() }

        if ($d.uiCoreCnt -le 0 -or $d.uiCoreCnt -gt 256) { return $null }
        $tjMax = [double]$d.uiTjMax[0]
        $max = $null
        for ($i = 0; $i -lt $d.uiCoreCnt; $i++) {
            $t = [double]$d.fTemp[$i]
            if ($d.ucDeltaToTjMax -ne 0) { $t = $tjMax - $t }
            if ($d.ucFahrenheit   -ne 0) { $t = ($t - 32) / 1.8 }
            if ($null -eq $max -or $t -gt $max) { $max = $t }
        }
        if ($null -ne $max) {
            $max = [math]::Round($max, 1)
            if ($max -ge 5 -and $max -le 120) { return $max }
            Write-Log "CoreTemp value $max out of range (F=$($d.ucFahrenheit) dTj=$($d.ucDeltaToTjMax) TjMax=$tjMax)"
        }
        return $null
    } catch { return $null }
}

function Get-MemorySnapshot {
    param($os)   # один Win32_OperatingSystem на память+аптайм (см. Invoke-CollectionCycle)
    $total = [long]$os.TotalVisibleMemorySize * 1024
    $free  = [long]$os.FreePhysicalMemory * 1024
    return [ordered]@{
        totalBytes = $total
        freeBytes  = $free
        usedPct    = [math]::Round((1 - $free / $total) * 100, 1)
    }
}

function Get-SystemUptimeSeconds {
    param($os)
    return [int]((Get-Date) - $os.LastBootUpTime).TotalSeconds
}

# --- Датчики Mellanox: автопривязка к адаптерам через PCI-адрес, без конфига ---
# mst status -v: "mt4117_pciconf0  seg:bus:dev.fn=0000:01:00.0"
# Get-NetAdapterHardwareInfo: LAN-10G -> Segment 0, Bus 1, Device 0, Function 0
# имя устройства = первый токен "mt...", PCI-адрес — regex по любому месту строки.
# Ноль распарсенных устройств при непустом выводе -> WARNING.
$script:MlxDevices = @()   # @{ device; pciKey = "seg:bus:dev.fn" (десятичные) | $null }

function Initialize-MellanoxDevices {
    $script:MlxDevices = @()
    $mst = Join-Path $Config.mftDir "mst.exe"
    if (-not (Test-Path $mst)) { return }
    try {
        $lines = @(& $mst status -v 2>$null)
        foreach ($line in $lines) {
            if ($line -match "^\s*(mt\S+)") {
                $dev = $matches[1]
                $key = $null
                if ($line -match "([0-9a-fA-F]{4}):([0-9a-fA-F]{2}):([0-9a-fA-F]{2})\.(\d+)") {
                    $key = "{0}:{1}:{2}.{3}" -f `
                        [Convert]::ToInt32($matches[1], 16), [Convert]::ToInt32($matches[2], 16),
                        [Convert]::ToInt32($matches[3], 16), [int]$matches[4]
                }
                $script:MlxDevices += @{ device = $dev; pciKey = $key }
                Write-Log "Mellanox device $dev at PCI $(if ($key) { $key } else { '<not parsed>' })"
            }
        }
        if ($script:MlxDevices.Count -eq 0 -and ($lines | Where-Object { $_ -match "\S" }).Count -gt 1) {
            Write-Log "WARNING: mst status output not parsed - MFT format changed? First lines: $(($lines | Select-Object -First 3) -join ' | ')"
        }
    } catch {
        Write-Log "mst status failed: $($_.Exception.Message)"
    }
}

# Кэш температур: mget_temp_ext спавнится по процессу на устройство, поэтому
# не чаще nicTempIntervalSeconds (температура карты не меняется за 10 с)
$script:MlxTempCache = @{ atMono = -1e9; byPci = @{}; single = $null }

function Get-MellanoxTemps {
    # Возвращает @{ byPci = <pciKey -> tempC>; single = <tempC|null если устройство ровно одно> }
    $nowMono = $script:Clock.Elapsed.TotalSeconds
    if (($nowMono - $script:MlxTempCache.atMono) -lt $Config.nicTempIntervalSeconds) {
        return $script:MlxTempCache
    }
    $byPci = @{}; $single = $null
    $mget = Join-Path $Config.mftDir "mget_temp_ext.exe"
    if ((Test-Path $mget) -and $script:MlxDevices.Count -gt 0) {
        foreach ($d in $script:MlxDevices) {
            try {
                $line = (& $mget -d $d.device 2>$null | Select-Object -First 1)
                if (-not [string]::IsNullOrWhiteSpace($line)) {
                    $t = [int]($line.Trim())
                    if ($d.pciKey) { $byPci[$d.pciKey] = $t }
                    if ($script:MlxDevices.Count -eq 1) { $single = $t }
                }
            } catch { }
        }
    }
    $script:MlxTempCache = @{ atMono = $nowMono; byPci = $byPci; single = $single }
    return $script:MlxTempCache
}

function ConvertTo-PerfName {
    # Имя perf-инстанса = InterfaceDescription с заменами по правилам перф-счётчиков
    param([string]$Description)
    return $Description.Replace("(", "[").Replace(")", "]").Replace("/", "_").Replace("#", "_")
}

# Базлайн NIC-счётчиков: raw perf-класс кумулятивный, скорость считаем по дельте
# (raw ~30 мс vs formatted ~290 мс на цикл)
$script:NicRawBaseline = @{}   # perfName -> @{ rx; tx; mono }
$script:NicTiming = [ordered]@{}   # по-компонентный тайминг Get-NicSnapshot для -Timing
$script:NicHwCache = @{ sig = $null; byName = @{} }   # PCI-карта; перестройка по сигнатуре набора адаптеров

function Get-NicSnapshot {
    $nics = @()
    $nsw = [System.Diagnostics.Stopwatch]::StartNew(); $nt = [ordered]@{}
    try {
        $primaryAlias = $null
        $route = Get-NetRoute -DestinationPrefix "0.0.0.0/0" -ErrorAction SilentlyContinue |
            Sort-Object RouteMetric, InterfaceMetric | Select-Object -First 1
        if ($route) { $primaryAlias = $route.InterfaceAlias }
        $nt.netRoute = $nsw.ElapsedMilliseconds; $nsw.Restart()

        $perf = @(Get-CimInstance Win32_PerfRawData_Tcpip_NetworkInterface)   # raw: кумулятивно
        $nt.nicPerf = $nsw.ElapsedMilliseconds; $nsw.Restart()
        $nowMono = $script:Clock.Elapsed.TotalSeconds
        $newBaseline = @{}
        $mlx = Get-MellanoxTemps
        $nt.mlxTemp = $nsw.ElapsedMilliseconds; $nsw.Restart()
        $adapters = @(Get-NetAdapter -Physical)
        $nt.netAdapter = $nsw.ElapsedMilliseconds; $nsw.Restart()
        # PCI-карта статична — перестраивается при смене набора адаптеров (сигнатура из имён).
        $nicSig = (@($adapters | ForEach-Object { $_.Name }) | Sort-Object) -join ","
        if ($nicSig -ne $script:NicHwCache.sig) {
            $hw = @{}
            foreach ($h in @(Get-NetAdapterHardwareInfo -ErrorAction SilentlyContinue)) {
                $hw[$h.Name] = "{0}:{1}:{2}.{3}" -f $h.Segment, $h.Bus, $h.Device, $h.Function
            }
            $script:NicHwCache = @{ sig = $nicSig; byName = $hw }
        }
        $hwByName = $script:NicHwCache.byName
        $nt.nicHw = $nsw.ElapsedMilliseconds; $nsw.Restart()

        foreach ($a in $adapters) {
            $pname = ConvertTo-PerfName $a.InterfaceDescription
            $p = $perf | Where-Object { $_.Name -eq $pname } | Select-Object -First 1
            $isUp = ($a.Status -eq "Up")
            $speed = if ($isUp) { [long]$a.ReceiveLinkSpeed } else { 0 }
            $rx = $null; $tx = $null; $load = $null
            if ($isUp -and $p) {
                # raw perf-класс кумулятивный: скорость = дельта/время, как у дисков.
                # Первый цикл без базлайна -> rx/tx null, со второго — с данными.
                $curRx = [uint64]$p.BytesReceivedPersec
                $curTx = [uint64]$p.BytesSentPersec
                $newBaseline[$pname] = @{ rx = $curRx; tx = $curTx; mono = $nowMono }
                $prev = $script:NicRawBaseline[$pname]
                if ($prev -and ($nowMono - $prev.mono) -gt 0) {
                    $dt = $nowMono - $prev.mono
                    $rx = [long]([math]::Round((Get-DeltaUnsigned $curRx $prev.rx ([uint64]::MaxValue)) / $dt))
                    $tx = [long]([math]::Round((Get-DeltaUnsigned $curTx $prev.tx ([uint64]::MaxValue)) / $dt))
                    if ($speed -gt 0) {
                        $load = [math]::Round([math]::Min(100, ([math]::Max($rx, $tx) * 8 / $speed) * 100), 1)
                    }
                }
            }
            $temp = $null
            if ($hwByName.ContainsKey($a.Name) -and $mlx.byPci.ContainsKey($hwByName[$a.Name])) {
                $temp = $mlx.byPci[$hwByName[$a.Name]]
            } elseif ($null -ne $mlx.single -and $mlx.byPci.Count -eq 0 -and $a.InterfaceDescription -match "Mellanox") {
                # фолбэк на случай, если PCI-адрес не распарсился из нового формата mst:
                # ровно одно MST-устройство + карта Mellanox = привязка однозначна
                $temp = $mlx.single
            }
            $nics += [ordered]@{
                id                  = (($a.Name.ToLowerInvariant() -replace "[^a-z0-9]+", "-").Trim("-"))
                isPrimary           = ($a.Name -eq $primaryAlias)
                name                = $a.Name
                description         = $a.InterfaceDescription
                status              = if ($isUp) { "up" } else { "down" }
                linkSpeedBitsPerSec = $speed
                tempC               = $temp
                rxBytesPerSec       = $rx
                txBytesPerSec       = $tx
                loadPct             = $load
            }
        }
        $script:NicRawBaseline = $newBaseline
        $nt.nicLoop = $nsw.ElapsedMilliseconds
        $script:NicTiming = $nt
    } catch {
        Write-Log "Get-NicSnapshot failed: $($_.Exception.Message)"
    }
    # контракт сортировки: primary первым, дальше по имени
    return @($nics | Sort-Object @{ e = { -not $_.isPrimary } }, @{ e = { $_.name } })
}

# ============================================================
# Диски: карта устройств, сырые счётчики, состояния
# ============================================================
function ConvertTo-HealthEnum {
    param([string]$HealthStatus)
    switch -Regex ($HealthStatus) {
        "^Healthy$"   { return "ok" }
        "^Warning$"   { return "warning" }
        "^Unhealthy$" { return "error" }
        default       { return "unknown" }
    }
}

function Get-DiskSetSignature {
    param($PhysicalDisks)
    return (@($PhysicalDisks | ForEach-Object { "$($_.DeviceId):$(Normalize-Serial ([string]$_.SerialNumber))" }) | Sort-Object) -join ","
}

function Build-DeviceMap {
    # ключ карты: серийник, при пустом/дублирующемся — суффикс/замена на "disk-<DeviceId>"
    param($PhysicalDisks)
    $map = @{}

    # принадлежность пулу — по DeviceId, а не серийнику: переживает дубликаты серийников
    $poolByIdx = @{}
    foreach ($pool in @(Get-StoragePool -IsPrimordial $false -ErrorAction SilentlyContinue)) {
        foreach ($pd in @($pool | Get-PhysicalDisk)) {
            $poolByIdx["$($pd.DeviceId)"] = $pool.FriendlyName
        }
    }

    $haveSmartctl = Test-Path $Config.smartctl
    if (-not $haveSmartctl) { Write-Log "WARNING: smartctl not found at $($Config.smartctl)" }

    foreach ($pd in $PhysicalDisks) {
        $serialRaw  = [string]$pd.SerialNumber
        $serialNorm = Normalize-Serial $serialRaw
        $key = if ($serialNorm) { $serialNorm } else { "disk-$($pd.DeviceId)" }
        if ($map.ContainsKey($key)) {
            Write-Log "WARNING: duplicate serial '$serialNorm' (DeviceId $($pd.DeviceId))"
            $key = "$key-$($pd.DeviceId)"
        }

        # /dev/pdN == \\.\PhysicalDriveN == DeviceId N. Спящий при старте: серийник не
        # читается (-n standby), serialVerified=false, сверяется при первом живом чтении.
        # -H -A на этом же скане засеивают температуру/SMART бодрых дисков.
        $smartDevice = $null; $standbyAtScan = $false; $serialVerified = $false; $seed = $null
        if ($haveSmartctl) {
            $dev = "/dev/pd$($pd.DeviceId)"
            $r = Invoke-Smartctl @("-j", "-n", "standby", "-i", "-H", "-A", $dev)
            if ($r.Standby) {
                $smartDevice = $dev; $standbyAtScan = $true
            } elseif ($r.Json -and (Normalize-Serial $r.Json.serial_number) -eq $serialNorm -and $serialNorm) {
                $smartDevice = $dev; $serialVerified = $true
            } elseif (-not $r.TimedOut -and $r.Exit -ge 0) {
                Write-Log "WARNING: $dev serial mismatch for DeviceId $($pd.DeviceId) ($serialNorm)"
            }
            if ($smartDevice -and -not $r.Standby -and $r.Json) {
                $seed = @{ tempC = $null; tempReadUtc = $null; smartPassed = $null; powerOnHours = $null }
                if ($null -ne $r.Json.temperature -and $null -ne $r.Json.temperature.current) {
                    $seed.tempC = [double]$r.Json.temperature.current
                    $seed.tempReadUtc = NowUtcString
                }
                if ($null -ne $r.Json.smart_status) { $seed.smartPassed = [bool]$r.Json.smart_status.passed }
                if ($null -ne $r.Json.power_on_time -and $null -ne $r.Json.power_on_time.hours) {
                    $seed.powerOnHours = [int]$r.Json.power_on_time.hours
                }
            }
        }
        $map[$key] = @{
            id             = $key
            serial         = $serialRaw.Trim()
            serialNorm     = $serialNorm
            deviceIdx      = "$($pd.DeviceId)"
            model          = (($pd.FriendlyName -replace "\s+", " ").Trim())
            mediaType      = "$($pd.MediaType)".ToLowerInvariant()
            busType        = "$($pd.BusType)".ToLowerInvariant()
            sizeBytes      = [long]$pd.Size
            pool           = $poolByIdx["$($pd.DeviceId)"]
            smartDevice    = $smartDevice
            standbyAtScan  = $standbyAtScan
            serialVerified = $serialVerified
            seed           = $seed
        }
    }
    return $map
}

function Read-RawDiskCounters {
    # deviceIdx -> кумулятивные значения; дельты между циклами ловят каждую операцию
    $res = @{}
    foreach ($c in @(Get-CimInstance Win32_PerfRawData_PerfDisk_PhysicalDisk)) {
        if ($c.Name -match "^(\d+)") {
            $res[$matches[1]] = @{
                transfers = [uint64]$c.DiskTransfersPersec        # raw: счётчик операций
                idle      = [uint64]$c.PercentIdleTime            # raw: 100ns-время простоя
                idleBase  = [uint64]$c.PercentIdleTime_Base
                ts        = [uint64]$c.Timestamp_Sys100NS
            }
        }
    }
    return $res
}

function Get-DeltaUnsigned {
    param([uint64]$Now, [uint64]$Prev, [uint64]$Wrap)
    if ($Now -ge $Prev) { return $Now - $Prev }
    return ($Wrap - $Prev) + $Now
}

# ============================================================
# Цикл сбора
# ============================================================
$script:DeviceMap     = @{}
$script:DiskState     = @{}   # key -> lastActivityMono/lastSmartMono/tempC/tempReadUtc/smartPassed/powerOnHours
$script:IdxToKey      = @{}   # deviceIdx -> ключ карты (стабилен в рамках жизни карты)
$script:RawBaseline   = @{}
$script:IdleThreshold = 0     # до первого резолва не заявляем standby
$script:CpuStatic     = $null
$script:DiskSetSig    = ""
$script:PoolVolMap    = @{}   # пул -> @{letter;label}: тяжёлый обход топологии, строится лениво

function Initialize-Disks {
    param($PhysicalDisks = $null)
    if ($null -eq $PhysicalDisks) { $PhysicalDisks = @(Get-PhysicalDisk) }
    $script:DeviceMap = Build-DeviceMap $PhysicalDisks
    $script:DiskSetSig = Get-DiskSetSignature $PhysicalDisks
    $script:PoolVolMap = @{}   # сброс маппинга пул->том: перестроится лениво в цикле сбора
    $script:IdxToKey = @{}
    foreach ($k in $script:DeviceMap.Keys) {
        $script:IdxToKey[$script:DeviceMap[$k].deviceIdx] = $k
    }
    $nowMono = $script:Clock.Elapsed.TotalSeconds
    foreach ($k in $script:DeviceMap.Keys) {
        if ($script:DiskState.ContainsKey($k)) { continue }
        $d = $script:DeviceMap[$k]
        # Единственное касание дисков вне активности — стартовый скан (-n standby спящих не будит).
        # Спящий при старте: тишина «бесконечная». Бодрый: часы тишины стартуют сейчас.
        $st = @{
            lastActivityMono = if ($d.standbyAtScan) { -1e9 } else { $nowMono }
            lastSmartMono    = $null
            tempC            = $null
            tempReadUtc      = $null
            smartPassed      = $null
            powerOnHours     = $null
        }
        $src = $d.seed
        if ($src) {
            $st.tempC        = $src.tempC
            $st.tempReadUtc  = $src.tempReadUtc
            $st.smartPassed  = $src.smartPassed
            $st.powerOnHours = $src.powerOnHours
        }
        $script:DiskState[$k] = $st
    }
    foreach ($k in @($script:DiskState.Keys)) {
        if (-not $script:DeviceMap.ContainsKey($k)) { $script:DiskState.Remove($k) }
    }
    Write-Log "Device map: $($script:DeviceMap.Count) disks [$(@($script:DeviceMap.Keys | Sort-Object) -join ',')]"
}

function Read-SmartForActiveDisk {
    param($Dev, $State)
    # Активный диск не уснёт; температуру читаем не чаще smartMinIntervalSeconds
    $nowMono = $script:Clock.Elapsed.TotalSeconds
    if ($null -ne $State.lastSmartMono -and ($nowMono - $State.lastSmartMono) -lt $Config.smartMinIntervalSeconds) { return }

    # -i нужен для сверки серийника, -H добавляет smart_status.passed (одного -A недостаточно)
    $r = Invoke-Smartctl @("-j", "-n", "standby", "-i", "-H", "-A", $Dev.smartDevice)
    if ($r.Standby -or $null -eq $r.Json) { return }   # standby: гонка замер->опрос, кэш не трогаем

    if (-not $Dev.serialVerified) {
        $sn = Normalize-Serial $r.Json.serial_number
        if (-not $Dev.serialNorm) {
            # Get-PhysicalDisk не отдал серийник (USB-мост и т.п.) — сверять не с чем.
            # Принимаем маппинг pdN==DeviceId и берём серийник из SMART как истину.
            if ($sn) { $Dev.serialNorm = $sn; $Dev.serial = "$($r.Json.serial_number)".Trim() }
            $Dev.serialVerified = $true
        } elseif ($sn -ne $Dev.serialNorm) {
            Write-Log "WARNING: $($Dev.smartDevice) belongs to '$sn', not '$($Dev.serialNorm)' — unbinding"
            $Dev.smartDevice = $null
            return
        } else {
            $Dev.serialVerified = $true
        }
    }

    $State.lastSmartMono = $nowMono
    if ($null -ne $r.Json.temperature -and $null -ne $r.Json.temperature.current) {
        $State.tempC = [double]$r.Json.temperature.current
        $State.tempReadUtc = NowUtcString
    }
    if ($null -ne $r.Json.smart_status) { $State.smartPassed = [bool]$r.Json.smart_status.passed }
    if ($null -ne $r.Json.power_on_time -and $null -ne $r.Json.power_on_time.hours) {
        $State.powerOnHours = [int]$r.Json.power_on_time.hours
    }
}

function Build-DiskPayload {
    param($Dev, [string]$PowerState, $LoadPct)
    $st = $script:DiskState[$Dev.id]
    # OperationalStatus несёт состояния вроде Lost Communication при HealthStatus = Healthy.
    $health = ConvertTo-HealthEnum $Dev.health
    if ($health -eq "ok" -and $Dev.opStatus -and ($Dev.opStatus -ne "OK")) { $health = "warning" }
    return [ordered]@{
        id           = $Dev.id
        model        = $Dev.model
        serial       = $Dev.serial
        mediaType    = $Dev.mediaType
        busType      = $Dev.busType
        sizeBytes    = $Dev.sizeBytes
        health       = $health
        smartPassed  = $st.smartPassed
        powerState   = $PowerState
        loadPct      = $LoadPct
        tempC        = $st.tempC
        tempReadUtc  = $st.tempReadUtc
        powerOnHours = $st.powerOnHours
    }
}

function Invoke-CollectionCycle {
    $sw = [System.Diagnostics.Stopwatch]::StartNew(); $t = [ordered]@{}   # профилировка (-Timing)
    $nowMono = $script:Clock.Elapsed.TotalSeconds
    # порог перечитывается каждый цикл: смена схемы питания не требует рестарта
    $script:IdleThreshold = Get-DiskIdleThresholdSeconds

    # 1. Живой инвентарь (health меняется; замена диска -> перестроить карту)
    $physical = @(Get-PhysicalDisk)
    if ((Get-DiskSetSignature $physical) -ne $script:DiskSetSig) {
        Write-Log "Disk set changed -> rebuilding device map"
        Initialize-Disks $physical
    }
    foreach ($pd in $physical) {
        # health обновляется по DeviceId -> ключ: работает и для суффиксованных
        # ключей дубликатов, по которым поиск по серийнику не нашёл бы запись
        $key = $script:IdxToKey["$($pd.DeviceId)"]
        if ($key -and $script:DeviceMap.ContainsKey($key)) {
            $script:DeviceMap[$key].health = "$($pd.HealthStatus)"
            $script:DeviceMap[$key].opStatus = ($pd.OperationalStatus -join ",")
        }
    }

    $t.physDisk = $sw.ElapsedMilliseconds; $sw.Restart()

    # 2. Сырые счётчики -> дельты -> состояния (дисков не касается)
    $raw = Read-RawDiskCounters
    $states = @{}   # key -> @{ power; load }
    $polledAny = $false
    $smartCandidates = @()   # активные диски с smartDevice; SMART-опрос — по одному после цикла

    foreach ($k in $script:DeviceMap.Keys) {
        $d = $script:DeviceMap[$k]
        $st = $script:DiskState[$k]
        $cur = $raw[$d.deviceIdx]
        $prev = $script:RawBaseline[$d.deviceIdx]

        $power = "unknown"; $load = $null
        if ($null -ne $cur -and $null -ne $prev) {
            # DiskTransfersPersec — 32-битный счётчик (PERF_COUNTER_COUNTER, CimType UInt32),
            # wrap на 2^32. idle/idleBase — 64-битные (uint64).
            $dTransfers = Get-DeltaUnsigned $cur.transfers $prev.transfers ([uint64][uint32]::MaxValue + 1)
            $dIdle      = Get-DeltaUnsigned $cur.idle $prev.idle ([uint64]::MaxValue)
            $dBase      = Get-DeltaUnsigned $cur.idleBase $prev.idleBase ([uint64]::MaxValue)
            if ($dBase -eq 0) { $dBase = Get-DeltaUnsigned $cur.ts $prev.ts ([uint64]::MaxValue) }

            if ($dTransfers -gt 0) {
                $power = "active"
                $st.lastActivityMono = $nowMono
                $load = 0
                if ($dBase -gt 0) {
                    $load = [math]::Round([math]::Max(0, [math]::Min(100, 100 - (100 * $dIdle / $dBase))), 1)
                }
                if ($d.smartDevice) { $smartCandidates += $k }   # опрос отложен (разнос SMART)
            } else {
                $silence = $nowMono - $st.lastActivityMono
                $power = if ($script:IdleThreshold -gt 0 -and $silence -ge $script:IdleThreshold) { "standby" } else { "idle" }
                $load = 0
            }
        } elseif ($null -ne $cur) {
            # первый цикл: только базлайн, состояние по стартовому скану
            $silence = $nowMono - $st.lastActivityMono
            $power = if ($script:IdleThreshold -gt 0 -and $silence -ge $script:IdleThreshold) { "standby" } else { "idle" }
            $load = 0
        }
        $states[$k] = @{ power = $power; load = $load }
    }

    # Не более одного smartctl за цикл (внешний процесс ~300мс): берём самый просроченный
    # активный диск, остальные ждут следующих циклов.
    $due = @($smartCandidates | Where-Object {
        $s = $script:DiskState[$_].lastSmartMono
        ($null -eq $s) -or (($nowMono - $s) -ge $Config.smartMinIntervalSeconds)
    })
    if ($due.Count -gt 0) {
        $pick = $due | Sort-Object { $s = $script:DiskState[$_].lastSmartMono; if ($null -eq $s) { [double]::MinValue } else { $s } } | Select-Object -First 1
        Read-SmartForActiveDisk $script:DeviceMap[$pick] $script:DiskState[$pick]
        $polledAny = $true
    }

    # 3. Базлайн: после SMART-опроса перечитываем, чтобы собственная команда
    #    (если вдруг видна счётчикам) не выглядела активностью в следующем цикле
    if ($polledAny) {
        $script:RawBaseline = Read-RawDiskCounters
    } else {
        $script:RawBaseline = $raw
    }

    $t.diskIO = $sw.ElapsedMilliseconds; $sw.Restart()

    # 4. Пулы + тома
    $pools = @()
    foreach ($pool in @(Get-StoragePool -IsPrimordial $false -ErrorAction SilentlyContinue)) {
        $health = ConvertTo-HealthEnum "$($pool.HealthStatus)"
        if ($health -eq "ok" -and ("$($pool.OperationalStatus)" -ne "OK")) { $health = "warning" }

        # У fixed-provisioned виртуальных дисков пул выделен целиком: Size - AllocatedSize
        # пула всегда ≈ 0.
        # Буква/метка/размер тома — из кэша маппинга (обход топологии строится лениво,
        # сбрасывается в Initialize-Disks на смену дисков). size из Get-Volume.Size —
        # физический размер, не зависит от квот.
        $vm = $script:PoolVolMap[$pool.FriendlyName]
        if (-not $vm) {
            try {
                $vol = $pool | Get-VirtualDisk | Get-Disk | Get-Partition |
                    Where-Object { $_.DriveLetter } | Get-Volume | Select-Object -First 1
                if ($vol) {
                    $vm = @{ letter = "$($vol.DriveLetter)"; label = $vol.FileSystemLabel; size = [long]$vol.Size }
                    $script:PoolVolMap[$pool.FriendlyName] = $vm
                }
            } catch { Write-Log "Pool->volume map failed for $($pool.FriendlyName): $($_.Exception.Message)" }
        }
        # Свободное — каждый цикл через DriveInfo.TotalFreeSpace (кэш ФС, спящие не будит).
        # TotalSize/AvailableFreeSpace квото-зависимы.
        $driveLetter = $null; $volumeLabel = $null; $sizeBytes = $null; $freeBytes = $null; $usedPct = $null
        if ($vm) {
            $driveLetter = $vm.letter
            $volumeLabel = $vm.label
            $sizeBytes   = $vm.size
            try {
                $di = New-Object System.IO.DriveInfo($vm.letter)
                if ($di.IsReady) { $freeBytes = [long]$di.TotalFreeSpace }
            } catch {
                Write-Log "DriveInfo failed for pool $($pool.FriendlyName) ($($vm.letter)): $($_.Exception.Message)"
            }
            if ($sizeBytes -gt 0 -and $null -ne $freeBytes) {
                $usedPct = [math]::Round((($sizeBytes - $freeBytes) / $sizeBytes) * 100, 1)
            }
        }

        $poolDisks = @()
        foreach ($k in ($script:DeviceMap.Keys | Sort-Object { [int]$script:DeviceMap[$_].deviceIdx })) {
            $d = $script:DeviceMap[$k]
            if ($d.pool -eq $pool.FriendlyName) {
                $poolDisks += Build-DiskPayload $d $states[$k].power $states[$k].load
            }
        }

        $pools += [ordered]@{
            name        = $pool.FriendlyName
            health      = $health
            driveLetter = $driveLetter
            volumeLabel = $volumeLabel
            sizeBytes   = $sizeBytes
            freeBytes   = $freeBytes
            usedPct     = $usedPct
            disks       = $poolDisks
        }
    }
    $pools = @($pools | Sort-Object { $_.name })

    $otherDisks = @()
    foreach ($k in ($script:DeviceMap.Keys | Sort-Object { [int]$script:DeviceMap[$_].deviceIdx })) {
        $d = $script:DeviceMap[$k]
        if ($null -eq $d.pool) {
            $otherDisks += Build-DiskPayload $d $states[$k].power $states[$k].load
        }
    }

    # 5. Метрики хоста (по-компонентно для -Timing) + сборка ответа
    $t.pools = $sw.ElapsedMilliseconds; $sw.Restart()   # Get-StoragePool + DriveInfo
    $os = Get-CimInstance Win32_OperatingSystem         # один запрос: память + аптайм
    $uptime = Get-SystemUptimeSeconds $os
    $mem    = Get-MemorySnapshot $os;   $t.hostOs   = $sw.ElapsedMilliseconds; $sw.Restart()
    $cpuLoad = Get-CpuLoadPct;          $t.cpuLoad  = $sw.ElapsedMilliseconds; $sw.Restart()
    $cpuTemp = Get-CoreTempC;           $t.coreTemp = $sw.ElapsedMilliseconds; $sw.Restart()
    $nics = Get-NicSnapshot             # nic-подкомпоненты — из $script:NicTiming
    foreach ($kv in $script:NicTiming.GetEnumerator()) { $t[$kv.Key] = $kv.Value }
    $sw.Restart()
    $payload = [ordered]@{
        schemaVersion       = 1
        pollIntervalSeconds = $Config.cycleSeconds   # клиенты опрашивают в темпе цикла
        host                = $env:COMPUTERNAME
        updatedUtc          = NowUtcString
        uptimeSeconds       = $uptime
        cpu                 = [ordered]@{
            model   = $script:CpuStatic.model
            cores   = $script:CpuStatic.cores
            threads = $script:CpuStatic.threads
            loadPct = $cpuLoad
            tempC   = $cpuTemp
        }
        memory     = $mem
        nics       = $nics
        pools      = $pools
        otherDisks = $otherDisks
    }
    $json = $payload | ConvertTo-Json -Depth 8; $t.json = $sw.ElapsedMilliseconds
    if ($Timing) {
        Write-Log ("TIMING " + (($t.GetEnumerator() | ForEach-Object { "$($_.Key)=$($_.Value)" }) -join " ") + " total=$(($t.Values | Measure-Object -Sum).Sum)")
    }
    return $json
}

# ============================================================
# HTTP (отдельный runspace; отдаёт только готовый снапшот).
# Ответ маленький и уходит в буфер http.sys, но сам runspace смертен —
# главный цикл следит за ним и перезапускает (см. supervisor ниже).
# ============================================================
$HttpScript = {
    param($sync, $port)
    $listener = New-Object System.Net.HttpListener
    $listener.Prefixes.Add("http://+:$port/")
    try { $listener.Start() } catch { $sync.httpError = $_.Exception.Message; return }
    $sync.listener = $listener

    while ($sync.run) {
        try { $ctx = $listener.GetContext() } catch { break }
        try {
            $code = 200
            $ctype = "application/json; charset=utf-8"
            if ($ctx.Request.HttpMethod -ne 'GET') {
                $code = 405
                $body = '{"error":"method not allowed"}'
                $ctx.Response.AddHeader('Allow', 'GET')
            }
            else {
                switch ($ctx.Request.Url.AbsolutePath) {
                    "/api/v1/status" {
                        $body = $sync.json
                        if ($null -eq $body) { $code = 503; $body = '{"error":"no snapshot yet"}' }
                    }
                    "/api/v1/health" {
                        $up = [int]((Get-Date) - $sync.startedAt).TotalSeconds
                        $body = "{""status"":""ok"",""uptimeSeconds"":$up}"
                    }
                    "/api/v1/log" {
                        # Хвост лога в text/plain. n=строк (1..1000, дефолт 100). Shared-чтение,
                        # чтобы не конфликтовать с писателем (Add-Content в главном цикле).
                        $ctype = "text/plain; charset=utf-8"
                        $n = 100
                        $q = $ctx.Request.QueryString["n"]
                        if ($q) { $pn = 0; if ([int]::TryParse($q, [ref]$pn)) { $n = [Math]::Min(1000, [Math]::Max(1, $pn)) } }
                        try {
                            $fs = [System.IO.File]::Open($sync.logFile, 'Open', 'Read', 'ReadWrite')
                            $sr = New-Object System.IO.StreamReader($fs)
                            $all = $sr.ReadToEnd(); $sr.Close(); $fs.Close()
                            $body = (($all -split "`r?`n") | Select-Object -Last $n) -join "`n"
                        } catch { $code = 500; $body = "log unavailable: $($_.Exception.Message)" }
                    }
                    default { $code = 404; $body = '{"error":"not found"}' }
                }
            }
            $bytes = [System.Text.Encoding]::UTF8.GetBytes($body)
            $ctx.Response.StatusCode = $code
            $ctx.Response.ContentType = $ctype
            # Без явной длины HttpListener отдаёт ответ через Transfer-Encoding: chunked.
            $ctx.Response.ContentLength64 = $bytes.Length
            $ctx.Response.OutputStream.Write($bytes, 0, $bytes.Length)
            $ctx.Response.Close()
        } catch {
            try {
                $ctx.Response.StatusCode = 500
                $bytes = [System.Text.Encoding]::UTF8.GetBytes('{"error":"internal"}')
                $ctx.Response.OutputStream.Write($bytes, 0, $bytes.Length)
                $ctx.Response.Close()
            } catch { }
        }
    }
    try { $listener.Stop() } catch { }
}

function Start-HttpRunspace {
    param($sync)
    $rs = [runspacefactory]::CreateRunspace()
    $rs.Open()
    $ps = [powershell]::Create()
    $ps.Runspace = $rs
    [void]$ps.AddScript($HttpScript).AddArgument($sync).AddArgument($Config.port)
    [void]$ps.BeginInvoke()
    return @{ ps = $ps; rs = $rs }
}

# ============================================================
# main
# ============================================================
$script:IdleThreshold = Get-DiskIdleThresholdSeconds
$script:CpuStatic = Get-CpuStatic
Write-Log "Starting: DISKIDLE threshold = $script:IdleThreshold s, cycle = $($Config.cycleSeconds) s"
Initialize-MellanoxDevices
Initialize-Disks
$script:RawBaseline = Read-RawDiskCounters

if ($Once) {
    Start-Sleep -Seconds 3          # прогрев дельт счётчиков
    Invoke-CollectionCycle          # JSON в stdout
    return
}

$sync = [hashtable]::Synchronized(@{
    run       = $true
    json      = $null
    startedAt = Get-Date
    listener  = $null
    httpError = $null
    logFile   = $Config.logFile
})

$http = Start-HttpRunspace $sync
$lastHttpRestartMono = $script:Clock.Elapsed.TotalSeconds
$lastElapsedLogMono = -1e9
Write-Log "HTTP listening on http://+:$($Config.port)/"
Write-Host "NAS Monitor: http://+:$($Config.port)/api/v1/status  (log: $($Config.logFile))"

try {
    while ($true) {
        $cycleStart = Get-Date
        try {
            $sync.json = Invoke-CollectionCycle
        } catch {
            Write-Log "Collection cycle failed: $($_.Exception.Message)"
        }

        # supervisor: мёртвый HTTP-раншпейс перезапускается (не чаще раза в 60 с)
        if ($http.ps.InvocationStateInfo.State -ne "Running") {
            $nowMono = $script:Clock.Elapsed.TotalSeconds
            if (($nowMono - $lastHttpRestartMono) -ge 60) {
                $reason = "state=$($http.ps.InvocationStateInfo.State)"
                if ($sync.httpError) { $reason += ", error=$($sync.httpError) (нужны права администратора или urlacl, см. шапку)" }
                Write-Log "HTTP runspace dead ($reason) -> restarting"
                $sync.httpError = $null
                if ($sync.listener) { try { $sync.listener.Stop() } catch { }; $sync.listener = $null }
                try { $http.ps.Dispose(); $http.rs.Close() } catch { }
                $http = Start-HttpRunspace $sync
                $lastHttpRestartMono = $nowMono
            }
        }

        # elapsed цикла, лог раз в минуту
        $elapsed = ((Get-Date) - $cycleStart).TotalSeconds
        $nowLogMono = $script:Clock.Elapsed.TotalSeconds
        if (($nowLogMono - $lastElapsedLogMono) -ge 60) {
            Write-Log ("cycle elapsed {0:N2}s (budget {1}s)" -f $elapsed, $Config.cycleSeconds)
            $lastElapsedLogMono = $nowLogMono
        }
        $wait = [math]::Max(1, $Config.cycleSeconds - $elapsed)
        Start-Sleep -Seconds $wait
    }
}
finally {
    $sync.run = $false
    if ($sync.listener) { try { $sync.listener.Stop() } catch { } }
    try { $http.ps.Stop(); $http.rs.Close() } catch { }
    Write-Log "Stopped"
}
