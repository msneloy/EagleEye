"""Shared setup for the hardware-in-the-loop (HIL) tests: a real board on the network.

A *fixture* prepares something a test needs. A test asks for it by naming it as
a parameter: `def test_x(console): ...`. Code after `yield` puts things back.

    EAGLEEYE_PASSWORD=... pytest hil --host 192.168.1.50

The password is read from the environment so that it does not end up in the
shell history or in the report.
"""
import os

import pytest
import requests


class Console:
    """The HTTPS console. The certificate is self-signed, so it is not checked."""

    def __init__(self, host, password):
        self.host = host
        self.base = f"https://{host}"
        self.login = ("admin", password)
        # One connection for all requests: a TLS handshake takes the board a second.
        self.session = requests.Session()
        self.session.trust_env = False  # no login from ~/.netrc

    def request(self, method, path, login=True, **kwargs):
        kwargs.setdefault("timeout", 10)
        return self.session.request(method, self.base + path, verify=False,
                                    auth=self.login if login is True else (login or None), **kwargs)

    def get(self, path, **kwargs):
        return self.request("GET", path, **kwargs)

    def post(self, path, **kwargs):
        return self.request("POST", path, **kwargs)

    def stats(self):
        reply = self.get("/stats")
        reply.raise_for_status()
        return reply.json()

    def settings(self):
        reply = self.get("/settings")
        reply.raise_for_status()
        return reply.json()


class Lan:
    """The plain-HTTP stream port."""

    def __init__(self, host, settings):
        self.base = f"http://{host}:{settings['lan_port']}"
        self.login = (settings["stream_user"], settings["stream_password"])

    def get(self, path, login=True, **kwargs):
        kwargs.setdefault("timeout", 10)
        return requests.get(self.base + path, auth=self.login if login is True else (login or None), **kwargs)


def pytest_addoption(parser):
    group = parser.getgroup("eagleeye", "EagleEye hardware-in-the-loop")
    group.addoption("--host", default=os.environ.get("EAGLEEYE_HOST", "eagleeye-cam"),
                    help="address of the board (default: %(default)s)")
    group.addoption("--broker", help="address of an MQTT broker that the board can reach, for the MQTT tests")
    group.addoption("--firmware", help="firmware.bin to install for the test that restarts the board")


@pytest.fixture(scope="session")
def console(request):
    password = os.environ.get("EAGLEEYE_PASSWORD")
    if not password:
        pytest.skip("set EAGLEEYE_PASSWORD to the console password")
    client = Console(request.config.getoption("--host"), password)
    try:
        reply = client.get("/stats")
    except requests.RequestException as error:
        pytest.skip(f"no board at {client.host}: {type(error).__name__}")
    if reply.status_code == 401:
        pytest.exit("the board refused EAGLEEYE_PASSWORD", returncode=1)
    return client


@pytest.fixture
def camera(console):
    if not console.stats()["camera_ready"]:
        pytest.skip("the board's camera is offline")


@pytest.fixture(scope="module")
def lan(console):
    """The LAN port, open for all tests in one file and back to its old setting after."""
    before = console.settings()
    assert console.post("/settings", data={"lan": 1}).status_code == 200
    yield Lan(console.host, before)
    console.post("/settings", data={"lan": int(before["lan"])})


@pytest.fixture
def lan_closed(console):
    before = console.settings()
    assert console.post("/settings", data={"lan": 0}).status_code == 200
    yield before["lan_port"]
    console.post("/settings", data={"lan": int(before["lan"])})
