#!/usr/bin/env python3
"""Reads primary-log.txt and says what it proves about each primary connection.

    tools/primary-report.py [~/.IronMX/primary-log.txt] [--hours 24]

It only reads. The log holds counts, no names or addresses.
"""
import argparse
import os
import re
import statistics
from datetime import datetime

parser = argparse.ArgumentParser()
parser.add_argument("log", nargs="?", default="~/.IronMX/primary-log.txt")
parser.add_argument("--hours", type=float, default=24)
options = parser.parse_args()

sessions, searches, channels = [], {"primary": [], "secondary": []}, {"primary": [], "secondary": []}
with open(os.path.expanduser(options.log), encoding="utf-8", errors="replace") as log:
    for row in log:
        try:
            at = datetime.strptime(row[:19], "%Y-%m-%d %H:%M:%S")
        except ValueError:
            continue
        text = row[21:].strip()
        if text.startswith("Started."):
            sessions.append({"start": at, "rows": [], "events": [], "files": {"Download": 0, "Upload": 0}, "end": "", "odd": ""})
        found = re.match(r"Own search as a (\w+): (\d+) files", text)
        if found:
            searches[found[1]].append(int(found[2]))
        found = re.match(r"Channel list as a (\w+): (\d+) channels", text)
        if found:
            channels[found[1]].append(int(found[2]))
        if not sessions:
            continue
        now = sessions[-1]
        found = re.match(r"After (\d+) s: (\d+) links \((\d+) tried, (\d+) made, (\d+) lost\), (\d+) guests, (\d+) known", text)
        if found:
            row = dict(zip(("seconds", "links", "tried", "made", "lost", "guests", "known"), map(int, found.groups())))
            for name, pattern in (("malformed", r"malformed (\d+)"), ("relayed", r"Relayed (\d+)"), ("seen", r"Searches seen (\d+)"),
                                  ("in", r"Bytes in (\d+)"), ("out", r"Bytes in \d+, out (\d+)"), ("program", r"program (\d+) MB")):
                value = re.search(pattern, text)
                row[name] = int(value[1]) if value else 0
            row["tcp"], row["udp"] = "TCP yes" in text, "UDP yes" in text
            now["rows"].append(row)
        elif text.startswith("Ended"):
            now["end"] = text
        elif text.startswith("Malformed so far"):
            now["odd"] = text
        elif re.match(r"(Download|Upload) complete", text):
            now["files"][text.split()[0]] += 1
        elif text.startswith("Link ") and "connected" not in text:
            now["events"].append(text)


def reason(event):
    return re.sub(r"^Link \d+: |\. \d+ messages received.*$", "", event)


def verdict(good, text):
    print(("  yes   " if good else "  NO    ") + text)


for now in sessions:
    rows = now["rows"]
    print(f"\n{now['start']}  {now['end'] or 'No end in the log: still running, or it was cut off.'}")
    if not rows:
        continue
    last = rows[-1]
    hours = last["seconds"] / 3600
    verdict(hours >= options.hours, f"{hours:.2f} hours, {options.hours:g} wanted")
    settled = [row for row in rows if row["seconds"] >= 120]
    alone = sum(row["links"] < 2 for row in settled)
    verdict(settled and not alone, f"at least 2 links: not so in {alone} of {len(settled)} counts, most {max(row['links'] for row in rows)}")
    verdict(max(row["guests"] for row in rows) == 0, "no secondary users")
    verdict(last["tcp"] and last["udp"], "reached from outside by TCP and UDP")
    # Bytes include answers to own searches, which may go above the limit for a moment.
    pairs = [(b, a) for a, b in zip(rows, rows[1:]) if b["seconds"] - a["seconds"] >= 30]
    rates = [[(b[way] - a[way]) / 1024 / (b["seconds"] - a["seconds"]) for b, a in pairs] or [0] for way in ("in", "out")]
    verdict(max(rates[1]) <= 17, "KB/s in: {:.1f} usual, {:.1f} most. Out: {:.1f} usual, {:.1f} most".format(
        statistics.median(rates[0]), max(rates[0]), statistics.median(rates[1]), max(rates[1])))
    program = [row["program"] for row in rows if row["program"]]
    if program:
        early, late = statistics.median(program[:60]), statistics.median(program[-60:])
        verdict(late <= early * 1.25 + 20, f"memory level: {early:g} MB in the first hour, {late:g} MB in the last")
    verdict(now["files"]["Download"] and now["files"]["Upload"], f"complete files: {now['files']['Download']} down, {now['files']['Upload']} up")
    print(f"        links tried {last['tried']}, made {last['made']}, lost {last['lost']}. Searches heard {last['seen']}, malformed {last['malformed']}")
    for text in sorted({reason(event) for event in now["events"]}):
        print(f"        {sum(reason(event) == text for event in now['events'])} x {text}")
    if now["odd"]:
        print("        " + now["odd"])

print("\nPrimary and secondary, whole log")
for title, table in (("files per own search", searches), ("channels", channels)):
    line = ", ".join(f"{mode} {statistics.median(values):g} ({len(values)} times)" if values else f"{mode} not measured" for mode, values in table.items())
    both = table["primary"] and table["secondary"]
    verdict(both and statistics.median(table["primary"]) >= 0.8 * statistics.median(table["secondary"]), f"{title}, middle value: {line}")
