"""MQTT and Home Assistant discovery, against a real broker.

    EAGLEEYE_MQTT_PASSWORD=... pytest hil --host 192.168.1.50 --broker 192.168.1.5

The broker of monitoring/ will do. Its address has to be one the board can
reach, so not 127.0.0.1. The restart test also needs --firmware: installing it
is the only way to restart a board over the network.
"""
import json
import os
import queue
import time

import pytest
import requests

mqtt = pytest.importorskip("paho.mqtt.client")


class Listener:
    """Subscribes to everything the camera says."""

    def __init__(self, host, user, password):
        self.messages = queue.Queue()
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        self.client.username_pw_set(user, password)
        self.client.on_message = lambda _client, _data, message: self.messages.put(message)
        self.client.connect(host, 1883)
        self.client.loop_start()

    def subscribe(self, topic):
        self.client.subscribe(topic, qos=1)

    def wait_for(self, wanted, seconds):
        """The first message for which wanted(message) is true."""
        end = time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            try:
                message = self.messages.get(timeout=left)
            except queue.Empty:
                break
            if wanted(message):
                return message
        pytest.fail(f"no such message within {seconds} s")

    def close(self):
        self.client.disconnect()
        self.client.loop_stop()


def wait_until_online(console, seconds=40):
    end = time.monotonic() + seconds
    while (state := console.get("/mqtt").json())["state"] != "online":
        assert time.monotonic() < end, state
        time.sleep(1)


@pytest.fixture(scope="module")
def broker(request):
    host = request.config.getoption("--broker")
    password = os.environ.get("EAGLEEYE_MQTT_PASSWORD")
    if not host or not password:
        pytest.skip("needs --broker and EAGLEEYE_MQTT_PASSWORD")
    return host, "eagleeye", password


@pytest.fixture(scope="module")
def publishing(console, broker):
    """The board publishes to the test broker every 10 seconds."""
    host, user, password = broker
    before = console.get("/mqtt").json()
    url = f"mqtt://{host}:1883"
    if before["url"] not in ("", url) or before["user"] not in ("", user):
        # The board does not show its password, so the test could not put it back.
        pytest.skip(f"the board is set up for another broker: {before['url']}")
    reply = console.post("/mqtt", data={"enabled": 1, "url": url, "user": user, "password": password, "interval": 10},
                         timeout=30)
    assert reply.status_code == 200, reply.text
    wait_until_online(console)
    yield
    console.post("/mqtt", data={key: int(before[key]) if key == "enabled" else before[key]
                                for key in ("enabled", "interval")}, timeout=30)


@pytest.fixture
def listener(broker, publishing):
    client = Listener(*broker)
    yield client
    client.close()


def discovery_messages(listener):
    """The retained ones, by unique_id."""
    listener.subscribe("homeassistant/+/+/+/config")
    found = {}
    first = listener.wait_for(lambda message: True, 10)
    end = time.monotonic() + 2
    while first is not None:
        body = json.loads(first.payload)
        if body["origin"]["name"] == "EagleEye":
            found[body["unique_id"]] = (first, body)
        try:
            first = listener.messages.get(timeout=max(0.01, end - time.monotonic()))
        except queue.Empty:
            first = None
    return found


def test_password_is_never_shown(console, publishing, broker):
    reply = console.get("/mqtt")
    assert reply.json()["password_set"] is True
    assert broker[2] not in reply.text


def test_discovery_describes_what_the_state_message_holds(listener):
    sensors = discovery_messages(listener)
    assert len(sensors) > 20
    assert len({body["device"]["identifiers"][0] for _, body in sensors.values()}) == 1, "one device"
    state_topic = {body["state_topic"] for _, body in sensors.values()}
    assert len(state_topic) == 1
    listener.subscribe(state_topic.pop())
    state = json.loads(listener.wait_for(lambda message: message.topic.endswith("/state"), 15).payload)
    for unique_id, (message, body) in sensors.items():
        assert message.retain, "Home Assistant must find it after its own restart"
        key = unique_id.split("_", 2)[2]
        assert key in state
        assert f"value_json.{key}" in body["value_template"]


def test_state_arrives_at_the_interval(listener):
    listener.subscribe("eagleeye/+/state")
    fresh = lambda message: not message.retain
    first = json.loads(listener.wait_for(fresh, 15).payload)
    second = json.loads(listener.wait_for(fresh, 15).payload)
    assert 8 <= second["uptime_seconds"] - first["uptime_seconds"] <= 13
    assert second["camera_frames_captured"] >= first["camera_frames_captured"]
    assert second["heap_free_bytes"] > 0
    assert 0 <= second["cpu_core0_percent"] <= 100


def test_says_offline_when_switched_off(console, listener):
    listener.subscribe("eagleeye/+/availability")
    listener.wait_for(lambda message: message.payload == b"online", 10)
    try:
        assert console.post("/mqtt", data={"enabled": 0}, timeout=30).status_code == 200
        listener.wait_for(lambda message: message.payload == b"offline", 10)
    finally:
        console.post("/mqtt", data={"enabled": 1}, timeout=30)
    listener.wait_for(lambda message: message.payload == b"online", 30)


def test_works_without_a_broker(console, publishing, broker):
    """An address where nobody answers: the console and the recorder do not care."""
    try:
        nobody = broker[0].rsplit(".", 1)[0] + ".254"
        assert console.post("/mqtt", data={"url": f"mqtt://{nobody}:1883"}, timeout=30).status_code == 200
        before = console.stats()
        slowest = 0
        for _ in range(12):
            started = time.monotonic()
            after = console.stats()
            slowest = max(slowest, time.monotonic() - started)
            time.sleep(1)
        assert after["mqtt"] == "connecting"
        assert slowest < 2
        assert after["captured"] - before["captured"] > 50 or not after["camera_ready"]
        assert after["sd_recording"] or not after["sd_mounted"]
    finally:
        console.post("/mqtt", data={"url": f"mqtt://{broker[0]}:1883"}, timeout=30)
    wait_until_online(console)


@pytest.mark.restart
def test_says_offline_when_the_board_restarts(request, console, listener):
    """The last will: the board cannot say goodbye, so the broker does it."""
    path = request.config.getoption("--firmware")
    if not path:
        pytest.skip("needs --firmware")
    listener.subscribe("eagleeye/+/availability")
    listener.wait_for(lambda message: message.payload == b"online", 10)
    with open(path, "rb") as firmware:
        reply = console.request("PUT", "/update", data=firmware.read(), timeout=180,
                                headers={"Content-Type": "application/octet-stream"})
    assert reply.status_code == 200, reply.text
    console.session.close()
    message = listener.wait_for(lambda message: message.payload == b"offline", 90)
    assert not message.retain  # it happened now, and is not an old message
    listener.wait_for(lambda message: message.payload == b"online", 90)
    # Leave the board with its new firmware confirmed: until then a restart undoes it.
    end = time.monotonic() + 60
    while time.monotonic() < end:
        try:
            if console.get("/ota-status").json()["ota_state"] == 2:
                return
        except requests.RequestException:
            pass
        time.sleep(2)
    pytest.fail("the installed firmware was not confirmed")
