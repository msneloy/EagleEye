#!/usr/bin/env python3
"""Checks that the dashboard and the alert rules fit the firmware.

Every metric they name has to be in metrics.prom, which a real board wrote. A
renamed metric would otherwise only show as a graph that stays empty, or as an
alert that never fires. Writes all the dashboard's queries as a rule file to the
path given, for promtool to check their syntax.
"""
import json
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
dashboard = json.loads((HERE.parent / "grafana/dashboards/eagleeye.json").read_text())
rules = (HERE.parent / "rules/eagleeye.yml").read_text()
known = set(re.findall(r"^# TYPE (\w+)", (HERE / "metrics.prom").read_text(), re.M))

panels = dashboard["panels"]
assert len({panel["id"] for panel in panels}) == len(panels), "two panels have the same id"
for panel in panels:
    assert panel["title"] and panel["description"], f"panel {panel['id']} needs a title and a description"
    assert panel["datasource"]["uid"] == "prometheus", f"{panel['title']}: not the provisioned data source"
assert [variable["name"] for variable in dashboard["templating"]["list"]] == ["device"]

queries = [target["expr"] for panel in panels for target in panel["targets"]]
queries += [annotation["expr"] for annotation in dashboard["annotations"]["list"]]
for query in queries:
    assert 'device="$device"' in query, f"shows all cameras at once: {query}"
# Not the name of the job or of an alert, which are in quotes.
code = re.sub(r'"[^"]*"|#.*', "", "\n".join(queries + re.findall(r"expr:.*(?:\n {10}.*)*", rules)))
used = set(re.findall(r"\beagleeye_\w+", code))
assert used <= known, f"the camera has no such metric: {sorted(used - known)}"

lines = ["groups:", "  - name: dashboard", "    rules:"]
for number, query in enumerate(queries):
    query = re.sub(r"\$__(rate_interval|range)", "1m", query)
    lines += [f"      - record: dashboard:query{number}", f"        expr: {json.dumps(query)}"]
pathlib.Path(sys.argv[1]).write_text("\n".join(lines) + "\n")
print(f"{len(panels)} panels, {len(queries)} queries, {len(used)} of the camera's {len(known)} metrics used")
