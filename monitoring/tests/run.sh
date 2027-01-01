#!/usr/bin/env bash
# Checks everything in monitoring/ that can be checked without a camera.
# Needs Podman or Docker, and Python.
set -euo pipefail
cd "$(dirname "$0")/.."
engine=$(command -v podman || command -v docker)

# Work on a copy, with the example secrets in place of real ones.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
chmod 755 "$work"
cp -r prometheus.yml rules tests "$work"
mkdir "$work/secrets" "$work/targets"
for example in secrets/*.example targets/*.example; do cp "$example" "$work/${example%.example}"; done
promtool() {
  echo "== promtool $*"
  "$engine" run --rm -i --security-opt label=disable -v "$work:/work" -w /work --entrypoint promtool \
    docker.io/prom/prometheus:v3.17.0 "$@"
}

python3 tests/check_dashboard.py "$work/dashboard_queries.yml"
promtool check config prometheus.yml
promtool check rules rules/eagleeye.yml dashboard_queries.yml
promtool test rules tests/eagleeye_test.yml
promtool check metrics < tests/metrics.prom
echo "== amtool check-config"
"$engine" run --rm --security-opt label=disable -v "$PWD/alertmanager.yml:/a.yml:ro" --entrypoint amtool \
  docker.io/prom/alertmanager:v0.35.1 check-config /a.yml
echo "== inhibition"
tests/inhibition.sh
