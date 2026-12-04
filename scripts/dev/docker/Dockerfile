# Dev toolchain for hosts with no Ubuntu WSL distro (only docker-desktop).
# Package list mirrors .github/workflows/filesystem-runtime.yml, plus the
# ext2/ext4 tools the filesystem work needs as an external oracle.
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        qemu-system-x86 qemu-utils ninja-build build-essential cmake clang lld libclang-rt-18-dev \
        ovmf xorriso musl-tools busybox-static ntfs-3g exfatprogs mtools \
        gcc-mingw-w64-x86-64 e2fsprogs dosfstools python3 python3-jsonschema python3-jinja2 git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
