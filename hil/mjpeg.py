"""Reads pictures from a multipart MJPEG reply the way a strict client would."""


def pictures(reply, count):
    """Yields `count` JPEGs, each checked against its Content-Length."""
    raw = reply.raw

    def line():
        text = raw.readline()
        assert text, "the stream ended early"
        return text.rstrip(b"\r\n")

    for _ in range(count):
        while (text := line()) != b"--frame":
            assert text == b"", f"expected a boundary, got {text[:40]!r}"
        headers = {}
        while text := line():
            name, value = text.split(b":", 1)
            headers[name.lower()] = value.strip()
        length = int(headers[b"content-length"])
        jpeg = raw.read(length)
        assert len(jpeg) == length
        yield jpeg


def check_jpeg(data):
    assert data[:2] == b"\xff\xd8", "no JPEG start marker"
    assert data[-2:] == b"\xff\xd9", "no JPEG end marker"
