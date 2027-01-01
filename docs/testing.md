# How EagleEye is tested

There are three sets of tests. Each one covers what the one before it cannot.

| Set | Runs on | What it covers | Command |
| --- | --- | --- | --- |
| Host | Your computer, and GitHub on every push | Rules and file formats | `./test/host/run.sh` |
| Board | The ESP32 itself | Encryption, update slots, camera, SD card | `pio test -e esp32cam` |
| Hardware in the loop (HIL) | Your computer, talking to the board | Logins, pages, streams | `pytest hil` |

GitHub also checks the files in `monitoring/` on every push, among them a test for
each alert rule: see [monitoring.md](monitoring.md#testing).

Results on 1 January 2027:

| Set | Passed | Skipped | Known bug |
| --- | ---: | ---: | ---: |
| Host | 102 | 0 | 0 |
| Board | 7 | 0 | 0 |
| HIL | 65 | 0 | 0 |

All sets ran on 1 January 2027. The SD card had failed earlier that day and worked
again after its power was cut. It has worn areas, so its tests show that the firmware
works, not that the card will last.

A card that stops answering was tested with a temporary firmware that cuts the line to
the card while recording. Within six seconds the console showed the error, and it kept
the number of clips instead of showing 0.

Updates were tested by hand over Wi-Fi: with a cut-off upload, random data, one
flipped bit, a 12 second pause halfway, the dashboard's **Install** button, and
a firmware changed so that it never joins the network.

**Format SD** was tested by hand, from the dashboard: an 8 GB card took 6.5
seconds and recording started again by itself.

Speed was measured with a script that opens live views and reads `/stats`: the
results are in the [README](../README.md). A clip was played to its end and timed
while the board was recording.

Not tested: a card that filled up by itself. The board test raises the limit of
what must stay free instead, because filling 7 GB takes too long.

## Host tests

They need CMake, a C++20 compiler and, the first time, a network connection to
fetch GoogleTest and a JSON parser. The report is `test/host/build/report.xml`, in
the JUnit format that CI systems read. GitHub keeps it with each run.

### How it works

The logic lives in `components/eagle_core`, and nothing in there uses ESP-IDF.
So the same files compile into the firmware and into a program for your computer:

| File | Decides |
| --- | --- |
| `clip_store` | Clip names and numbers, which clips to delete, the time of each picture, the bytes of the file format |
| `http_request` | Whether a login is right, whether a form value is valid |
| `json_writer` | The JSON the dashboard reads |
| `metrics_writer`, `health_metrics` | The text Prometheus reads |
| `mqtt_messages` | The MQTT topics and messages, and how long to wait before the next try |
| `frame_pacer` | Which pictures to skip to hold a frame rate |
| `update_trial` | When to confirm a new firmware and when to go back |

They run with two checkers on (AddressSanitizer and UndefinedBehaviorSanitizer),
which stop the test at the first read outside a buffer. On the board the same
mistake might go unnoticed.

### Why a mock exists

Deleting old clips needs a full SD card, and a test cannot wait for one to fill
up. `clip_make_room()` therefore does not know about SD cards. It asks a
`ClipStorage` for three things: free space, the list of clips, and to remove
one. The firmware passes in the real card. The tests pass in a stand-in:

- A **fake** is a small working version. `FakeCard` keeps clips in a map and
  frees space when one is removed. Use it to ask about the *result*: are the two
  oldest clips gone?
- A **mock** records the calls made to it and fails if they are not the expected
  ones. Use it to ask about the *behaviour*: when a delete fails, does the code
  stop, or does it go on deleting? `MockCard` can also report a broken card,
  which is hard to arrange with a real one.

## Board tests

```sh
pio test -e esp32cam --no-reset
```

`test/test_board` replaces the normal program with one that runs the tests and
prints the results over USB. It uses the real modules. It adds two short clips to
the SD card and deletes none of yours: for the test of a full card it makes empty
clips that are older than your oldest one, and the recorder deletes those.

This uploads over USB, so GPIO0 must be connected to GND first, as for any USB
upload. Without touching the board, build it, send it as an update, and only
listen on USB:

```sh
pio test -e esp32cam --without-uploading --without-testing     # build
pio test -e esp32cam --without-building --without-uploading --no-reset &
curl -k -u admin -T .pio/build/esp32cam/firmware.bin https://CAMERA/update
```

Without a cable, leave out the second command. The test program joins your Wi-Fi
and runs the console too, so the results are at `https://CAMERA/logs.txt`, in the
lines with `board_test`. They stay for 30 seconds after the last test. The whole
run takes about two minutes; if a test hangs, the board restarts after five.

Installed this way, the test program never confirms that it works. When it is
done, the ESP32 goes back to the firmware it ran before. That is the same
rollback that protects a bad update, so each run tests it as well.

## Hardware-in-the-loop tests

```sh
python3 -m venv .venv && .venv/bin/pip install -r hil/requirements.txt
EAGLEEYE_PASSWORD='console password' .venv/bin/pytest hil --host 192.168.1.50 --junitxml=hil/report.xml
```

They take a bit over a minute. They never format the card or change the Wi-Fi
details, and install firmware only when you ask for it (see below). Some open or
close the LAN stream port, and put it back afterwards; that interrupts Frigate for
a moment.

The MQTT tests are skipped unless there is a broker, such as the one in `monitoring/`.
Its address must be one the board can reach:

```sh
EAGLEEYE_MQTT_PASSWORD="$(cat monitoring/secrets/mqtt_password)" EAGLEEYE_PASSWORD='console password' \
  .venv/bin/pytest hil --host 192.168.1.50 --broker 192.168.1.5 --firmware .pio/build/esp32cam/firmware.bin
```

`--firmware` adds one test, which installs that file to restart the board. It checks
that the broker then says `offline` in the board's name.

### What a fixture is

A fixture prepares something a test needs. The test asks for it by naming it:

```python
def test_snapshot(lan, camera):
    reply = lan.get("/snapshot.jpg")
```

pytest sees the name `lan`, finds the function `lan` in `hil/conftest.py` and
runs it first. It opens the stream port and hands over a client. After the last
test in the file, the part after `yield` puts the old setting back, even when a
test failed. `camera` skips the test if the camera is offline. So the test
itself is only about the snapshot.

`scope` says how long a fixture's value is kept. `console` is made once for the
whole run, because each new HTTPS connection takes the board about a second.

### Known bugs

A test for a bug that is not fixed yet is marked `xfail(strict=True)`: it is
expected to fail. Once the bug is fixed the test passes, and `strict` turns that
into a failure, so the mark gets removed. There are none at the moment. The last one
was [issue 2](https://github.com/msneloy/EagleEye/issues/2), a silent client that
blocked the console; `test_unfinished_handshakes_do_not_block_others` now guards it.
