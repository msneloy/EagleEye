# Baseline before the Frigate, dashboard and test work

Measured by hand on 31 December 2026 on the real AI-Thinker ESP32-CAM
(ESP32-D0WDQ6-V3, OV2640, 4 MB flash, 8 MB PSRAM of which 4 MB is mapped). The
firmware was the build already on the board: `6771851-dirty`, built 8 December.
Later numbers are compared with these.

| Check | Result |
| --- | --- |
| Boot | Reaches `Camera services started` 8.8 s after power-on, Wi-Fi included |
| Console without credentials | `401` on `/` and `/stats` |
| Console page | 22,300 bytes, 3.7 s to load |
| `/capture` | A valid 320x240 JPEG of 6.1 kB, 2.2 s |
| Live view | Works, but slow: 1.3 frames/s over 15 s, longest gap 2.5 s |
| `/stats` while the live view is open | **Times out.** The server handles one request at a time, and a stream never finishes |
| Recording | **Not testable.** The SD card did not answer: `sdmmc_card_init failed (0x107)` |
| OTA page | `/ota-status` answers: running `ota_1`, state 2 (valid), next `ota_0` |

| Internal RAM (bytes) | Free | Largest block | Lowest since boot |
| --- | ---: | ---: | ---: |
| Idle, 75 s after boot | 54,527 | 45,056 | 31,052 |
| After one 15 s live view | 54,191 | 45,056 | 24,400 |

PSRAM: 4,160,224 bytes free, lowest 4,160,088.

The slow live view had two causes. Wi-Fi power save let the radio sleep, so a
ping to the camera took 196 ms on average (2 ms to the router from the same
computer). Each frame was also sent as nine small writes.
