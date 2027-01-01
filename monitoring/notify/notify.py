#!/usr/bin/env python3
"""Shows Alertmanager's messages as desktop notifications.

Runs outside the containers, as you, because only your session can put
something on your screen:  python3 notify/notify.py
"""
import json
import subprocess
from http.server import BaseHTTPRequestHandler, HTTPServer

ADDRESS = ("127.0.0.1", 9095)
LARGEST = 1 << 20


def notification(alert):
    """notify-send's arguments for one alert."""
    firing = alert["status"] == "firing"
    note = alert.get("annotations", {})
    name = alert["labels"].get("alertname", "Alert")
    critical = firing and alert["labels"].get("severity") == "critical"
    title = f"{'FIRING' if firing else 'RESOLVED'}: {name}"
    summary = note.get("summary", "")
    body = f"{summary}\n{note.get('description', '')}" if firing else f"Was: {summary}"
    # After "--" nothing is taken for an option, whatever the alert says.
    return ["notify-send", "--app-name=EagleEye", f"--urgency={'critical' if critical else 'normal'}",
            f"--icon={'dialog-error' if critical else 'dialog-warning' if firing else 'dialog-information'}",
            "--", title, body.replace("&", "&amp;").replace("<", "&lt;")]


class Receiver(BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        if self.path != "/alerts" or not 0 < length <= LARGEST:
            return self.reply(400)
        try:
            for alert in json.loads(self.rfile.read(length))["alerts"]:
                command = notification(alert)
                print(command[-2], "|", command[-1].splitlines()[0], flush=True)
                subprocess.run(command, check=True, timeout=10)
        except (ValueError, KeyError, TypeError) as error:
            print("Not an Alertmanager message:", error, flush=True)
            return self.reply(400)
        except (OSError, subprocess.SubprocessError) as error:
            print("Could not notify:", error, flush=True)
            return self.reply(500)  # Alertmanager tries again
        self.reply(200)

    def reply(self, status):
        self.send_response(status)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *_):
        pass


if __name__ == "__main__":
    print("Waiting for alerts on http://%s:%d/alerts" % ADDRESS, flush=True)
    HTTPServer(ADDRESS, Receiver).serve_forever()
