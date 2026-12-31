"""The plain-HTTP port that Frigate and go2rtc read."""
import pytest

from mjpeg import check_jpeg, pictures

pytestmark = [pytest.mark.lan, pytest.mark.camera]


@pytest.mark.parametrize("path", ["/stream", "/snapshot.jpg"])
def test_needs_the_stream_login(lan, camera, path):
    assert lan.get(path, login=None).status_code == 401
    assert lan.get(path, login=(lan.login[0], "wrong")).status_code == 401


def test_console_login_does_not_work_here(console, lan, camera):
    # Accepting it would invite people to send the Wi-Fi password unencrypted.
    assert lan.login[1] != console.login[1]
    assert lan.get("/snapshot.jpg", login=console.login).status_code == 401


def test_console_pages_are_not_served_here(lan, camera):
    for path in ("/", "/stats", "/settings"):
        assert lan.get(path).status_code == 404


def test_snapshot(lan, camera):
    reply = lan.get("/snapshot.jpg")
    assert reply.status_code == 200
    check_jpeg(reply.content)


def test_stream_delivers_the_chosen_resolution(console, lan, camera):
    settings = console.settings()
    width, height = map(int, settings["resolutions"][settings["resolution"]].split("x"))
    with lan.get("/stream", stream=True) as reply:
        assert reply.status_code == 200
        for jpeg in pictures(reply, 5):
            check_jpeg(jpeg)
            start = jpeg.index(b"\xff\xc0")  # the JPEG header block with the picture size
            assert int.from_bytes(jpeg[start + 7:start + 9]) == width
            assert int.from_bytes(jpeg[start + 5:start + 7]) == height
