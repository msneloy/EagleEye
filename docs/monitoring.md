# Monitoring EagleEye

The camera reports its own health in two ways: a `/metrics` page that Prometheus
reads, and MQTT messages that Home Assistant understands. Both are off until you
switch them on in the dashboard's **Monitor** tab. `monitoring/` holds everything
on the other side: Prometheus, Alertmanager, Grafana, Mosquitto and Home Assistant.

```
                 scrape every 15 s, HTTPS + login          alerts
  EagleEye  <------------------------------- Prometheus --------> Alertmanager
     |                                           ^                     |
     | MQTT, every 60 s                          | PromQL              | webhook
     v                                           |                     v
  Mosquitto -----> Home Assistant             Grafana             notify.py --> desktop
```

Only health numbers leave the camera this way: no pictures. And the camera
detects nothing. TensorFlow Lite Micro is linked into the firmware, but has no
model.

Tested on 1 January 2027 with a real board, Prometheus 3.17.0, Alertmanager
0.35.1, Grafana 13.4.1, Mosquitto 2.0.23 and Home Assistant 2026.12.4, in Podman
on Fedora.

![Grafana with the numbers of the real board](images/monitoring-grafana.png)

## Set it up

You need Python and Podman with `podman-compose`. (The files are plain Compose
files and should work with Docker, but that was not tested.)

1. In the dashboard, open **Monitor** and tick **Prometheus metrics**.
2. Start the programs:

   ```sh
   cd monitoring
   ./setup.py 192.168.1.50      # your camera's address; asks for its password
   podman-compose up -d
   python3 notify/notify.py     # leave it running; notify/ has a systemd unit for it
   ```

   `setup.py` writes the camera's password and certificate, and passwords it makes
   up, to `secrets/`. Git ignores that folder except for the `.example` files.
3. For MQTT, fill in the **Monitor** tab: `mqtt://` and your computer's address,
   the user `eagleeye` and the password in `secrets/mqtt_password`. Your firewall
   has to let port 1883 in from the local network; Fedora Workstation's does.
4. In Home Assistant (<http://127.0.0.1:8123>), add the **MQTT** integration with
   the broker `127.0.0.1` and the same user and password. The camera appears by
   itself.

| Program | Address |
| --- | --- |
| Grafana | <http://127.0.0.1:3000> |
| Prometheus | <http://127.0.0.1:9090> |
| Alertmanager | <http://127.0.0.1:9093> |
| Home Assistant | <http://127.0.0.1:8123> |

All of them answer only on the computer itself. Mosquitto's port 1883 is the
exception, because the camera has to reach it.

For a second camera, add a block to `targets/eagleeye.yml` and its certificate
below the first in `secrets/eagleeye.pem`. The **Camera** menu in Grafana then
lists both. Prometheus uses one password for all of them; a camera with another
one needs a job of its own in `prometheus.yml`. Only one camera was tested.

## Prometheus

### How it works: pull and push

With **push**, a device sends its numbers to a server whenever it likes. With
**pull**, the server asks the device for them. Prometheus pulls, and that has
two effects:

- The camera needs to know nothing about Prometheus: no address, no password, no
  retries. It answers a web request, as it does for the dashboard.
- Silence means something. Prometheus knows when it asked, so no answer is a
  fact that it writes down (`up` = 0). If a pushing device goes quiet, somebody
  has to notice that nothing came.

Pull needs the server to reach the device. Here both are on one local network, so
it can. MQTT is the push half of this project, and its Last Will (below) is how
it solves the silence problem.

### How it works: a scrape

A **scrape** is one request for `/metrics`. Every 15 seconds Prometheus sends
`GET /metrics` with the login, and the camera answers with plain text, one line
per number:

```
# HELP eagleeye_stream_clients Video streams being sent.
# TYPE eagleeye_stream_clients gauge
eagleeye_stream_clients{kind="console"} 1
eagleeye_stream_clients{kind="lan"} 0
```

Prometheus adds the time and stores it. The camera keeps no history; it only says
what is true now. In the firmware, `src/health.cpp` collects the numbers and
`MetricsWriter` in `components/eagle_core` writes the text into a fixed buffer.

Setting up an HTTPS connection takes the board 1 to 2 seconds of work, and a
scrape on an open one 35 to 80 milliseconds. Prometheus keeps its connection
open, so it pays the long price only once.

![The camera as a target in Prometheus](images/monitoring-targets.png)

### How it works: gauges and counters

A **gauge** is a value that goes up and down: free memory, temperature, signal.
You look at it directly.

A **counter** counts events since the start and only goes up: pictures taken,
clips saved. Its value alone says little. What you want is how fast it grows.

Why not send "errors since the last scrape" instead? Because then every scrape
matters. Lose one, and its errors are gone. Have two programs scrape, and each
gets half. With a counter a lost scrape costs nothing: the next one includes it.
For the same reason a counter must never go down, except to 0 when the board
restarts, which Prometheus recognizes.

The processor load shows the difference. `/stats` gives a percentage, which needs
a period to measure it over. `/metrics` gives `eagleeye_cpu_idle_seconds_total`,
the time each core has had nothing to do. The reader picks the period.

### How it works: PromQL and `rate()`

PromQL is the language for asking Prometheus questions. `rate(x[5m])` takes a
counter's samples of the last five minutes and returns the average growth *per
second*. When a value is lower than the one before, `rate()` takes it for a
restart and counts on from 0.

```
rate(eagleeye_camera_frames_captured_total[1m])      # pictures per second
1 - rate(eagleeye_cpu_idle_seconds_total[1m])        # load, from 0 to 1
```

The period should cover at least four scrapes, so 1 minute here. Use `rate()`
only on counters: on a gauge, every fall would look like a restart.

### How it works: labels

A label splits one metric into several: `eagleeye_stream_clients{kind="lan"}`.
Prometheus stores a separate **time series** for every combination of label
values, and each one costs it memory.

Two labels with 10 values each make 100 series. A label whose values never stop
changing, such as a clip number or a client's address, makes new series for ever.
That is called a cardinality explosion, and it is the usual way to bring
Prometheus down. So the camera's labels are few and fixed, and one board sends 28
series in total.

Text goes into labels too, on a metric that is always 1:
`eagleeye_build_info{version="dd03560",partition="ota_1"} 1`. The version
changes only with an update, so that stays cheap.

### The metrics

| Metric | Type | Meaning |
| --- | --- | --- |
| `eagleeye_build_info{version,partition}` | gauge | Firmware and its update slot; always 1 |
| `eagleeye_boot_info{reason}` | gauge | Why the chip last started; always 1 |
| `eagleeye_ota_info{state}` | gauge | State of the running update slot; always 1 |
| `eagleeye_uptime_seconds` | gauge | Time since the start |
| `eagleeye_cpu_idle_seconds_total{core}` | counter | Time each core had nothing to do |
| `eagleeye_chip_temperature_celsius` | gauge | Uncalibrated: a trend, not a measurement |
| `eagleeye_wifi_rssi_dbm` | gauge | Signal strength |
| `eagleeye_wifi_reconnects_total` | counter | Times Wi-Fi came back after it was lost |
| `eagleeye_heap_free_bytes` | gauge | Free internal RAM |
| `eagleeye_heap_largest_free_block_bytes` | gauge | Largest piece that can be allocated |
| `eagleeye_heap_min_free_bytes` | gauge | Least that was ever free |
| `eagleeye_psram_free_bytes` | gauge | Free external RAM |
| `eagleeye_camera_ready` | gauge | 1 while the sensor works |
| `eagleeye_camera_frame_rate` | gauge | Pictures per second, over 5 seconds |
| `eagleeye_camera_frames_captured_total` | counter | Pictures taken |
| `eagleeye_camera_frames_dropped_total` | counter | Pictures for which no buffer was free |
| `eagleeye_camera_capture_errors_total` | counter | Times the camera gave no picture |
| `eagleeye_stream_clients{kind}` | gauge | Streams to a browser, an NVR, and of recorded clips |
| `eagleeye_sd_mounted` | gauge | 1 while a card is in use |
| `eagleeye_sd_size_bytes`, `eagleeye_sd_free_bytes` | gauge | Left out without a card |
| `eagleeye_clips_recorded_total` | counter | Clips saved |
| `eagleeye_clips_deleted_total` | counter | Oldest clips deleted to make room |
| `eagleeye_recording_failures_total{stage}` | counter | Pictures or clips that could not be encrypted or written |

The camera takes 15 pictures a second and hands the recorder and each stream the
10 they want, so a frame rate of 15 is right.

### Trusting the camera's certificate

The camera signs its own certificate, so no authority vouches for it, and
Prometheus would refuse the connection. There are two ways around that:

- **`ca_file` (used here).** Prometheus gets a copy of the camera's certificate and
  trusts exactly that one. Nobody else has the private key for it, so an impostor
  is refused. `setup.py` fetches it, or use **Download certificate** in the
  **Monitor** tab.
- **`insecure_skip_verify: true`.** Prometheus accepts any certificate. The
  connection is still encrypted, but you don't know to whom. Another device that
  takes over the camera's address gets the login with the next scrape, and with
  it the whole camera, as it is the console's password.

The first copy has to come from somewhere. `setup.py` takes the one the camera
shows, and prints its fingerprint for you to compare with the browser's.

After new Wi-Fi details the camera makes a new certificate. Run `setup.py` again
then. The certificate holds the camera's IP address, so that has to stay the same:
reserve it in the router.

## Alerts

| Alert | When | For |
| --- | --- | --- |
| `EagleEyeDown` | The camera does not answer | 1 min |
| `EagleEyeLowHeap` | Less than 25 KB of internal RAM free, or no piece above 12 KB | 5 min |
| `EagleEyeSdAlmostFull` | Less than 60 MB free on the card | 5 min |
| `EagleEyeNotRecording` | No clip saved for 5 minutes, unless there was no card all day | 5 min |
| `EagleEyeWeakWifi` | Below -80 dBm, averaged over 5 minutes | 10 min |
| `EagleEyeCaptureErrors` | More than 0.02 a second, about one a minute | 5 min |
| `EagleEyeRebooted` | Uptime started again within 10 minutes; names the reason | at once |

`EagleEyeSdAlmostFull` is not "90 % full". The recorder fills the card on purpose
and deletes the oldest clips to keep 80 MB free, so a full card is its normal
state. Below 60 MB means the deleting has stopped working.

### How it works: from pending to firing

Every 15 seconds Prometheus evaluates each rule. A rule is a question, such as
`up{job="eagleeye"} == 0`, and an answer means trouble:

1. No answer: the alert is **inactive**.
2. An answer: it is **pending**. Nobody is told yet.
3. Still one after the time in `for:`: it is **firing**, and goes to Alertmanager.
4. No answer any more: inactive again, and Alertmanager is told it is **resolved**.
   One evaluation without an answer also sends a pending alert back to the start.

`for:` is the difference between a useful alert and one you learn to ignore. A
lost scrape happens; four in a row are a problem. The price is the delay.

### How it works: what Alertmanager adds

Prometheus says what is wrong, again and again, to whoever is configured.
Alertmanager turns that into as few messages as possible:

- **Grouping.** Alerts of one camera arrive as one message (`group_by: [device]`).
- **Inhibition.** While `EagleEyeDown` is firing, that camera's other alerts are
  held back. They add nothing: unplugged says it all.
- **Repeating.** It reminds you every 4 hours, not every 15 seconds.
- **Silences.** You can mute an alert for a while, for example during repairs.
- **Routing.** It picks the receiver. Here there is one: `notify/notify.py`, a
  small web server on your computer that calls `notify-send`. It runs outside the
  containers because only your own session may put something on your screen.

### A real outage

On 1 January 2027 the camera was unplugged while everything was running:

| Time | What happened |
| --- | --- |
| 18:50:15 | The first scrape without an answer: `up` is 0 |
| 18:50:27 | `EagleEyeDown` is pending |
| 18:50:52 | The broker gives up on the camera and publishes its Last Will, `offline` |
| 18:51:26 | The alert is firing, and the notification appears on the desktop |
| 19:05:30 | Power is back, and the camera answers again |
| 19:05:41 | The alert is resolved |

![EagleEyeDown is pending](images/monitoring-alert-pending.png)

![EagleEyeDown is firing](images/monitoring-alert-firing.png)

![The notification on the desktop](images/monitoring-notification.png)

In Home Assistant every sensor became unavailable:

![Home Assistant while the camera has no power](images/monitoring-home-assistant-offline.png)

The camera did not start by itself when it got its power back. Its USB programmer
board held GPIO0 low, so the chip waited in download mode until it was reset over USB
(see the [README](../README.md#the-camera-stays-dead-after-it-gets-power)). That is
why the last boot reason below is `watchdog`.

Afterwards, in Grafana. The dashed blue lines before the outage are restarts for
tests. The write failures are real: the SD card had begun to fail at 18:42, and
was taken out during the outage.

![The outage in Grafana](images/monitoring-outage.png)

## MQTT and Home Assistant

MQTT is a push protocol with a middleman, the **broker**. The camera publishes
messages under a **topic**, which looks like a path, and the broker passes them to
everybody who subscribed to it. Neither side knows the other.

| Topic | Message | When |
| --- | --- | --- |
| `eagleeye/<MAC>/state` | All the numbers as one JSON object | Every 60 s, or what you set |
| `eagleeye/<MAC>/availability` | `online` or `offline` | When it changes |
| `homeassistant/sensor/eagleeye_<MAC>/<name>/config` | What a sensor is called and how to read it | On each connection |

The JSON has the same numbers as `/metrics`, except that the processor load is a
percentage since the last message: Home Assistant has no `rate()`.

![The camera and its sensors in Home Assistant](images/monitoring-home-assistant.png)

### How it works: retained messages

A broker normally passes a message on and forgets it, so whoever subscribes later
has missed it. With the **retain** flag it keeps the last message of that topic
and gives it to every new subscriber at once.

The discovery messages are retained. So Home Assistant finds the camera again
after its own restart, without waiting for the camera to repeat itself. The
camera publishes them on each connection, in case the broker lost them.

### How it works: Last Will

A device that loses its power cannot say goodbye. So it leaves a **Last Will** with
the broker when it connects: "if I disappear, publish `offline` under this topic
for me". The broker does so when the connection breaks, or when nothing was heard
for one and a half times the keep-alive time. That is 30 seconds here, so it takes
up to 45.

When MQTT is switched off on the dashboard, the camera ends the connection
properly. Then the will is not used, so it publishes `offline` itself first.

### How it works: discovery

Home Assistant reads everything under `homeassistant/`. A discovery message
describes one sensor: its name, its unit, and the template that takes its value out
of the JSON. Every sensor carries the same device, so they appear as one. Its
`unique_id` is made from the chip's MAC address and never changes, so a renamed
camera keeps its history.

`state_class` tells it how to keep statistics: `measurement` for a gauge, and
`total_increasing` for a counter, where a drop means a restart.

### When the broker is down

The camera tries again after 2, 4, 8 and so on up to 120 seconds. The connection
has a task of its own with a lower priority than the streams and the recorder, so
those don't notice. The **Monitor** tab shows what is wrong.

Saving the MQTT settings turns the camera off for about a second, because writing
to flash while it runs can hang the chip. If the old broker does not answer, the
console can also stand still for up to 8 seconds while it lets go of it.

### Encryption

`mqtt://` is not encrypted: the broker's password and the numbers cross your
network as they are. Use a password that opens nothing else. `setup.py` makes one.

`mqtts://` is encrypted and needs the CA certificate that signed the broker's. The
camera refuses to save it without one, rather than connect to just anybody. It was
tested with a broker on port 8883: the right CA worked, a wrong CA and a
certificate for another address were refused. The camera does not check the dates
in a certificate, because it may not know what time it is.

The broker must be on the camera's own subnet, and its address should be an IP
address: the firmware has no route to anywhere else, which includes DNS.

## What it costs the camera

Internal RAM in bytes, recording at 10 FPS all the time, 800x600 at the highest
quality with pictures of 21 to 24 KB:

| | Free, average | Free, lowest | Largest block | Least ever |
| --- | ---: | ---: | ---: | ---: |
| Before, nobody watching | 107,915 | 102,779 | 47,104 | 74,188 |
| Now, both off | 104,501 | 101,595 | 47,104 | 63,952 |
| MQTT on, without Prometheus | 107,005 | 103,311 | 47,104 | 63,952 |
| MQTT on, Prometheus connected | 98,479 | 91,935 | 47,104 | 63,952 |
| Before, browser and NVR stream | 77,827 | 73,259 | 47,104 | 63,424 |
| Now, browser, NVR stream, Prometheus and MQTT | 66,923 | 54,283 | 47,104 | 49,528 |
| **Now, browser, Frigate, Prometheus and MQTT** | 66,416 | 62,295 | 47,104 | 53,936 |

Free memory moves by several thousand bytes from second to second, so small
differences mean nothing. What does show is the HTTPS connection that Prometheus
keeps open: 8 to 10 KB. MQTT needs next to nothing in internal RAM, because its
stack and buffers are in the external one (about 9 KB there).

"Least ever" counts from the last start, which was an update for most rows. The
NVR stream was read by a script, for four minutes; the last row is Frigate 0.18
itself, for half a minute. Free PSRAM stayed above 3.3 MB.

With everything running, the recorder got 9.9 to 10.2 pictures a second, the
browser 9.8 to 9.9 and the script 10.0, and the cores were 69 to 85 % busy.

That holds for pictures of up to about 25 KB. When the scene changed during the
Frigate test and they grew to 46 KB, both cores were full, and the recorder and the
browser fell to about 4 a second. Large pictures slow the camera down without
monitoring too (see the table in the [README](../README.md)), and a scrape is 50
milliseconds of work every 15 seconds. But the two were not compared at that size
with monitoring off. The quality slider is the remedy.

## Testing

`monitoring/tests/run.sh` checks the files without a camera, and GitHub runs it on
every push:

- `promtool check config`, `check rules`, and `check metrics` on an answer that a
  real board gave.
- `promtool test rules`: each alert gets a made-up history and must be pending,
  firing and silent at the right times.
- Every metric in the rules and the dashboard must exist in the real answer.
- Inhibition, which `promtool` cannot test, with a real Alertmanager.

The text and the JSON that the camera builds are covered by the host tests, and
the real board by `hil/test_metrics.py` and `hil/test_mqtt.py`. See
[testing.md](testing.md).
