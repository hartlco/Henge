#!/bin/zsh
# Makes a folder Henge on iOS can bring in: drop it on Henge in Finder (the
# iPhone's Files section) or pick it in the Files app.
#   tools/export_ios.sh DISK AUX ECID [NAME] [RAM_MB] [OUTDIR]
# The disk goes in packed (disk.img.hvsparse: holes left out) so that 64 GB of
# mostly empty image moves as what it actually holds. Reads the disk; writes nothing to it.
set -eu
if (( $# < 3 || $# > 6 )); then
    echo "usage: $0 DISK AUX ECID [NAME] [RAM_MB] [OUTDIR]" >&2
    exit 2
fi
HERE="$(cd "$(dirname "$0")/.." && pwd)"
make -C "$HERE" build/hvsparse >/dev/null
python3 - "$HERE/build/hvsparse" "$@" <<'PYTHON'
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

def export(pack, disk, aux, ecid, name="Mac", ram="2048", out=None):
    name = name or "Mac"
    folder = name.replace("/", "-")
    if folder in (".", ".."):
        folder = "Mac"
    target = Path(out or Path.home() / "Desktop" / folder).absolute()
    if target.is_symlink() or target.exists():
        raise ValueError(f"{target} already exists. Choose a new export folder.")
    ecid = int(ecid, 16 if ecid.lower().startswith("0x") else 10)
    ram = int(ram or "2048")
    if not 0 <= ecid < 2**64 or not 0 < ram < 2**32:
        raise ValueError("Check the Mac's ECID and memory size.")
    def stamp(path):
        st = os.stat(path)
        if not Path(path).is_file() or not st.st_size:
            raise ValueError(f"{path} is missing or empty.")
        return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns

    sources = stamp(disk), stamp(aux)
    metadata = dict(name=name, ecid=ecid, seed=12345, ramMB=ram, diskBytes=sources[0][2])
    target.parent.mkdir(parents=True, exist_ok=True)
    # A shorter or interrupted transfer must never mix disks from two exports.
    with tempfile.TemporaryDirectory(prefix=".henge-export-", dir=target.parent) as tmp:
        stage = Path(tmp)
        rom = Path("/System/Library/Frameworks/Virtualization.framework/Resources/AVPBooter.vmapple2.bin")
        shutil.copyfile(rom, stage / rom.name)
        shutil.copyfile(aux, stage / "auxiliary.bin")
        print("Packing the disk…", flush=True)
        subprocess.run([pack, "pack", disk, stage / "disk.img.hvsparse"], check=True)
        if sources != (stamp(disk), stamp(aux)):
            raise ValueError("The Mac changed during export. Shut it down and try again.")
        (stage / "machine.json").write_text(json.dumps(metadata) + "\n", encoding="utf-8")
        if target.is_symlink() or target.exists():
            raise ValueError(f"{target} was created during export. Choose a new folder.")
        stage.rename(target)
    print(f"Exported {target}")
    subprocess.run(["du", "-sh", target])

try:
    export(*sys.argv[1:])
except (OSError, ValueError, subprocess.CalledProcessError) as error:
    sys.exit(f"Couldn’t export the Mac. {error}")
PYTHON
