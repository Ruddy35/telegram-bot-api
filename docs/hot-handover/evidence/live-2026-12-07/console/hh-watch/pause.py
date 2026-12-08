#!/usr/bin/env python3
"""For each handover of an events file: the gap in received posts around the cut, and the poster's own send time.

Usage: pause.py <events-handover-....jsonl>
A long gap whose post was also slow to be sent by the poster (cloud Bot API sendMessage) is a delay of the poster,
not of the bot under test. Also lists failed requests by kind and error.
"""
import collections
import json
import re
import sys

evs = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
t0 = evs[0]["t"]
sends = {e["n"]: e for e in evs if e["ev"] == "p_send"}
first = {}
for e in evs:
    if e["ev"] == "upd" and e.get("kind") == "post":
        m = re.search(r"t=(\d+)", e.get("text", ""))
        if m and int(m.group(1)) / 1000 >= t0 and e["n"] not in first:
            first[e["n"]] = e
starts = {e["k"]: e["t"] for e in evs if e["ev"] == "handover_start"}
for sw in [e for e in evs if e["ev"] == "handover_switched"]:
    rows = []
    tt = starts.get(sw["k"], sw["t"])
    for n, s in sends.items():
        # the harness's window: posts sent from 1 s before to 5 s after the start of the handover
        if tt - 1.0 <= s["ts"] <= tt + 5.0 and n in first:
            rows.append((first[n]["t"] - s["ts"], s["lat"], n, first[n]["inst"]))
    if rows:
        worst = max(rows)
        print(f"handover {sw['k']} {sw['from']}->{sw['to']}: posts around the cut {len(rows)}, worst #{worst[2]} received by "
              f"{worst[3]} {worst[0]:.2f} s after the poster started it, the poster's own send took {worst[1]:.2f} s")
fails = collections.Counter((e["kind"], e.get("err", "")) for e in evs if e["ev"] == "req" and not e["ok"])
print("failed requests:", dict(fails))
