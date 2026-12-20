"""Build a tiny local fixture matching the Omarchy installer format."""
import hashlib
import json
import lzma
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/arch"))
from pack import pack


def fixture(folder, kernel, disk):
    folder.mkdir(parents=True, exist_ok=True)
    archive = folder / "fixture.zip"
    with zipfile.ZipFile(archive, "w") as z:
        z.writestr("Image", kernel, compress_type=zipfile.ZIP_DEFLATED)
        z.writestr("henge.dtb", b"tree")
        z.write(disk, "arch.hvsparse.xz")
    index = folder / "installer.json"
    index.write_text(json.dumps({"bytes": archive.stat().st_size,
                                 "sha256": hashlib.sha256(archive.read_bytes()).hexdigest()}))
    return index, archive


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    with (root / "sample").open("w+b") as disk:
        disk.truncate(8 << 30)
        disk.seek(1 << 20)
        disk.write(b"test marker")
        disk.flush()
        with lzma.open(root / "arch.hvsparse.xz", "wb", check=lzma.CHECK_CRC32) as stream:
            pack(disk.fileno(), stream)
    disk = root / "arch.hvsparse.xz"
    index, archive = fixture(root, b"kernel", disk)
    subprocess.run([sys.argv[1], "test", index, archive, root / "install"], check=True)
    bundle = root / "bundle"
    fixture(bundle / "ArchLinux", b"arch", disk)
    fixture(bundle / "Omarchy", b"omarchy", disk)
    subprocess.run([sys.argv[1], "isolation", bundle, "-", root / "upgrade"], check=True)
