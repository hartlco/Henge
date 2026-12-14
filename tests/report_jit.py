"""Write per-trial medians from verified bench_daily_jit.sh logs as CSV."""

import argparse
import csv
from pathlib import Path
import re
from statistics import median
import sys


def trials(path, reverse):
    order = "10010110" if reverse else "01101001"
    sections = Path(path).read_text().split("trial ")[1:]
    if len(sections) != len(order):
        raise ValueError(f"{path} needs eight trials")
    for step, (bit, section) in enumerate(zip(order, sections), 1):
        lines = section.splitlines()
        if lines[0] != f"{step} {bit}" or f"verified {step}" not in lines:
            raise ValueError(f"{path} has an unexpected or unverified trial {step}")
        rows = []
        for name in ("rgb_p3", "bgra_p3", "pack_srgb"):
            samples = re.findall(rf"^rows time {name} (\d+) row (\d+)$", section, re.M)
            if [int(i) for i, _ in samples] != list(range(8)):
                raise ValueError(f"{path} has missing {name} samples in trial {step}")
            rows.append(f"{median(int(t) for _, t in samples) / 1e6:.6f}")
        pdf = re.findall(r"^pdf ok (\d+\.\d+) ms$", section, re.M)
        web = re.findall(r"^web-check ok (\d+\.\d+) ms$", section, re.M)
        if len(pdf) != 3 or len(web) != 1:
            raise ValueError(f"{path} has incomplete task timings in trial {step}")
        yield [step, bit, *rows, *pdf, f"{median(map(float, pdf)):.3f}", web[0]]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--guest", action="append", nargs=3, required=True,
                        metavar=("LABEL", "FIRST_LOG", "REVERSE_LOG"))
    args = parser.parse_args()
    output = csv.writer(sys.stdout, lineterminator="\n")
    output.writerow("guest pass trial enabled rgb_p3_ms bgra_p3_ms pack_srgb_ms "
                    "pdf1_ms pdf2_ms pdf3_ms median_pdf_ms web_ms".split())
    for name, first, reverse in args.guest:
        for index, log in enumerate((first, reverse), 1):
            for row in trials(log, index == 2):
                output.writerow([name, index, *row])


if __name__ == "__main__":
    main()
