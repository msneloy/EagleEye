"""Status, dashboard, settings and pictures over HTTPS."""
import re
import socket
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


# A known bug, kept as a test. strict=True turns an unexpected pass into a
# failure, so whoever fixes the bug is told to remove this mark.
@pytest.mark.xfail(strict=True, reason="a silent client blocks the console: "
                   "https://github.com/msneloy/EagleEye/issues/2")
def test_silent_client_does_not_block_others(console):
    console.stats()  # opens our own connection first
    console.session.close()
    with socket.create_connection((console.host, 443)):
        time.sleep(0.3)
        started = time.monotonic()
        console.get("/stats", timeout=30)
        assert time.monotonic() - started < 3  # about 1 without the silent client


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
