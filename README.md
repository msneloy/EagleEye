# EagleEye ESP32-CAM

EagleEye is an RTOS-based IP-camera foundation for the AI-Thinker ESP32-CAM.
The firmware uses PlatformIO, ESP-IDF, and FreeRTOS. Camera access, Wi-Fi,
HTTPS, recording, and status indication are separated so future AI workers can consume
camera frames without coupling inference to networking.

## The dashboard

Open the camera's address in a browser and log in. This is what you get:

![The dashboard: gauges and graphs next to the picture, with tabs for recordings, network and settings](docs/images/dashboard.gif)

*This is the real dashboard page, but not real footage: the car park and the cat
are drawn, and the numbers come from a stand-in for the camera, set close to what
the board measured. Nothing in the picture is detected by the camera. Stills:
[1920x1080](docs/images/dashboard-1920x1080.png),
[1280x720](docs/images/dashboard-1280x720.png).*

To use the camera with Frigate, see [docs/frigate.md](docs/frigate.md). To watch its
health with Prometheus, Grafana or Home Assistant, see
[docs/monitoring.md](docs/monitoring.md).

## Current capabilities and limits

- MJPEG live view at 320x240, 480x320, 640x480 or 800x600, at a frame rate and
  JPEG quality chosen on the dashboard. The default is 320x240 at 10 FPS.
- A stream for [Frigate](docs/frigate.md) and other recorders on a separate
  HTTP port. It is off by default, has its own password and is not encrypted.
- Up to two browser streams and two LAN streams at once, without blocking the
  console or the recorder.
- Continuous 10 FPS camera recording in one-minute encrypted clips, with
  oldest-first deletion when storage needs room.
- Recording and one live view at 10 FPS at the same time, at 800x600, as long as
  a picture stays below about 30 KB. How large it gets depends on the scene: see
  the table below. With two viewers all three drop to about 8 FPS.
- HTTPS web console protected by HTTP Basic authentication using the current
  Wi-Fi password. The HTTPS certificate and SD encryption key are unique to
  this device and stored in its NVS partition.
- Local HTTPS firmware upload with OTA rollback slots. Updates are pushed by a
  browser on the same IP subnet; the device does not fetch firmware remotely.
- Station-mode Wi-Fi with automatic retries. The protected `EagleEye-Setup`
  access point starts only when station connection fails during boot, and is
  shut off as soon as station Wi-Fi connects.
- A credential form saves Wi-Fi settings to NVS and restarts the device.
- Hostname `eagleeye-cam`; the station IP is logged after connection and the
  fallback AP is available at `192.168.4.1`.
- GPIO 4 controls the onboard white flash LED: connection indicator, off, or on.
- Health numbers for [Prometheus](docs/monitoring.md) at `/metrics`, behind the
  console login, and over MQTT with Home Assistant discovery. Both are off by
  default. `monitoring/` has a complete setup with alerts and a Grafana dashboard.
- Espressif TensorFlow Lite Micro is included and linked as the ML foundation.
  There is no model and no inference: the camera detects nothing by itself.
  Frigate can, on another computer.

Tested on a real board on 31 December 2026, including recording to an 8 GB SD
card, playing clips back, **Format SD** and deleting the oldest clips when space
runs out. That last one was tested by raising the limit, not by waiting until
7 GB were full. See
[docs/testing.md](docs/testing.md) for what was tested and how, and
[docs/baseline.md](docs/baseline.md) for the state before.

| | Before | Now |
| --- | ---: | ---: |
| Live view, 320x240 | 1.3 FPS | 10.1 FPS |
| `/stats` during a live view | no answer | answers |
| Free internal RAM, idle | 54,527 | 116,835 |
| Lowest free internal RAM, one viewer | 24,400 | 74,008 |

Recording and showing 800x600 at the highest quality, with one viewer and a plain
scene of about 29 KB per picture:

| | Before | Now |
| --- | ---: | ---: |
| Recording | 4.4 FPS | 10.0 FPS |
| Live view | 7.4 FPS | 9.9 FPS |
| CPU load, both cores | 99.8 % | 82 % |
| Longest gap when an old clip is deleted | 4.7 s | 0.4 s |
| Free internal RAM | 99,263 | 86,815 |
| Largest free block | 47,104 | 47,104 |
| Lowest free internal RAM | 63,548 | 64,196 |
| Free PSRAM | 3.37 MB | 3.53 MB |

"Before" had the live view set to 20 FPS, "Now" to 10. Two viewers lower the
smallest free internal RAM to 56,000 bytes, and a separate run that included an
update reached 48,040.

A scene with more detail makes larger pictures, and those take longer to encrypt
and to write. The quality slider makes up for it:

| Quality on the dashboard | Picture | Recording | Live view |
| ---: | ---: | ---: | ---: |
| 100 % | 43 KB | 6.4 FPS | 7.2 FPS |
| 94 % | 37 KB | 7.8 FPS | 8.6 FPS |
| 88 % | 34 KB | 9.0 FPS | 7.9 FPS |
| 75 % | 28 KB | 10.0 FPS | 9.7 FPS |

Known limit: the console answers one request at a time. A client that finishes
the TLS handshake, sends half a request and then stops makes the others wait for
up to 5 seconds. Streams that are open and the recorder have their own tasks.

The SD card is mounted without auto-formatting. The browser's **Format SD Card**
button initializes an unformatted card or explicitly erases and reformats an
existing one. Footage uses an AES-128-GCM encrypted
frame container (`.EEC`), so clips are not directly playable if the card is
removed. The AES key is held in the device's NVS, so removing only the card
does not provide the key. NVS is not encrypted by this build; someone who can
extract the ESP32 flash can recover the SD key, Wi-Fi password, and TLS private
key. This protects a card removed by itself, not a stolen or physically
accessed camera.

WAN access is restricted in firmware: DHCP stays active so the router can
maintain the lease, while an inactive AP network interface is kept as the
default route sink. Off-subnet traffic, including DNS requests to the router,
has no usable route. IPv6 is disabled, and HTTPS handlers accept peers only
from the directly connected local subnet. The setup AP has no upstream
connection. Keep a DHCP reservation for the camera so its address remains
stable. Cross-subnet access is not configured.

HTTPS uses a per-device self-signed certificate. Browsers will show a trust
warning until the certificate is accepted or installed as trusted. The
certificate includes the station IP available when it is first created; reserve
that IP in the router before provisioning. Re-entering Wi-Fi credentials
regenerates the certificate for the new address.

## Architecture

| Area | Source | Responsibility |
| --- | --- | --- |
| Startup | `src/main.cpp` | Initialize NVS and the LED task, then start Wi-Fi, camera, and HTTP services. |
| Wi-Fi | `src/wifi_service.cpp` | Station/setup AP lifecycle, saved credentials, same-subnet checks, and WAN-route removal. |
| Camera | `src/camera_service.cpp` | AI-Thinker pin mapping, camera start and stop, resolution table. |
| Frame hub | `src/frame_hub.cpp` | The one task that takes pictures, and the pool the recorder and viewers borrow them from. |
| Streams | `src/mjpeg_stream.cpp` | One task per viewer: live view, LAN stream, clip playback. |
| LAN stream | `src/lan_stream.cpp` | The optional plain-HTTP port for Frigate. |
| Settings | `src/device_settings.cpp`, `src/flash_led.cpp` | Saved picture, stream and LED settings. |
| Dashboard | `web/index.html`, `scripts/embed_dashboard.py` | One page, compressed into the firmware at build time. |
| Pure logic | `components/eagle_core/` | Rules and formats without ESP-IDF, tested on a PC. |
| Recording | `src/sd_recording.cpp`, `src/clip_crypto.cpp` | Non-destructive FAT mounting, one-minute AES-GCM clips, and oldest-first loop retention. |
| HTTPS and OTA | `src/app_httpd.cpp` | Authenticated console, local-subnet authorization, telemetry, encrypted stream playback, format control, and OTA image validation with rollback. |
| HTTPS server | `src/https_server.cpp` | TLS for ESP-IDF's web server, with a handshake that blocks nobody. |
| TLS memory | `src/tls_memory.cpp` | Keeps the TLS send buffer in fast internal memory. |
| TLS identity | `src/tls_identity.cpp` | Per-device self-signed ECDSA certificate and key stored in NVS. |
| ML foundation | `src/ml_service.cpp` | TensorFlow Lite Micro integration point; model selection is deferred. |
| Public interfaces | `include/` | Service contracts shared by startup and consumers. |
| Local components | `components/` | Vendored camera and JPEG-decoder dependencies. |
| Build configuration | `platformio.ini`, `CMakeLists.txt`, `main/CMakeLists.txt` | PlatformIO environment and ESP-IDF component registration. |
| Board configuration | `sdkconfig.defaults`, `partitions.csv` | PSRAM, flash settings, and flash layout. |

Only the frame hub talks to the camera. Everything else calls
`frame_hub_acquire()` and gives the picture back with `frame_hub_release()`. The
pool has seven slots in PSRAM; a future inference task should copy what it needs
and release quickly.

The recorder uses SDMMC 1-bit mode and stores clips under `/sdcard/recordings`
as `RECxxxxxx.EEC`. The encrypted frame format uses AES-128-GCM with a
device-specific key persisted in NVS; each JPEG frame is authenticated and
encrypted before it is written. The web console decrypts a clip in RAM and
plays it as MJPEG over HTTPS. The SD card itself has a FAT32 filesystem so it
can be mounted for explicit formatting and capacity checks, but its recordings
are encrypted. An interrupted `.TMP` file is discarded at boot. Formatting
erases all card contents, not only recordings.

### How it works: recording and live view at the same time

Every picture is encrypted twice: once for the browser and once for the SD card.
That was the bottleneck, and most of it was memory, not arithmetic. The board has
4 MB of usable PSRAM, which is slow, and about 300 KB of internal memory, which
is fast. Encrypting 32 KB where it lies in PSRAM took 28 to 43 ms. Copying it in
4 KB steps to internal memory and encrypting it there takes about 22 ms, and gives
exactly the same bytes. The recorder does this in `src/clip_crypto.cpp`, and
`src/tls_memory.cpp` does the same for the browser connection.

Three smaller things helped. The firmware is built for speed instead of for
debugging. The recorder has the same priority as a live view, so neither
starves the other. And the camera offers half as many pictures again as anybody
needs, so a picture that comes late can be replaced by the next one.

### How it works: a silent visitor cannot block the console

One task answers all console requests. ESP-IDF's own HTTPS server does the whole
TLS handshake in that task as soon as somebody connects, and waits for each
answer. A client that connected and said nothing made everybody else wait.
Browsers do that without meaning harm: they open spare connections.

`src/https_server.cpp` does the handshake in steps. The server already watches all
its connections and wakes up when one has data. Each time, the handshake goes as
far as that data allows, and then the server goes back to the others. A silent
client costs one connection slot and a few bytes. When the slots run out, the
connection that was unused for longest is closed.

To get there it steps in front of one function inside ESP-IDF, with the linker
option `--wrap`. That function is not part of the public interface, so check this
file first when you update ESP-IDF.

### How it works: the time in a clip

Each picture in a clip has a number: its place in time, in steps of a tenth of a
second. If the recorder misses pictures, the numbers skip: 1, 2, 5, 6. The player
shows each picture at its own time, so a minute of recording plays for a minute.

Playing a clip while the board is recording is too much for 10 FPS at the highest
quality. The player then skips pictures instead of slowing down. In a test, a
one-minute clip took 61.5 seconds and showed 6.5 pictures per second. Without
skipping, it took 91 seconds. Clips from older firmware still play, but if pictures
were missed when they were recorded, they play too fast: the time was not stored.

### How it works: the dashboard

The page is one file, `web/index.html`, with its styles and script inside. A
build step compresses it from 42 KB to about 14 KB and stores it in flash. It
loads nothing from the internet, so it also works offline.

Every two seconds the page asks for `/stats`, a small JSON reply, and fills in
the numbers. It pauses while its tab is hidden. The picture is a plain `<img>`
pointing at `/stream`. The camera has no clock and no internet access to get the
time, so the page sends the browser's time once; clips are dated with it.

The form of each number follows what it is for. A load or a temperature has a
top end, so it gets a gauge. Memory is a part of a whole, so it gets a bar, with
a white tick at the most that was ever in use. Frame rate, latency and frame
size matter over time, so they get graphs. The board stores no history: the
page remembers the last two minutes of `/stats` replies, and reloading it starts
the graphs again. Green is normal, amber means look, red means wrong or
recording.

The board serves two browser streams at once. When you open a clip, the page
first closes its live picture, and the board needs a moment to free that place.
If the clip is refused, the page tries again for a few seconds.

On a wide screen everything is drawn on a 1920x1080 frame and scaled as one. A
phone gets one scrolling column ([screenshot](docs/images/dashboard-phone.png),
also with drawn footage).

## Dependencies and build

The project is pinned to PlatformIO Espressif32 platform 9.0.0 and uses its
ESP-IDF 6.1.1 framework package. Project-level components include:

- Espressif `esp32-camera` v2.2.0 in `components/esp32-camera`.
- Espressif `esp_jpeg` v1.3.2 in `components/esp_jpeg`.
- Espressif `esp-tflite-micro` v1.4.4, declared in `main/idf_component.yml`.
- Espressif `mqtt` (ESP-MQTT) v1.2.0, declared in the same file.

No PlatformIO library-registry dependencies are required. PlatformIO still
downloads and manages the ESP-IDF framework, compiler, CMake/Ninja, and upload
tools on first build; the complete framework/toolchain is intentionally not
copied into this repository. Add future project components under
`components/` and register their dependencies in the ESP-IDF CMake files.

Create the ignored credentials header, set the home Wi-Fi details, and choose
a fallback AP password between 8 and 63 characters:

```sh
cp src/cred.h.example src/cred.h
# Edit src/cred.h; Git ignores this file.
pio run -e esp32cam
pio run -e esp32cam -t size
```

Serial logs include connection state and IP information, never Wi-Fi
passwords. Keep the ignored `src/cred.h` as a recovery default; the browser
credential form stores later changes in NVS. The setup AP password is private
configuration in that same ignored file. Wi-Fi requires WPA2 or stronger.

The authenticated board serves HTTPS on port 443. The dashboard, live stream,
and recording playback share that HTTPS origin so browsers do not need to trust
a second TLS listener on another port:

| URL | Result |
| --- | --- |
| `/` | Dashboard |
| `/stats` | Per-core and average CPU load, Wi-Fi, temperature, memory, camera, and storage telemetry JSON |
| `/metrics` | Health numbers in the Prometheus text format. Only while switched on |
| `/certificate.pem` | The camera's certificate, for programs that have to trust it |
| `/mqtt` | MQTT settings and state as JSON, without the password; `POST` changes them |
| `/logs` | Recent device log entries as JSON |
| `/logs.txt` | Recent device log entries as text |
| `/ota-status` | Running and next OTA partition state |
| `/snapshot.jpg`, `/capture` | One JPEG image |
| `/settings` | Picture, stream and LED settings as JSON; `POST` changes them |
| `/clips?before=N` | Finished clips, newest first |
| `POST /time` | Sets the clock from the browser |
| `http://CAMERA:8080/stream`, `/snapshot.jpg` | For Frigate. Only while switched on, with the stream password |
| `/stream?token=...` | Live multipart MJPEG stream |
| `/recording?seq=N&token=...` | Decrypted local playback of a stored clip |
| `POST /format` | Explicitly format the SD card after a browser confirmation |
| `PUT /update` | Accept an authenticated firmware `.bin` over local HTTPS |

### Direct LAN firmware update

From the repository root, build and upload the current firmware without using
the browser UI:

```sh
python3 scripts/ota_upload.py 192.168.10.177
```

The script prompts for the camera's Wi-Fi password, builds the `esp32cam`
environment, then sends `.pio/build/esp32cam/firmware.bin` to the device over
HTTPS. The firmware's self-signed certificate is not verified by this script;
the connection is encrypted, but the script does not authenticate the device's
identity. `pio run -t upload` remains the USB upload path.

### How it works: the version name

The dashboard shows which source the firmware was built from: `fe2a153` is that
commit, and `fe2a153+3c1a` is that commit with changes to it. Other changes give
other digits. `scripts/firmware_version.py` asks git before each build, and
`src/app_desc.c` puts the name into the firmware file.

### How it works: an update that cannot lock you out

The flash has two firmware slots. An update is written to the one that is not
running, and its checksum is verified before the board switches over. If the
upload is cut off or damaged, the board keeps running what it has.

New firmware starts on trial. It is confirmed when it has run for 20 seconds
with the camera and the recorder on, its console has started, and it is
reachable: it joined the Wi-Fi network, or somebody logged in through the setup
access point. If that has not happened after two minutes, the board restarts.
The bootloader sees that the firmware was never confirmed and starts the old
one. A crash during the trial has the same effect.

A missing camera or SD card does not undo an update, because the next update
can still get in. If your router is off for the whole trial, a good update is
undone too: install it again. The checksum finds damage, not forgery. Updates
are not signed, so anyone with the console password can install firmware.

The rule is in `components/eagle_core/include/update_trial.h`.

The page reports stream frame rate and latency, FreeRTOS CPU load, Wi-Fi
RSSI/channel, uptime, current and minimum internal RAM/PSRAM, largest internal
free block, last JPEG size, approximate ESP32 die temperature, and SD card
statistics. The temperature is an uncalibrated die trend, not an ambient sensor
reading.

## Flash layout

The partition table targets 4 MB flash:

| Name | Offset | Size | Purpose |
| --- | ---: | ---: | --- |
| `nvs` | `0x9000` | 20 KiB | Wi-Fi, picture and stream settings, SD key, and TLS identity |
| `otadata` | `0xE000` | 8 KiB | OTA slot selection and rollback state |
| `ota_0` | `0x10000` | 1728 KiB | First firmware slot |
| `ota_1` | `0x1C0000` | 1728 KiB | Second firmware slot |
| `fr` | `0x370000` | 128 KiB | Reserved face-recognition data |

The 4 MB layout leaves room for two firmware slots. The build must remain below
1728 KiB per image; models are expected to be supplied from SD storage.

## AI-Thinker GPIO budget

The camera and SD socket consume most of this board's exposed pins. This build
uses the SD socket in 1-bit mode so the onboard flash LED on GPIO4 remains
available as the status indicator.

| Function | GPIO pins |
| --- | --- |
| Camera data/control | 0, 5, 18, 19, 21, 22, 23, 25, 26, 27, 32, 34, 35, 36, 39 |
| SDMMC 1-bit | 2 (D0), 14 (CLK), 15 (CMD), 13 (DAT3, held high so the card stays in SD mode) |
| Onboard white flash/status LED | 4 |
| Spare header pins | 12 (strapping pin; use only with boot-level care) |
| UART0 | 1 (TX), 3 (RX); available only when serial logging/flashing is not needed |

GPIO34-39 are input-only. GPIO0, 2, 12, and 15 are ESP32 strapping pins and
external circuits must not force the wrong level during reset. GPIO16 is
reserved for PSRAM and is not a spare. In practical terms, expect one
boot-sensitive header pin (GPIO12), and the UART pair only if serial access can
be given up. GPIO13 is wired to the SD card and is free only without one.

TensorFlow Lite Micro provides an on-device inference runtime and includes
ESP-NN optimized kernels; it is a framework, not a ready-made recognition
feature. Espressif reports roughly 380 ms for its person-detection example on
classic ESP32 at 240 MHz, so model choice and low inference rates will matter.
The project intentionally has no model yet. [Espressif TFLite Micro component](https://components.espressif.com/components/espressif/esp-tflite-micro)

## Wiring and flashing

The AI-Thinker ESP32-CAM has no built-in USB connector. Connect a 3.3 V-logic
USB-to-UART adapter:

| Adapter | ESP32-CAM |
| --- | --- |
| TX | U0R / GPIO3 (RX) |
| RX | U0T / GPIO1 (TX) |
| GND | GND |
| 5 V power | 5V |

Use a stable 5 V supply capable of powering the camera; connect grounds. Do not
connect the adapter's 3.3 V output to the board's 5 V input. To enter download
mode, connect GPIO0 to GND and reset or power-cycle the board:

```sh
pio device list
pio run -e esp32cam -t upload --upload-port /dev/ttyUSB0
```

Replace `/dev/ttyUSB0` with the port reported by `pio device list` (for
example, `/dev/ttyACM0`). Disconnect GPIO0 from GND and reset the board after
upload. View startup logs with:

```sh
pio device monitor -e esp32cam
```

### The camera stays dead after it gets power

On a programmer board whose USB chip drives GPIO0, the ESP32-CAM can start in
download mode instead of running the firmware: no Wi-Fi, and nothing on the serial
line. The chip reads GPIO0 once, at power-up, and the USB chip can still be holding
it low then. This was measured on a board with a CH340: after such a start the
chip's strapping register showed GPIO0 low, and GPIO0 followed the CH340's DTR line.
The firmware cannot prevent it, because it has not started yet.

Press the reset button on the ESP32-CAM to start it. For permanent use, take the
camera off the programmer and power it through its 5V and GND pins, so that nothing
is connected to GPIO0. That setup has not been tested here.

Linux normally supplies USB serial drivers in the kernel. If the adapter does
not appear, identify its USB-UART chip (commonly CH340 or CP210x) and install
the matching driver for the host OS. This host detects a CH340 adapter at
`/dev/ttyUSB0`; whether it is wired to the camera board must be confirmed.
