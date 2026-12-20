#!/usr/bin/env python3
"""Package the optional guest. Only the preview and manifest go in Henge."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
from urllib.parse import urlsplit
import zipfile


# A rolling Arch rebuild can have different bytes even with the same
# Henge version. Only advertise a release that matches the packaged ZIP.
RELEASE_URLS = {
    "9843038215011703a0e3444853ed6e3ac79765768173fc403200de2e0599b61c":
        "https://github.com/hartlco/Henge/releases/download/arch-1.0.0-2/Henge-Arch-Linux-ARM.zip",
}


def package(payload, destination, url):
    name = "Henge-Arch-Linux-ARM.zip"
    if url:
        parts = urlsplit(url)
        if (parts.scheme != "https" or not parts.hostname or parts.username or
                parts.password or parts.query or parts.fragment or
                not parts.path.endswith("/" + name)):
            raise ValueError(f"ARCH_INSTALLER_URL must be an HTTPS URL ending in /{name}")
    inputs = ["Image", "henge.dtb", "arch.hvsparse.xz"]
    output = destination / name
    with tempfile.TemporaryDirectory(dir=destination) as tmp:
        path = Path(tmp) / name
        with zipfile.ZipFile(path, "w", allowZip64=False) as archive:
            for filename in inputs:
                # The disk is already XZ-compressed. Stable timestamps keep
                # packaging the same guest reproducible across machines.
                info = zipfile.ZipInfo(filename)
                info.create_system = 3
                info.external_attr = 0o100644 << 16
                info.compress_type = zipfile.ZIP_STORED if filename.endswith(".xz") else zipfile.ZIP_DEFLATED
                with (payload / filename).open("rb") as src, archive.open(info, "w") as dst:
                    shutil.copyfileobj(src, dst, 1 << 20)
        digest = hashlib.sha256()
        with path.open("rb") as src:
            for data in iter(lambda: src.read(1 << 20), b""):
                digest.update(data)
        manifest = {"bytes": path.stat().st_size, "sha256": digest.hexdigest()}
        if url is None:
            url = RELEASE_URLS.get(manifest["sha256"])
        if url:
            manifest["url"] = url
        index = Path(tmp) / "installer.json"
        index.write_text(json.dumps(manifest, indent=2) + "\n")
        os.replace(path, output)
        os.replace(index, payload / index.name)
        print(f"{output}: {manifest['bytes']} bytes, SHA-256 {manifest['sha256']}")
        if not url:
            print("Local import only. Set ARCH_INSTALLER_URL when publishing the ZIP.")


if __name__ == "__main__":
    package(Path(sys.argv[1]), Path(sys.argv[2]), os.environ.get("ARCH_INSTALLER_URL"))
