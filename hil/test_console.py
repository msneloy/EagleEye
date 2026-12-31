"""Status, dashboard, settings and pictures over HTTPS."""
import re
import socket
import ssl
import time

import pytest

from mjpeg import check_jpeg, pictures


def test_status_has_what_the_dashboard_shows(console):
    stats = console.stats()
    for name in ("uptime_s", "internal_free", "largest_internal", "internal_min", "psram_free", "frames",
                 "error_count", "stream_token", "partition", "version", "clients", "sd_mounted", "camera_ready"):
        assert name in stats
    assert stats["internal_min"] <= stats["internal_free"] <= stats["internal_total"]


def test_enough_memory_is_left(console):
    stats = console.stats()
    # A TLS handshake needs about 17 KB in one piece.
    assert stats["largest_internal"] > 20_000
    assert stats["internal_min"] > 20_000


def test_dashboard_works_offline(console):
    reply = console.get("/")
    assert reply.status_code == 200
    assert reply.headers["Content-Encoding"] == "gzip"
    outside = re.findall(r"""(?:src|href)=["']?https?://[^"' >]+|url\(https?:[^)]+|@import""", reply.text)
    assert outside == []


@pytest.mark.parametrize("change", [{"resolution": 99}, {"quality": 1}, {"fps": 0}, {"fps": 21}, {"fps": "abc"},
                                    {"fps": -1}, {"led": 9}, {"lan": 2}], ids=str)
def test_bad_settings_are_refused_and_change_nothing(console, change):
    before = console.settings()
    assert console.post("/settings", data=change).status_code == 400
    assert console.settings() == before


@pytest.mark.camera
def test_snapshot(console, camera):
    reply = console.get("/snapshot.jpg")
    assert reply.status_code == 200
    assert reply.headers["Content-Type"] == "image/jpeg"
    check_jpeg(reply.content)


@pytest.mark.camera
def test_live_stream_and_status_at_the_same_time(console, camera):
    token = console.stats()["stream_token"]
    with console.get(f"/stream?token={token}", login=None, stream=True) as reply:
        assert reply.status_code == 200
        assert reply.headers["Content-Type"].startswith("multipart/x-mixed-replace")
        for jpeg in pictures(reply, 3):
            check_jpeg(jpeg)
        # The first firmware could not answer anything while it streamed.
        assert any(client["kind"] == "console" for client in console.stats()["clients"])


def client_hello():
    """The first message of a real TLS handshake, made without a network."""
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    outgoing = ssl.MemoryBIO()
    try:
        context.wrap_bio(ssl.MemoryBIO(), outgoing).do_handshake()
    except ssl.SSLWantReadError:
        pass  # it now waits for the server's answer
    return outgoing.read()


# Regression test for https://github.com/msneloy/EagleEye/issues/2: the first
# firmware made everybody wait for a client that did not finish its handshake.
@pytest.mark.parametrize("clients, sent", [
    pytest.param(1, 0.0, id="silent"),
    pytest.param(4, 0.0, id="four silent"),
    pytest.param(1, 0.5, id="half a message"),
    pytest.param(1, 1.0, id="no answer to the server"),
    pytest.param(3, 1.0, id="three without an answer"),
])
def test_unfinished_handshakes_do_not_block_others(console, clients, sent):
    hello = client_hello()
    console.stats()
    console.session.close()  # so that our request needs a new connection too
    waiting = [socket.create_connection((console.host, 443)) for _ in range(clients)]
    try:
        for connection in waiting:
            connection.sendall(hello[:int(len(hello) * sent)])
        time.sleep(0.3)
        started = time.monotonic()
        assert console.get("/stats", timeout=30).status_code == 200
        # About 1 s each for our handshake and the start of one that stops later.
        assert time.monotonic() - started < 3 + (clients if sent == 1 else 0)
    finally:
        for connection in waiting:
            connection.close()


def test_spare_connection_is_kept_and_blocks_nobody(console):
    """Browsers open connections ahead of time and use them later."""
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    with context.wrap_socket(socket.create_connection((console.host, 443), timeout=10)) as spare:
        started = time.monotonic()
        console.stats()
        assert time.monotonic() - started < 3
        spare.sendall(b"GET /stats HTTP/1.1\r\nHost: camera\r\n\r\n")
        assert spare.recv(1024).startswith(b"HTTP/1.1 401")


@pytest.mark.sdcard
def test_newest_clip_plays(console):
    stats = console.stats()
    if not stats["sd_mounted"]:
        pytest.skip("no SD card in the board")
    # A clip that a restart cut short can hold a single picture. Leave those out.
    clips = [clip for clip in console.get("/clips", timeout=20).json()["clips"] if clip["bytes"] > 200_000]
    if not clips:
        pytest.skip("no finished clip yet: wait a minute")
    path = f"/recording?seq={clips[0]['seq']}&token={stats['stream_token']}"
    with console.get(path, login=None, stream=True) as reply:
        assert reply.status_code == 200
        for jpeg in pictures(reply, 3):
            check_jpeg(jpeg)
