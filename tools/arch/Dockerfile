FROM debian:trixie-slim
RUN apt-get -qq update && DEBIAN_FRONTEND=noninteractive apt-get -q install -y --no-install-recommends \
    build-essential bc flex bison libelf-dev libssl-dev kmod cpio curl ca-certificates xz-utils zstd \
    python3 device-tree-compiler e2fsprogs libarchive-tools gnupg pacman-package-manager pkgconf \
    libgtk-3-dev libgtk-layer-shell-dev librsvg2-bin && rm -rf /var/lib/apt/lists/*
