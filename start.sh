#!/bin/bash
# Boot beat!os in QEMU. Should work on x86-64 and macOS
# (x86 emulation, no KVM on Apple silicon).
set -e
cd "$(dirname "$0")"

if [ "$(uname)" = "Darwin" ]; then
	OVMF_CODE="$(brew --prefix qemu 2>/dev/null)/share/qemu/edk2-x86_64-code.fd"
	ACCEL=""
else
	OVMF_CODE="/usr/share/OVMF/OVMF_CODE_4M.fd"
	ACCEL="-enable-kvm"
fi

exec qemu-system-x86_64 \
  -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
  -drive if=pflash,format=raw,file=./OVMF_VARS.fd \
  -hda beatos.img \
  -m 4G -cpu Nehalem \
  $ACCEL \
  -netdev user,id=net0 \
  -device virtio-net-pci,netdev=net0 \
  -device virtio-gpu-pci \
  "$@"
