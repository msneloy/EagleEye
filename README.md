# EagleEye ESP32-CAM

EagleEye is an RTOS-based IP-camera foundation for the AI-Thinker ESP32-CAM.
The firmware uses PlatformIO, ESP-IDF, and FreeRTOS. Camera access, Wi-Fi,
HTTPS, recording, and status indication are separated so future AI workers can consume
camera frames without coupling inference to networking.

## Current capabilities and limits

- QVGA JPEG camera capture and an MJPEG live view.
- Continuous 10 FPS camera recording in one-minute encrypted clips, with
  oldest-first deletion when storage needs room.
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
- GPIO 4 controls the onboard white flash LED as the connection indicator.
- Espressif TensorFlow Lite Micro is included and linked as the ML foundation.
  No detection model or inference task is selected yet.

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
| Camera | `src/camera_service.cpp` | AI-Thinker pin mapping, QVGA JPEG setup, and frame acquire/return interface. |
| Recording | `src/sd_recording.cpp` | Non-destructive FAT mounting, one-minute AES-GCM clips, and oldest-first loop retention. |
| HTTPS and OTA | `src/app_httpd.cpp` | Authenticated console, local-subnet authorization, telemetry, encrypted stream playback, format control, and OTA image validation with rollback. |
| TLS identity | `src/tls_identity.cpp` | Per-device self-signed ECDSA certificate and key stored in NVS. |
| ML foundation | `src/ml_service.cpp` | TensorFlow Lite Micro integration point; model selection is deferred. |
| Public interfaces | `include/` | Service contracts shared by startup and consumers. |
| Local components | `components/` | Vendored camera and JPEG-decoder dependencies. |
| Build configuration | `platformio.ini`, `CMakeLists.txt`, `main/CMakeLists.txt` | PlatformIO environment and ESP-IDF component registration. |
| Board configuration | `sdkconfig.defaults`, `partitions.csv` | PSRAM, flash settings, and flash layout. |

`camera_service_get_frame()` gives the caller ownership of a camera frame;
every successful acquisition must be paired promptly with
`camera_service_return_frame()`. The driver has two PSRAM frame buffers. A
future inference task should account for this shared, limited buffer pool and
avoid holding frames while waiting on network or model operations.

The live and recorded MJPEG handlers stream synchronously. Keep to one video
stream at a time; a long playback holds the dedicated video server socket.

The recorder uses SDMMC 1-bit mode and stores clips under `/sdcard/recordings`
as `RECxxxxxx.EEC`. The encrypted frame format uses AES-128-GCM with a
device-specific key persisted in NVS; each JPEG frame is authenticated and
encrypted before it is written. The web console decrypts a clip in RAM and
plays it as MJPEG over HTTPS. The SD card itself has a FAT32 filesystem so it
can be mounted for explicit formatting and capacity checks, but its recordings
are encrypted. An interrupted `.TMP` file is discarded at boot. Formatting
erases all card contents, not only recordings.

The storage tile shows card model, formatted capacity, free space, recording
data rate, clip count, and a link to the latest clip. The rate is the encrypted
recording data rate, not the card bus's peak benchmark throughput.

## Dependencies and build

The project is pinned to PlatformIO Espressif32 platform 9.0.0 and uses its
ESP-IDF 6.1.1 framework package. Project-level components include:

- Espressif `esp32-camera` v2.2.0 in `components/esp32-camera`.
- Espressif `esp_jpeg` v1.3.2 in `components/esp_jpeg`.
- Espressif `esp-tflite-micro` v1.4.4, declared in `main/idf_component.yml`.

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
| `/` | Flight-deck page, telemetry, card controls, Wi-Fi setup, and OTA upload |
| `/stats` | Per-core and average CPU load, Wi-Fi, temperature, memory, camera, and storage telemetry JSON |
| `/logs` | Recent device log entries as JSON |
| `/logs.txt` | Recent device log entries as text |
| `/ota-status` | Running and next OTA partition state |
| `/capture` | One JPEG image |
| `:443/stream?token=...` | Live multipart MJPEG stream |
| `:443/recording?seq=N&token=...` | Decrypted local playback of a stored clip |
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

The page reports stream frame rate and JPEG payload bandwidth, FreeRTOS CPU
load, Wi-Fi RSSI/channel, uptime, current and minimum internal RAM/PSRAM,
largest internal free block, last JPEG size, approximate ESP32 die temperature,
and SD card statistics. The temperature is an uncalibrated die trend, not an
ambient sensor reading. Bandwidth excludes HTTP, TLS, TCP, and Wi-Fi overhead.

## Flash layout

The partition table targets 4 MB flash:

| Name | Offset | Size | Purpose |
| --- | ---: | ---: | --- |
| `nvs` | `0x9000` | 20 KiB | Wi-Fi settings, SD key, and TLS identity |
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
| SDMMC 1-bit | 2 (D0), 14 (CLK), 15 (CMD) |
| Onboard white flash/status LED | 4 |
| Spare header pins | 13 (usable digital I/O); 12 (strapping pin; use only with boot-level care) |
| UART0 | 1 (TX), 3 (RX); available only when serial logging/flashing is not needed |

GPIO34-39 are input-only. GPIO0, 2, 12, and 15 are ESP32 strapping pins and
external circuits must not force the wrong level during reset. GPIO16 is
reserved for PSRAM and is not a spare. In practical terms, expect one clean
general-purpose header pin (GPIO13), one boot-sensitive option (GPIO12), and
the UART pair only if serial access can be given up.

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

Linux normally supplies USB serial drivers in the kernel. If the adapter does
not appear, identify its USB-UART chip (commonly CH340 or CP210x) and install
the matching driver for the host OS. This host detects a CH340 adapter at
`/dev/ttyUSB0`; whether it is wired to the camera board must be confirmed.
