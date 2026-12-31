# xiao-home-monitor

A home-monitoring hub for the **Seeed XIAO ESP32-S3** (Sense or plain) or **XIAO ESP32-C6** that serves its own live web dashboard. Pages are plain HTML with `<?web ?>` tags, and both the tags and `/?name` URLs resolve against the program's own C globals and functions, so there's no hand-written request routing.

The program was first written in ARMbasic, Coridium's compiled BASIC for ARM, for the RP2350 (Pico 2 W). It was then ported to C, and this tree is that C program built with ESP-IDF.

## What it does

- Reads the chip's own temperature, and accepts readings that sensor nodes push to it with `/?room_f=72` style requests.
- Switches Shelly plugs and a Kauf bulb on a schedule or from buttons on the page.
- Raises leak alarms: battery leak sensors report with `/?leak_id=` `/?leak_wet=` `/?leak_mv=` `/?leak_report`, and the hub sends one-line UDP alerts (`ALERT Water detected: kitchen sink`, `INFO`, `WARN` for low battery or a silent sensor) to a relay on the LAN that forwards them to phone push and email. `leak_report` is refused over the tunnel, so a stray request can't raise an alarm.
- Dashboard pages: Home, Schedule, Trends, and Diag with four tabs (Hub, Nodes, Sensors, Tools), sized for a phone.
- Syncs time with NTP and handles local time with US or EU daylight saving.
- Serves pages from a 1 MB flash partition written by `idf.py flash`. On the S3 Sense, a microSD card takes priority if one is inserted.
- Drives the XIAO Expansion Base's SSD1306 OLED from its own task (on core 1 of the S3; the C6 has one core).

## Web engine in brief

| In a page | Does |
| --- | --- |
| `<?web board_f ?>` | Inserts a variable |
| `<?web tempC * 9 / 5 + 32 ?>` | Inserts an expression (left to right, no precedence) |
| `<?web if t > 30 ?> … <?web else ?> … <?web endif ?>` | Includes one branch |
| `<?web shownodes ?>` | Calls a `void` function; its `web_printf` output lands at the tag |

| URL | Does | Reply |
| --- | --- | --- |
| `/?board_f` | Read a variable | `board_f = 78` |
| `/?setpoint=25` | Write a global | `setpoint = 25` |
| `/?lr_on` | Call a function | `lr_on called` |

Every non-`static` global and function in `main/home_monitor.c` is exposed. At build time `tools/websym_scan.py` reads the DWARF debug info in the compiled object and generates the symbol table, so there's no on-chip compiler and no registration code. Mark anything `static` to hide it.

A page with `<?web ?>` tags renders into one buffer, 64 KB in this build (`PAGE_BUF_SZ`); a page whose source is larger is served as-is with its tags unrendered.

Web functions run in lwIP's tcpip task, so they must not block. If a function needs to do network work, have it set a flag and do the work in `web_user_loop()`.

## Build

You need ESP-IDF v6.1 or later.

```
cp main/home_creds.example.h main/home_creds.h    # then edit SSID / password
idf.py set-target esp32s3
idf.py build flash monitor
```

For the XIAO ESP32-C6, build in its own folder so the S3 configuration stays as it is:

```
idf.py -B build_c6 -D SDKCONFIG=sdkconfig.c6 -D IDF_TARGET=esp32c6 build
idf.py -B build_c6 -D SDKCONFIG=sdkconfig.c6 -p COMx flash monitor
```

- Board settings are in `sdkconfig.defaults.esp32s3` (8 MB flash, PSRAM, `partitions.csv`) and `sdkconfig.defaults.esp32c6` (4 MB flash, no PSRAM, `partitions_c6.csv`).

- Edit `LR_IP`, `LANAI_IP` and `KAUF_IP` near the top of `main/home_monitor.c` to match the devices on your network.
- The XIAO S3 needs its U.FL antenna attached. Without it the board sees around −89 dBm and won't join. The C6 uses its on-board antenna; define `USE_EXTERNAL_ANTENNA` in `esp32_runtime.c` to switch to U.FL.
- On the S3 Sense, to use the SD card instead of flash, copy the `pages/` files onto a FAT32 card. The C6 build has no SD support.

## Soil sensor node (`soil_node/`)

A solar-powered soil moisture and temperature sensor on a **XIAO ESP32-C6** that reports to the hub. It's a separate ESP-IDF project.

The first version of this sensor needed two chips: an LPC812 sleeping in deep power-down to switch a Raspberry Pi Pico W on once an hour. The C6 has a real deep sleep, so it does the whole job on its own.

Each hour it:

- wakes from deep sleep and powers the soil sensor and MCP9800 from GPIO pins, so they draw nothing while it sleeps
- reads soil moisture, temperature and battery voltage
- rejoins Wi-Fi with the saved channel and access point (much faster than a scan)
- checks a LAN web server for newer firmware, installs it, and rolls back if the new image can't reach the hub
- pushes its readings and boot/reset/wake counters to the hub, then sleeps (4 hours when the battery is low)

For 10 minutes after power-up it cycles every 15 seconds, so it can be checked while it's being placed.

```
cd soil_node
cp main/home_creds.example.h main/home_creds.h    # SSID / password, optional HUB_IP and OTA_HOST
idf.py build
idf.py -p COMx flash monitor
```

Wiring and calibration (`SOIL_DRY_RAW`, `SOIL_WET_RAW`) are described at the top of `main/soil_node.c`. Over-the-air updates use plain HTTP with no image signature, which is fine on a home LAN you trust; anyone on that network could serve a node firmware.

Write-up: [2nd hacked solar light using ESP32-C6 for soil temp and moisture](https://www.coridium.us/coridium/blog/solar-soil-sensor-esp32-c6)

## Alert relay (`tools/alert/`)

The hub has no internet services of its own, so leak alarms go to `alert.py`, a small Python 3 script (standard library only) on any always-on Linux box on the LAN, such as a Raspberry Pi. It listens for the hub's UDP lines and forwards them:

| Line | Pushover priority | Email |
| --- | --- | --- |
| `ALERT <text>` | emergency: siren, repeats every 30 s until acknowledged | yes, plus a second email if not acknowledged within 10 minutes |
| `WARN <text>` | high | yes |
| `INFO <text>` | normal | no |

It only accepts datagrams from the LAN subnet, replies `OK`, and drops a repeat of the same text within 5 minutes (the hub re-sends while a sensor stays wet). Email-to-SMS gateways are no longer dependable, which is why it uses Pushover (one-time purchase) for the phone.

Setup:

```
mkdir ~/alert && cp tools/alert/alert.py ~/alert/
cp tools/alert/alert.ini.example ~/alert/alert.ini && chmod 600 ~/alert/alert.ini
# fill in pushover_token / pushover_user, and smtp_* for email
python3 ~/alert/alert.py --test
cp tools/alert/alert.service ~/.config/systemd/user/
systemctl --user enable --now alert.service
loginctl enable-linger $USER      # start at boot without a login
```

Point the hub at it with `ALERT_IP` / `ALERT_PORT` in `main/home_creds.h` (default 192.168.1.252:52010). `alert.py "text"` also sends an alert from the command line, so other scripts can use it.

## Layout

| Path | Contents |
| --- | --- |
| `main/home_monitor.c` | The application. It's the same source that runs on the RP2350W |
| `main/esp32_main.c` | `app_main`: runtime init, page mount, setup, then the main loop |
| `shared/` | Platform-independent web engine: `<?web ?>` templating, CGI and symbol backend, local time, the `wifi.h` API |
| `components/coridium_shim` | The Coridium runtime and `wifi.h` calls implemented on ESP-IDF (timer, NVS settings, sockets HTTP/UDP/NTP) |
| `components/coridium_web` | lwIP httpd (IDF's copy plus a small remote-IP patch), SD and flash page serving, symbol-table generation |
| `components/coridium_oled` | Status display on the Expansion Base OLED |
| `pages/` | Dashboard HTML and CSS |
| `tools/alert/` | Alert relay for a Linux box on the LAN: leak alarms to Pushover and email |
| `tools/websym_scan.py` | DWARF to symbol-table generator (ARM, Xtensa and RISC-V) |
| `soil_node/` | Solar soil moisture and temperature sensor node for the XIAO ESP32-C6 (separate ESP-IDF project) |

Origin: [Coridium](https://coridium.us) ARMbasic and its C runtime.

## License

MIT; see [LICENSE](LICENSE). `components/coridium_web/lwip_httpd/` is lwIP's httpd and keeps its own BSD license in the file headers.
