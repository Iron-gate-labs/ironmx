#!/usr/bin/env python3
"""Convert reviewed local R07 JSON inputs to an offline IronMX directory WSX."""

import argparse
import json
from pathlib import Path
import sys


def field(label, value):
    if value:
        text = " ".join(str(value).split())
        if len(text.encode("utf-8")) > 4000 or "\0" in text:
            raise ValueError(f"Invalid WSX field: {label}")
        print(f"{label}: {text}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidates", type=Path)
    parser.add_argument("archive", type=Path)
    args = parser.parse_args()
    candidates = json.loads(args.candidates.read_text(encoding="utf-8"))
    archive = json.loads(args.archive.read_text(encoding="utf-8"))
    print("# OpenNap directory from local R07 research. No protocol verification.")
    for record in candidates["servers"]:
        field("N", record["network"])
        field("A", f"{record['host']}:{record['port']}")
        field("X-IronMX-Status", "Advertised / unverified")
        field("X-IronMX-Description", record.get("last_known_activity"))
        field("X-IronMX-Source", record.get("source_url"))
        field("X-IronMX-Website", record.get("community_website"))
        field("X-IronMX-Aliases", ", ".join(record.get("also_listed_under", [])))
        field("X-IronMX-Requirements", " ".join(filter(None, (
            record.get("registration"), record.get("connection_requirements")))))
    for record in archive["sampled_networks"]:
        field("N", record["network"])
        field("X-IronMX-Status", "Historical")
        field("X-IronMX-Description", f"Recorded in a historical directory dated {record['year']}.")
        field("X-IronMX-Source", record.get("source_url"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
