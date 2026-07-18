# NAS Monitor

[Русская версия](README.md)

Desk display for a home Windows NAS: Storage Spaces pools, disk temperatures and load,
CPU, network.

![Firmware screen](docs/screenshot.png)

## What this is

A service on the NAS collects metrics in a background loop and serves them as raw JSON
over HTTP. The clients — an ESP32 display with a 480×480 touch panel and a Homepage
widget — fetch the snapshot and format it themselves.

The constraint the server is built around: **sleeping disks are never woken**. Any access
to a disk, even a temperature query, resets the Windows spin-down timer, so power state
and load are derived from deltas of raw OS performance counters, and SMART is read only
from disks that are active anyway.

## Hardware

**Display** — [Guition ESP32-4848S040](https://www.guition.com/esp32-display-module/4-inch-esp32s3-display-module)
on an ESP32-S3-WROOM-1U-N16R8 module: 16 MB QIO flash, 8 MB octal PSRAM. ST7701 panel,
480×480 RGB565 over a 16-bit parallel bus, GT911 touch (I²C), LEDC backlight, CH340 USB
bridge.

**NAS** — Windows. Optional:

| Tool | Provides | Without it |
|---|---|---|
| [smartmontools](https://www.smartmontools.org/) | disk temperature, SMART, power-on hours | `tempC`, `smartPassed`, `powerOnHours` = `null` |
| [Core Temp](https://www.alcpu.com/CoreTemp/) | CPU temperature | `cpu.tempC` = `null` |
| Mellanox WinMFT | NIC temperature | `nics[].tempC` = `null` |

Verified with smartctl 7.5 and Core Temp 1.20.1.

Paths to `smartctl` and WinMFT come from the `smartctl` and `mftDir` keys in
[`server/nas-monitor-config.json`](server/nas-monitor-config.json) — change them there for
a non-default install location.

The server neither launches nor polls Core Temp as a program: it reads its shared memory
(`CORE_TEMP_SHARED_DATA`). Permissions on that mapping are granted only to the account
that created it — opening it from another account returns `Access denied`, even for an
administrator. Hence two requirements: Core Temp runs continuously and **under the same
account** as the server.

The verified setup: both scheduled tasks run as SYSTEM with an at-boot trigger, and Core
Temp is unpacked as a portable build (for example into `C:\Tools\CoreTemp`). SYSTEM also
covers the server's other requirements — `smartctl` access to `\\.\PhysicalDrive*`,
starting without a user logon, and the listener on port 9187.

For the Mellanox card, an installed WinMFT and a loaded adapter driver are enough:
`mst status` must list devices like `mt4117_pciconf0` — that is the output the server
parses. A separate MST service is not required.

Check: if `tempC` fields in `/api/v1/status` are not `null`, everything was picked up.

## Build

Firmware (PlatformIO + ESP-IDF). Before the first build set WiFi, the NAS address and the
timezone:

```bash
cp firmware/src/credentials.h.example firmware/src/credentials.h
```

```bash
cd firmware
pio run                              # build
pio run -t upload --upload-port COM7 # flash
pio device monitor                   # serial 115200
```

The server installs as a scheduled task running as `SYSTEM`. On the NAS itself, open
PowerShell as administrator and run this from the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File server\deploy.ps1 -Local
```

The script copies the files to `C:\NASMonitor`, creates and starts the `NASMonitor` task,
registers the HTTP URL ACL, and allows inbound connections to port 9187 from the local
subnet only. Running it again updates the installed copy and restarts the task.

For remote updates from a dev machine it uses WinRM:

```powershell
powershell -File server\deploy.ps1 -ComputerName NAS.lan -CredPath "$HOME\nas-admin.xml"
```

WinRM has to be configured in advance, and the saved credentials need administrator rights
on the NAS. `-CredPath` is the path to credentials saved with
`Get-Credential | Export-Clixml`. In both modes the `-Timing` switch adds per-component
timing of the collection cycle to the log.

After installation the health check is available at
`http://<nas-address>:9187/api/v1/health`. The API uses neither TLS nor authentication and
is meant for a trusted home network only.

## Board

Guition ESP32-S3-4848S040 pinout, verified on the hardware.

| Function | GPIO |
|---|---|
| RGB R0..R4 | 11, 12, 13, 14, 0 |
| RGB G0..G5 | 8, 20, 3, 46, 9, 10 |
| RGB B0..B4 | 4, 5, 6, 7, 15 |
| CS / SCK / SDA | 39 / 48 / 47 |
| DE / VSYNC / HSYNC / PCLK | 18 / 17 / 16 / 21 |
| Backlight (LEDC) | 38 |
| GT911 touch SCL / SDA | 45 / 19 |

Panel timings, frequency and backlight duty limits are in
[`display.c`](firmware/src/display.c).

## How it works

The server (`server/nas-monitor-server.ps1`) runs a collection cycle every 2 s and keeps a
ready snapshot; an HTTP request returns it immediately without waiting for a hardware
poll. Endpoints on port 9187: `/api/v1/status`, `/api/v1/health`, `/api/v1/log?n=N`.

The firmware fetches `/status` at the rate the server itself reports in
`pollIntervalSeconds`, stores the result in a mutex-protected snapshot and draws it with
LVGL. The screen holds two pools of two disks each; anything beyond that in the response
is not shown. A pool card carries a load gauge for each of the two disks and capacity on
the divider. A sleeping disk is shown as `SLEEP` instead of a temperature. The dots on the
strip at bottom left are the backlight level; tapping them raises brightness one step, and
from maximum back to minimum.

The clock runs off SNTP; servers and timezone are in `credentials.h`. Until the first sync
a dash is shown instead of the time.

## Screenshot

The firmware serves the screen contents over HTTP on port 80:

```bash
curl -o screenshot.bmp http://<display-ip>/screenshot.bmp   # BMP 480×480 RGB565, 450 KiB
curl http://<display-ip>/health                             # {"status":"ok","uptimeSeconds":N}
```

The display IP is in the right part of the bottom strip and in the serial log
(`net: got ip: ...`).

```bash
python -c "from PIL import Image; Image.open('screenshot.bmp').save('docs/screenshot.png', optimize=True)"
```

- API specification — [`docs/PROTOCOL.md`](docs/PROTOCOL.md) (Russian)
- Example response — [`docs/status-example.json`](docs/status-example.json)
- Homepage — a `customapi` widget, config example in the specification
