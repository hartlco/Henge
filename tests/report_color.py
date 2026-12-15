"""Write timings only from complete, verified bench_color_daily.sh trials."""

import argparse
import csv
from pathlib import Path
import re
import sys


def trials(path, order):
    parts = path.read_text().split("trial ")[1:]
    if len(parts) != len(order):
        raise ValueError(f"{path} needs eight trials")
    for step, (bit, part) in enumerate(zip(order, parts), 1):
        if part.splitlines()[0] != f"{step} {bit}" or f"verified {step}" not in part.splitlines():
            raise ValueError(f"{path} trial {step} has the wrong order or did not match the baseline")
        row = [step, bit]
        for task in COUNTS:
            if task in ("quick", "export", "create", "extract"):
                values = [round(float(s) * 1000, 3) for s in re.findall(
                    rf"^{task}\nelapsed (\d+\.\d+)$", part, re.M)]
            elif task == "page":
                pages = re.findall(r"^page (\d+) (\d+\.\d+) ms$", part, re.M)
                if [int(p) for p, _ in pages] != list(range(6)) * 3:
                    raise ValueError(f"{path} trial {step} has missing pages")
                values = [ms for _, ms in pages]
            else:
                values = re.findall(rf"^{task} ok (\d+\.\d+) ms$", part, re.M)
            if len(values) != COUNTS[task]:
                raise ValueError(f"{path} trial {step} has incomplete {task} results")
            row.extend(values)
        yield row


COUNTS = {"pdf": 3, "document": 3, "quick": 3, "export": 3, "text": 1, "page": 18}

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("first", type=Path)
    parser.add_argument("reverse", type=Path)
    parser.add_argument("--archive", action="store_true", help="include the large ZIP creation and extraction timings")
    args = parser.parse_args()
    if args.archive:
        COUNTS.update(create=1, extract=1)
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["pass", "trial", "enabled"] + [
        f"{task}{i+1}_ms" for task, count in COUNTS.items() for i in range(count)])
    for number, (path, order) in enumerate(((args.first, "01101001"), (args.reverse, "10010110")), 1):
        for trial in trials(path, order):
            writer.writerow([number, *trial])
