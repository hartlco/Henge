"""Build a tiny local fixture using the production sparse and ZIP packers."""
import json
import lzma
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/arch"))
from pack import pack
from package import RELEASE_URLS, package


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
    index = root / "installer.json"
    local = json.loads(index.read_bytes())
    assert "url" not in local
    release = "https://github.com/hartlco/Henge/releases/download/test/Henge-Arch-Linux-ARM.zip"
    with patch.dict(RELEASE_URLS, {local["sha256"]: release}):
        package(root, root, None)
        assert json.loads(index.read_bytes()) == dict(local, url=release)
        override = "https://example.invalid/Henge-Arch-Linux-ARM.zip"
        package(root, root, override)
        assert json.loads(index.read_bytes()) == dict(local, url=override)
        package(root, root, "")
        assert json.loads(index.read_bytes()) == local
    subprocess.run([sys.argv[1], "test", index, root / "Henge-Arch-Linux-ARM.zip",
                    root / "install"], check=True)
    bundle = root / "bundle"
    for folder, guest in [("ArchLinux", b"arch"), ("Omarchy", b"omarchy")]:
        target = bundle / folder
        target.mkdir(parents=True)
        (root / "Image").write_bytes(guest)
        package(root, target, "")
        index.rename(target / "installer.json")
        (target / "Henge-Arch-Linux-ARM.zip").rename(target / "fixture.zip")
    subprocess.run([sys.argv[1], "isolation", bundle, "-", root / "both"], check=True)
