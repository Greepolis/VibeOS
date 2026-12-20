# Dev toolchain for hosts with no Ubuntu WSL distro (only docker-desktop).
# Package list mirrors .github/workflows/filesystem-runtime.yml, plus the
# ext2/ext4 tools the filesystem work needs as an external oracle.
# Pinned by digest (Scorecard PinnedDependencies); refresh with the registry's
# current digest for 24.04 when the toolchain is updated.
FROM ubuntu:24.04@sha256:168a88cc61bdd95c8f871e3903d4e0a525e340c2b28a70dadd6d1503ecc7c391
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        qemu-system-x86 qemu-utils ninja-build build-essential cmake clang lld libclang-rt-18-dev \
        ovmf xorriso musl-tools busybox-static ntfs-3g exfatprogs mtools fdisk gdisk \
        gcc-mingw-w64-x86-64 e2fsprogs dosfstools python3 python3-jsonschema python3-jinja2 git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
