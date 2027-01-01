#!/usr/bin/env bash
# promtool cannot test inhibition, which is Alertmanager's part. So start the
# real thing with our configuration, hand it alerts, and ask which ones it holds
# back: EagleEyeDown silences its own camera's other alerts, and nobody else's.
set -euo pipefail
cd "$(dirname "$0")/.."
engine=$(command -v podman || command -v docker)
id=$("$engine" run -d --rm --security-opt label=disable -v "$PWD/alertmanager.yml:/config.yml:ro" \
  docker.io/prom/alertmanager:v0.35.1 --config.file=/config.yml --cluster.listen-address=)
trap '"$engine" stop -t 1 "$id" >/dev/null' EXIT
amtool() { "$engine" exec "$id" amtool --alertmanager.url=http://127.0.0.1:9093 "$@"; }

for _ in $(seq 50); do amtool alert query >/dev/null 2>&1 && break; sleep 0.2; done
amtool alert add EagleEyeDown device=one severity=critical
amtool alert add EagleEyeWeakWifi device=one severity=warning
amtool alert add EagleEyeWeakWifi device=two severity=warning
sleep 1
active=$(amtool alert query -o extended | grep -o 'alertname="[A-Za-z]*" device="[a-z]*"' | sort)
held=$(amtool alert query --inhibited -o extended | grep -o 'alertname="[A-Za-z]*" device="[a-z]*"' | sort)
echo "Sent on:"; echo "$active"; echo "Held back:"; echo "$held"
[[ $active == $'alertname="EagleEyeDown" device="one"\nalertname="EagleEyeWeakWifi" device="two"' ]]
[[ $held == *'alertname="EagleEyeWeakWifi" device="one"'* ]]
echo PASSED
