FROM debian:trixie-slim

RUN apt-get clean && apt-get update -o Acquire::ForceIPv4=true && apt-get install -y kmod udev sudo

RUN apt-get update && apt-get install -y \
    parted \
    grub-pc-bin \
    grub-efi-amd64-bin \
    dosfstools \
    e2fsprogs \
    util-linux \
    cpio \
    zip \
    qemu-system-x86 \
    ovmf \
    wget \
    curl \
    g++ \
    zlib1g-dev \
    libssl-dev \
    && rm -rf /var/lib/apt/lists/*

RUN curl -sL https://github.com/graalvm/graalvm-ce-builds/releases/download/graal-25.6.5.1/graalvm-community-jdk-25i6-25.0.5.1_linux-x64_bin.tar.gz | tar xz -C /opt
ENV PATH="/opt/graalvm-community-25.6.5.1+2.1/bin:$PATH"

WORKDIR /beatos
