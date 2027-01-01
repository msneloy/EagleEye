#!/usr/bin/env python3
"""Fills in secrets/ and targets/ for one camera.

    ./setup.py 192.168.1.50

Safe to run again, for example when the camera has a new certificate: it keeps
the Grafana and MQTT passwords it made before. Asks for the console password, or
takes it from EAGLEEYE_PASSWORD.
"""
import argparse
import getpass
import hashlib
import os
import pathlib
import secrets
import shutil
import ssl
import subprocess

HERE = pathlib.Path(__file__).resolve().parent
SECRETS = HERE / "secrets"
MOSQUITTO = "docker.io/library/eclipse-mosquitto:2.0.23"


def write(path, text, mode=0o600):
    path.unlink(missing_ok=True)
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode), "w") as file:
        file.write(text)


def keep_or_make(name):
    path = SECRETS / name
    if not path.exists():
        write(path, secrets.token_hex(16))
    return path.read_text()


def hash_for_mosquitto(password):
    """Mosquitto stores only a hash, and its own tool makes it."""
    engine = shutil.which("podman") or shutil.which("docker")
    script = 'umask 077; touch /tmp/p; mosquitto_passwd -b /tmp/p eagleeye "$(cat)" && cat /tmp/p'
    return subprocess.run([engine, "run", "--rm", "-i", MOSQUITTO, "sh", "-c", script], input=password,
                          check=True, capture_output=True, text=True).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("address", help="the camera's IP address")
    parser.add_argument("--device", default="eagleeye", help="what to call it in Grafana and in alerts")
    parser.add_argument("--port", type=int, default=443)
    options = parser.parse_args()

    # The camera shows its certificate in every TLS handshake. Nothing can vouch
    # for it this first time. So compare the fingerprint with the one the browser
    # shows, or use the file from the dashboard (Monitor tab) in its place.
    certificate = ssl.get_server_certificate((options.address, options.port), timeout=20)
    fingerprint = hashlib.sha256(ssl.PEM_cert_to_DER_cert(certificate)).hexdigest().upper()
    print("Certificate SHA-256:", ":".join(fingerprint[i:i + 2] for i in range(0, 64, 2)))
    write(SECRETS / "eagleeye.pem", certificate)

    write(SECRETS / "eagleeye_password",
          os.environ.get("EAGLEEYE_PASSWORD") or getpass.getpass("Console password of the camera: "))
    keep_or_make("grafana_password")
    # Only a hash, and Mosquitto does not run as you: others may read this one.
    write(SECRETS / "mosquitto_passwords", hash_for_mosquitto(keep_or_make("mqtt_password")))
    os.chmod(SECRETS / "mosquitto_passwords", 0o644)

    write(HERE / "targets" / "eagleeye.yml",
          f'- targets: ["{options.address}:{options.port}"]\n  labels:\n    device: {options.device}\n')
    print("Ready. Now start the stack: podman-compose up -d")
    print("and the notifier:           python3 notify/notify.py")
    print("For the camera's MQTT: mqtt://THIS_COMPUTER:1883, user eagleeye, password in secrets/mqtt_password")


if __name__ == "__main__":
    main()
