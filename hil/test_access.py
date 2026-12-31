"""Nothing answers without the login, and other websites cannot use it."""
import socket

import pytest

READ = ["/", "/stats", "/settings", "/clips", "/ota-status", "/snapshot.jpg", "/capture"]
CHANGE = [("POST", "/settings"), ("POST", "/format"), ("POST", "/credentials"), ("POST", "/time"), ("PUT", "/update")]


@pytest.mark.parametrize("path", READ)
@pytest.mark.parametrize("login", [None, ("admin", "wrong")], ids=["no-login", "wrong-password"])
def test_reading_needs_the_login(console, path, login):
    reply = console.get(path, login=login)
    assert reply.status_code == 401
    assert reply.headers["WWW-Authenticate"].startswith("Basic")


@pytest.mark.parametrize("method,path", CHANGE)
def test_changing_needs_the_login(console, method, path):
    assert console.request(method, path, login=None).status_code == 401


# /format is left out: if this check ever broke, the test would erase the card.
@pytest.mark.parametrize("path", ["/settings", "/time"])
def test_other_websites_cannot_send_changes(console, path):
    # The browser adds this header itself; a page cannot forge it.
    reply = console.post(path, data={"fps": 10}, headers={"Sec-Fetch-Site": "cross-site"})
    assert reply.status_code == 403


@pytest.mark.parametrize("token", ["", "?token=", "?token=0123456789"])
def test_console_stream_needs_its_token(console, token):
    assert console.get("/stream" + token, login=None).status_code in (401, 403)


def test_lan_port_is_closed_when_switched_off(console, lan_closed):
    with pytest.raises(ConnectionRefusedError):
        socket.create_connection((console.host, lan_closed), timeout=5)
