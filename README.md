# NAS Monitor

[English version](README.en.md)

Настольный дисплей состояния домашнего NAS на Windows: пулы Storage Spaces,
температуры и загрузка дисков, CPU, сеть.

![Экран прошивки](docs/screenshot.png)

## Что это

Служба на NAS собирает метрики в фоновом цикле и отдаёт их сырым JSON по HTTP.
Клиенты — ESP32-дисплей с сенсорным экраном 480×480 и виджет Homepage — забирают
снапшот и форматируют сами.

Главное ограничение, вокруг которого построен сервер: **спящие диски не будятся**.
Любое обращение к диску, даже запрос температуры, сбрасывает таймер сна Windows,
поэтому состояние и загрузка выводятся из дельт сырых perf-счётчиков ОС, а SMART
читается только с дисков, которые и так активны.

## Железо

**Дисплей** — [Guition ESP32-4848S040](https://www.guition.com/esp32-display-module/4-inch-esp32s3-display-module)
на модуле ESP32-S3-WROOM-1U-N16R8: 16 МБ флеш QIO, 8 МБ PSRAM Octal. Панель ST7701
480×480 RGB565 по 16-битной параллельной шине, тач GT911 (I²C), подсветка через LEDC,
USB-мост CH340.

**NAS** — Windows. Опционально:

| Утилита | Для чего | Без неё |
|---|---|---|
| [smartmontools](https://www.smartmontools.org/) | температура, SMART, наработка дисков | `tempC`, `smartPassed`, `powerOnHours` = `null` |
| [Core Temp](https://www.alcpu.com/CoreTemp/) | температура CPU | `cpu.tempC` = `null` |
| Mellanox WinMFT | температура сетевой карты | `nics[].tempC` = `null` |

Проверено на smartctl 7.5 и Core Temp 1.20.1.

Пути к `smartctl` и WinMFT сервер берёт из ключей `smartctl` и `mftDir`
в [`server/nas-monitor-config.json`](server/nas-monitor-config.json) — при установке
в нестандартное место правятся там.

Core Temp сервер не запускает и не опрашивает как программу: он читает её разделяемую
память (`CORE_TEMP_SHARED_DATA`). Права на это отображение выданы только создавшей его
учётке — из-под другой открытие даёт `Access denied`, даже у администратора. Отсюда два
требования: Core Temp запущен постоянно и работает **под той же учётной записью**, что и
сервер.

Проверенный способ: обе задачи планировщика под SYSTEM с триггером «при загрузке», сам
Core Temp портабельно распакован (например, в `C:\Tools\CoreTemp`). SYSTEM попутно
закрывает и остальные требования сервера — доступ `smartctl` к `\\.\PhysicalDrive*`,
старт без входа пользователя и слушатель на порту 9187.

Для карты Mellanox достаточно установленного WinMFT и загруженного драйвера адаптера:
`mst status` должен перечислять устройства вида `mt4117_pciconf0` — сервер разбирает
именно этот вывод. Отдельную службу MST запускать не требуется.

Проверка: если в `/api/v1/status` поля `tempC` не `null` — всё подхватилось.

## Сборка

Прошивка (PlatformIO + ESP-IDF). Перед первой сборкой — WiFi, адрес NAS и часовой пояс:

```bash
cp firmware/src/credentials.h.example firmware/src/credentials.h
```

```bash
cd firmware
pio run                              # сборка
pio run -t upload --upload-port COM7 # прошить
pio device monitor                   # serial 115200
```

Сервер устанавливается как задача планировщика под `SYSTEM`. На самом NAS откройте
PowerShell от имени администратора и из корня репозитория выполните:

```powershell
powershell -ExecutionPolicy Bypass -File server\deploy.ps1 -Local
```

Скрипт копирует файлы в `C:\NASMonitor`, создаёт и запускает задачу `NASMonitor`,
назначает HTTP URL ACL и разрешает входящие подключения к порту 9187 только из локальной
подсети. Повторный запуск обновляет установленную копию и перезапускает задачу.

Для удалённого обновления с dev-машины используется WinRM:

```powershell
powershell -File server\deploy.ps1 -ComputerName NAS.lan -CredPath "$HOME\nas-admin.xml"
```

WinRM должен быть заранее настроен, а сохранённая учётка должна иметь права
администратора на NAS. `-CredPath` — путь к учётке, сохранённой через
`Get-Credential | Export-Clixml`. Ключ `-Timing` в обоих режимах добавляет в лог
по-компонентный тайминг цикла сбора.

После установки проверка состояния доступна по адресу
`http://<адрес-NAS>:9187/api/v1/health`. API не использует TLS и аутентификацию и
предназначен только для доверенной домашней сети.

## Плата

Распиновка Guition ESP32-S3-4848S040, проверенная на железе.

| Назначение | GPIO |
|---|---|
| RGB R0..R4 | 11, 12, 13, 14, 0 |
| RGB G0..G5 | 8, 20, 3, 46, 9, 10 |
| RGB B0..B4 | 4, 5, 6, 7, 15 |
| CS / SCK / SDA | 39 / 48 / 47 |
| DE / VSYNC / HSYNC / PCLK | 18 / 17 / 16 / 21 |
| Подсветка (LEDC) | 38 |
| Тач GT911 SCL / SDA | 45 / 19 |

Тайминги панели, частота и пределы duty подсветки — в [`display.c`](firmware/src/display.c).

## Как устроено

Сервер (`server/nas-monitor-server.ps1`) крутит цикл сбора раз в 2 с и держит готовый
снапшот; HTTP-запрос отдаёт его мгновенно, не дожидаясь опроса железа. Эндпоинты на
порту 9187: `/api/v1/status`, `/api/v1/health`, `/api/v1/log?n=N`.

Прошивка тянет `/status` в темпе, который сервер сам сообщает в `pollIntervalSeconds`,
кладёт результат в снапшот под мьютексом и рисует его через LVGL. Экран вмещает два пула
по два диска, остальное из ответа не показывается. Карточка пула — гейдж загрузки на
каждый из двух дисков и ёмкость на разделителе. Спящий диск показан как `SLEEP` вместо
температуры. Кружки на полоске слева — уровень подсветки, тап по ним поднимает яркость
на уровень, с максимума — обратно на минимум.

Часы идут по SNTP, серверы и часовой пояс — в `credentials.h`. До первой синхронизации
на месте времени прочерк.

## Скриншот

Прошивка отдаёт содержимое экрана по HTTP на порту 80:

```bash
curl -o screenshot.bmp http://<ip-дисплея>/screenshot.bmp   # BMP 480×480 RGB565, 450 КиБ
curl http://<ip-дисплея>/health                             # {"status":"ok","uptimeSeconds":N}
```

IP дисплея — в правой части нижней полосы и в serial-логе (`net: got ip: ...`).

```bash
python -c "from PIL import Image; Image.open('screenshot.bmp').save('docs/screenshot.png', optimize=True)"
```

- Спецификация API — [`docs/PROTOCOL.md`](docs/PROTOCOL.md)
- Пример ответа — [`docs/status-example.json`](docs/status-example.json)
- Homepage — виджет `customapi`, пример конфига в спецификации
