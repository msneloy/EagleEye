"""/metrics, as Prometheus sees it."""
import ssl
import time
import urllib.error
import urllib.request

import pytest
from prometheus_client.parser import text_string_to_metric_families


@pytest.fixture
def metrics(console):
    """A function that scrapes the board; /metrics is switched on for the test."""
    before = console.settings()["metrics"]
    assert console.post("/settings", data={"metrics": 1}).status_code == 200

    def scrape():
        reply = console.get("/metrics")
        assert reply.status_code == 200
        return {(sample.name, *sorted(sample.labels.items())): (family.type, sample.value)
                for family in text_string_to_metric_families(reply.text) for sample in family.samples}

    yield scrape
    console.post("/settings", data={"metrics": int(before)})


@pytest.fixture
def metrics_off(console):
    before = console.settings()["metrics"]
    assert console.post("/settings", data={"metrics": 0}).status_code == 200
    yield
    console.post("/settings", data={"metrics": int(before)})


@pytest.mark.parametrize("path", ["/metrics", "/certificate.pem", "/mqtt"])
def test_needs_the_login(console, metrics, path):
    assert console.get(path, login=None).status_code == 401
    assert console.get(path, login=("admin", "wrong password")).status_code == 401


def test_is_off_when_switched_off(console, metrics_off):
    assert console.get("/metrics", login=None).status_code == 401
    reply = console.get("/metrics")
    assert reply.status_code == 404
    assert "eagleeye_" not in reply.text


def test_says_which_format_it_is(console, metrics):
    reply = console.get("/metrics")
    assert reply.headers["Content-Type"] == "text/plain; version=0.0.4"


def test_values_are_sane(console, metrics):
    first = metrics()
    time.sleep(3)
    second = metrics()
    assert first.keys() == second.keys(), "the set of time series must not change between scrapes"
    assert len(first) < 50, "too many time series for one small device"

    def value(name, **labels):
        return second[(name, *sorted(labels.items()))][1]

    uptime = value("eagleeye_uptime_seconds") - first[("eagleeye_uptime_seconds",)][1]
    assert 3 <= uptime < 10
    counters = {key: number for key, (kind, number) in second.items() if kind == "counter"}
    assert len(counters) >= 9
    for key, number in counters.items():
        assert number >= first[key][1] >= 0, key
    for core in "01":
        idle = (value("eagleeye_cpu_idle_seconds_total", core=core)
                - first[("eagleeye_cpu_idle_seconds_total", ("core", core))][1])
        assert 0 <= idle <= uptime + 0.1

    assert 0 < value("eagleeye_heap_min_free_bytes") <= value("eagleeye_heap_free_bytes") < 520_000
    assert 0 < value("eagleeye_heap_largest_free_block_bytes") <= value("eagleeye_heap_free_bytes")
    assert 0 < value("eagleeye_psram_free_bytes") < 4 << 20
    assert -100 < value("eagleeye_wifi_rssi_dbm") < 0
    assert 0 < value("eagleeye_chip_temperature_celsius") < 110
    version = console.stats()["version"]
    assert value("eagleeye_build_info", version=version, partition=console.stats()["partition"]) == 1


@pytest.mark.camera
def test_counts_pictures(metrics, camera):
    before = metrics()[("eagleeye_camera_frames_captured_total",)][1]
    time.sleep(5)
    after = metrics()
    assert after[("eagleeye_camera_frames_captured_total",)][1] - before > 5
    assert after[("eagleeye_camera_frame_rate",)][1] > 1


def test_prometheus_can_trust_the_certificate(console, metrics, tmp_path):
    """With full checking and only the downloaded certificate, as `ca_file` does it."""
    file = tmp_path / "eagleeye.pem"
    file.write_text(console.get("/certificate.pem").text)
    context = ssl.create_default_context(cafile=str(file))
    with pytest.raises(urllib.error.HTTPError) as refused:  # no login: but the connection was trusted
        urllib.request.urlopen(f"{console.base}/metrics", context=context, timeout=15)
    assert refused.value.code == 401
