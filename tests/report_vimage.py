"""Summarize one marked bench_daily.sh run using the group order in docs/vimage-convert.md."""

import argparse
import csv
from collections import Counter
import re
import sys


# Group zero is the entire guest. The synthetic client owns the text and PDF
# windows. WebKit also delegates work to its own processes.
TASKS = (
    ("idle", (0,)),
    ("control", (1,)),
    ("text", (1,)),
    ("archive", (8,)),
    ("thumbnails", (3, 4, 5, 6)),
    ("pdf", (1,)),
    ("web", (1, 2)),
    ("export_photos", (7,)),
)
FIELDS = "calls queries unreadable tiny medium large pixels rows in_place scratch".split()


def read_marks(lines):
    marks = {}
    for line in lines:
        match = re.search(r"vImage (?:detail|mark) (\d+): group (\d+) (.+)", line)
        if not match:
            continue
        index, group = int(match[1]), int(match[2])
        groups = marks.setdefault(index, {})
        if group in groups:
            raise ValueError(f"duplicate mark {index}, group {group}. Use one run per log")
        values = {k: int(v) for k, v in re.findall(r"(\w+) (\d+)", match[3])}
        if not all(k in values for k in FIELDS):
            raise ValueError(f"incomplete mark {index}, group {group}")
        groups[group] = values
    return marks


def difference(start, end, groups):
    counts = Counter()
    for group in groups:
        # Henge omits groups that have not yet recorded their first call.
        counts.update(end.get(group, {}))
        counts.subtract(start.get(group, {}))
    if any(counts[k] < 0 for k in FIELDS):
        raise ValueError("counters went backwards within a task")
    if counts["calls"] != sum(counts[k] for k in ("queries", "unreadable", "tiny", "medium", "large")):
        raise ValueError("counter snapshot overlapped an update. Repeat the measurement")
    return counts


def report(marks, rounds, stream):
    for i in range(len(TASKS) * rounds + 1):
        if 0 not in marks.get(i, {}):
            raise ValueError(f"missing overall mark {i}")
    writer = csv.writer(stream, lineterminator="\n")
    writer.writerow(["pass", "task", "nonquery", *FIELDS, "outside_group", "unknown_process"])
    for i in range(len(TASKS) * rounds):
        name, groups = TASKS[i % len(TASKS)]
        start, end = marks[i], marks[i + 1]
        task = difference(start, end, groups)
        all_calls = difference(start, end, (0,))
        if name == "control" and (task["calls"], task["queries"]) != (27, 3):
            raise ValueError("control expected 24 conversions and three queries. Check page, groups and markers")
        writer.writerow([1 + i // len(TASKS), name, task["calls"] - task["queries"],
                         *(task[k] for k in FIELDS), all_calls["calls"] - task["calls"], all_calls["unknown"]])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=argparse.FileType("r", errors="replace"))
    parser.add_argument("--rounds", default=1, type=int)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    try:
        report(read_marks(args.log), args.rounds, sys.stdout)
    except ValueError as exc:
        parser.error(str(exc))
