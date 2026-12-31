# Using EagleEye with Frigate

[Frigate](https://frigate.video) records cameras and finds people, animals and
objects in their pictures. EagleEye only sends it pictures: the camera itself
detects nothing.

![EagleEye in Frigate's live view](images/frigate-live.png)

*A real screenshot of Frigate, but the camera's picture was replaced with a drawing
to keep a private room out of it. Frigate did not detect the cat.*

Tested on 31 December 2026 with a real board and Frigate 0.18.4 (go2rtc
1.9.14) in a container. Live view and recording work, and the detector runs on
the pictures. No detected object was confirmed: nothing Frigate knows was in
front of the camera during the test.

## Set it up

1. On the dashboard, open **Network · Frigate** and tick **LAN stream port 8080**.
   It is off by default.
2. Choose the resolution and frame rate under **Settings**. 640x480 at 10
   pictures per second is what was tested.
3. Press **COPY** next to **Stream**. The copied address contains the password.
4. Put the password into Frigate's environment, for example in
   `docker-compose.yml`:

   ```yaml
   environment:
     FRIGATE_EAGLEEYE_PASSWORD: "the password from the copied address"
   ```

5. Use this `config.yml`, with your camera's address in place of
   `192.168.1.50`:

```yaml
mqtt:
  enabled: false

go2rtc:
  ffmpeg:
    # An HTTP MJPEG stream carries no timestamps, and ffmpeg then assumes 25
    # pictures per second. This makes it use the time each picture arrives.
    eagleeye: "-use_wallclock_as_timestamps 1 -fflags nobuffer -flags low_delay -i {input}"
  streams:
    eagleeye:
      - "ffmpeg:http://frigate:{FRIGATE_EAGLEEYE_PASSWORD}@192.168.1.50:8080/stream#input=eagleeye#video=h264"

# Runs on the processor. If you have a Coral or a GPU, use Frigate's settings for it.
detectors:
  ov:
    type: openvino
    device: CPU
model:
  width: 300
  height: 300
  input_tensor: nhwc
  input_pixel_format: bgr
  path: /openvino-model/ssdlite_mobilenet_v2.xml
  labelmap_path: /openvino-model/coco_91cl_bkgr.txt

cameras:
  eagleeye:
    ffmpeg:
      inputs:
        # From go2rtc, so the camera serves one stream however many things use it.
        - path: rtsp://127.0.0.1:8554/eagleeye
          input_args: preset-rtsp-restream
          roles: [detect, record]
    detect:
      enabled: true
      width: 320 # smaller than the recording: less work, and enough to find people
      height: 240
      fps: 5
    objects:
      track: [person, cat, dog]
    snapshots:
      enabled: true
    record:
      enabled: true
      continuous:
        days: 1
```

`detect` needs the same shape as the stream. For 480x320 use `width: 480`,
`height: 320`. The other resolutions are 4:3, like 320x240.

## What is and is not protected

- **The LAN stream is not encrypted.** Anyone who can watch your network's
  traffic can see the pictures and read the stream password. RTSP without TLS
  would be no different.
- So the stream has a password of its own, made at random by the camera. It opens
  nothing but `/stream` and `/snapshot.jpg`. The console password is your Wi-Fi
  password, and it is refused on this port.
- **NEW PASSWORD** on the dashboard replaces it and disconnects whoever uses the old one.
- The console stays on HTTPS with its own login and certificate.
- Only devices on the camera's own subnet are answered, as before.

## How it works

```
OV2640 ─► frame hub ─┬─► recorder ─► SD card (encrypted)
          (one copy   ├─► HTTPS :443  /stream ─► your browser
           in PSRAM)  └─► HTTP  :8080 /stream ─► go2rtc ─► Frigate
                                                 │          ├─ detect 320x240
                                                 └ MJPEG    └─ record 640x480
                                                   to H.264
```

1. One task takes pictures from the camera and puts each one in a small pool in
   PSRAM. The recorder and every viewer borrow the newest picture from there. A
   slow viewer skips pictures; it cannot hold up the recorder.
2. `/stream` is an HTTP reply that never ends. Each picture is sent as a small
   header (`--frame`, type, length) followed by a normal JPEG. That is all MJPEG is.
3. go2rtc, which is part of Frigate, keeps one connection to the camera and
   turns the JPEGs into H.264. Your computer does that work, not the ESP32.
4. Frigate reads the H.264 from go2rtc twice over: small and slow to look for
   objects, full size to record.

## Why MJPEG over HTTP, and not RTSP

| | (a) RTSP server on the ESP32 | (b) go2rtc reads HTTP MJPEG | (c) both |
| --- | --- | --- | --- |
| Extra RAM on the camera | RTSP sessions and RTP packets on top of the HTTP server | About 10 KB for each viewer (measured) | Both |
| Extra CPU on the camera | Cutting each JPEG into RTP packets | None: the JPEG is sent as it is | Both |
| CPU on the Frigate computer | Converts to H.264 | Converts to H.264 | Converts to H.264 |
| Viewers | Each one costs the camera a session | go2rtc connects once and shares | Mixed |
| Delay on the camera | Not measured | Usually 30 to 110 ms, taking the picture to sending it | – |
| Known trouble | JPEG over RTP is poorly supported; ffmpeg often cannot work out the size | Needs the timestamp option above | Both |

**Chosen: (b).** Frigate cannot record MJPEG as it is, whichever way it
arrives, so RTSP would cost the camera memory and save the computer nothing.
Column (a) comes from documentation and other people's reports; it was not
built or measured here.

**ONVIF** is not implemented. It lets recorders find and configure cameras, but
it hands them an RTSP address, which this camera does not have. It makes sense
only together with RTSP, as future work.

## Measured

On the board, Wi-Fi signal about -50 dBm. RAM is internal RAM in bytes.

| | Pictures/s | Free | Largest block | Lowest since boot |
| --- | --- | ---: | ---: | ---: |
| 320x240, nobody watching | – | 116,835 | 47,104 | 84,308 |
| 320x240, 1 browser | 10.1 | 106,471 | 47,104 | 74,008 |
| 320x240, 1 browser + 2 LAN clients | 10.1 / 10.1 / 10.1 | 91,475 | 47,104 | 62,164 |
| 640x480, Frigate | 10 | 109,343 | 47,104 | 77,092 |
| 640x480, Frigate + 1 browser, 45 s | 9.9 / 9.2 | 98,979 | 47,104 | 66,292 |

PSRAM never fell below 3.6 MB free. These figures were taken without an SD card.

With the recorder running as well, at 320x240 and the lowest JPEG quality:
Frigate and two browsers got 9.8 to 10 pictures per second each, and the recorder
kept its 10. Free RAM was 75,727 bytes, never below 62,292. PSRAM never fell
below 3.4 MB.

After the camera restarts or the port is closed and opened again, Frigate
reconnects by itself. That took about 35 seconds.

## If something is wrong

| You see | Reason |
| --- | --- |
| Frigate shows about 2 fps and "poor" | The `input=eagleeye` template is missing |
| `Invalid substitution found` | `{input}` belongs in the `go2rtc: ffmpeg:` section, with single braces |
| `401` | Wrong stream password. The console login does not work on this port |
| `503` | Two LAN clients are already connected, which is the limit |
