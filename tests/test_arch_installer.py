"""Build a tiny local fixture using the production sparse and ZIP packers."""
import lzma
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/arch"))
from pack import pack
from package import package


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    (root / "Image").write_bytes(b"kernel")
    (root / "henge.dtb").write_bytes(b"tree")
    with (root / "sample").open("w+b") as disk:
        disk.truncate(8 << 30)
        disk.seek(1 << 20)
        disk.write(b"test marker")
        disk.flush()
        with lzma.open(root / "arch.hvsparse.xz", "wb", check=lzma.CHECK_CRC32) as stream:
            pack(disk.fileno(), stream)
    package(root, root, None)
    subprocess.run([sys.argv[1], "test", root / "installer.json", root / "Henge-Arch-Linux-ARM.zip",
                    root / "install"], check=True)
