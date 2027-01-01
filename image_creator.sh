#!/bin/bash
set -euo pipefail

bt="${1:-}"
EFI_LOOP=""
ROOT_LOOP=""

# sfix="${2:-}"

cleanup() {
	echo "Cleaning up..."

	for dir in dev proc sys run; do
		if mountpoint -q "/tmp/beatos/$dir" 2>/dev/null; then
			sudo umount "/tmp/beatos/$dir" || echo "Failed to unmount /tmp/beatos/$dir"
		fi
	done

	if mountpoint -q /tmp/beatos/boot/efi 2>/dev/null; then
		sudo umount /tmp/beatos/boot/efi || echo "Failed to unmount /tmp/beatos/boot/efi"
	fi

	if mountpoint -q /tmp/beatos 2>/dev/null; then
		sudo umount /tmp/beatos -l || echo "Failed to unmount /tmp/beatos"
	fi

	if [[ -n "${LOOP_DEV:-}" ]]; then
		sudo losetup -d "$LOOP_DEV" || echo "Failed to detach $LOOP_DEV"
		echo "Detached device $LOOP_DEV"
	else
		echo "No loop device to detach"
	fi

	if [[ -n "${EFI_LOOP:-}" ]]; then
		sudo losetup -d "$EFI_LOOP" || true
	fi
	if [[ -n "${ROOT_LOOP:-}" ]]; then
		sudo losetup -d "$ROOT_LOOP" || true
	fi

	sudo rm -rf /tmp/beatos 2>/dev/null || true

	rm -f initramfs.cpio
}

trap cleanup EXIT INT TERM

echo "Compressing initramfs..."

if [ -e initramfs.cpio ]; then
	rm initramfs.cpio
	echo "Cleaned old initramfs"
fi

cd initramfs

cp ../.version .

# Restore busybox applet hardlinks if a copy broke them (rsync w/o -H
# turns 274 hardlinks into 274 full copies and cpio balloons).
for f in bin/*; do
	[ "$f" = "bin/busybox" ] && continue
	[ "$f" -ef bin/busybox ] || ln -f bin/busybox "$f" 2>/dev/null || ln -sf busybox "$f"
done

find . | cpio -o -H newc | gzip > ../initramfs.cpio

cd ..

echo "Finding required size for image..."
BOOT_SIZE=$(du -sb bzImage-7.4 initramfs.cpio firmware modules-7.4 lib_include | awk '{sum+=$1} END {print sum}')
TOTAL_SIZE=$BOOT_SIZE
OVERHEAD=$((TOTAL_SIZE / 4))
IMAGE_SIZE=$((TOTAL_SIZE + OVERHEAD + 536870912))
IMAGE_SIZE_MB=$(( (IMAGE_SIZE / 1048576) + 1 ))
echo "..Done!"

echo "Creating image... [${IMAGE_SIZE_MB}MB]"

if [ -e beatos.img ]; then
	rm beatos.img
	echo "Cleaned old image"
fi

dd if=/dev/zero of=beatos.img bs=1M count=${IMAGE_SIZE_MB} status=progress && sync

echo "Created a ${IMAGE_SIZE_MB}MB image."

echo "Partitioning image with parted ..."
sudo parted beatos.img --script \
	mklabel gpt \
    mkpart BIOSBOOT 1MiB 4MiB \
    set 1 bios_grub on \
    mkpart ESP fat32 4MiB 68MiB \
    set 2 esp on \
    mkpart ROOT ext4 104MiB 100%

echo "Setting up loop device..."
LOOP_DEV=$(sudo losetup -Pf --show "beatos.img")
echo "Loop device is $LOOP_DEV"

sleep 1

EFI_DEV="${LOOP_DEV}p2"
ROOT_DEV="${LOOP_DEV}p3"

sudo partprobe "$LOOP_DEV" || true

# Docker Desktop's VM has no udev, so partition nodes never appear.
# Fall back to per-partition offset loop devices (layout is fixed:
# ESP at 4MiB/64MiB, ROOT at 104MiB to end minus backup GPT reserve).
if [ ! -b "$EFI_DEV" ]; then
	echo "No partition nodes (docker?), using offset loop devices..."
	IMG_SIZE=$(stat -c%s beatos.img)
	EFI_LOOP=$(sudo losetup -f --show --offset 4194304 --sizelimit 67108864 beatos.img)
	ROOT_LOOP=$(sudo losetup -f --show --offset 109051904 --sizelimit $((IMG_SIZE - 109051904 - 1048576)) beatos.img)
	EFI_DEV="$EFI_LOOP"
	ROOT_DEV="$ROOT_LOOP"
fi

echo "Formatting image..."
sudo mkfs.vfat -F32 "$EFI_DEV"
sudo mkfs.ext4 -L "beatOS-installer" "$ROOT_DEV" -O ^has_journal

echo "Mounting at /tmp/beatos ..."
sudo mkdir -p /tmp/beatos
# sudo mount "$PART_DEV" /tmp/beatos
sudo mount "$ROOT_DEV" /tmp/beatos
sudo mkdir -p /tmp/beatos/boot/efi
sudo mount "$EFI_DEV" /tmp/beatos/boot/efi

echo "Creating directories..."

sudo mkdir -p /tmp/beatos/{bin,dev,proc,sys,run,tmp,lib,etc,sbin,opt,usr,mnt,var}

echo "Compiling package manager..."
echo "> javac pkg.java"
echo "> native-image --no-fallback --enable-http -march=x86-64-v2 --enable-https -O2 -o pkg pkg"

HASH=$(sha256sum pkg.java | cut -d' ' -f1)
if [ ! -x pkg ] || [ "$HASH" != "$(cat .pkg-hash 2>/dev/null)" ]; then
    javac pkg.java
    native-image --no-fallback --enable-http -march=x86-64-v2 --enable-https -O2 -o pkg pkg
    echo "$HASH" > .pkg-hash
else
    echo "pkg unchanged, skipping native-image"
fi

echo "Copying contents... [Essentials]"

sudo mkdir -p /tmp/beatos/boot
sudo cp bzImage-7.4 /tmp/beatos/boot/vmlinuz-beatOS
sudo cp initramfs.cpio /tmp/beatos/boot/initramfs-beatOS.cpio.gz
sudo cp pkg /tmp/beatos/bin/pkg
sudo chmod +x /tmp/beatos/bin/pkg

sudo mkdir -p /tmp/beatos/etc/pkg/trusted
sudo cp officialRepo.pub /tmp/beatos/etc/pkg/trusted/
sudo cp installation.bpk /tmp/beatos/opt/


sudo cp -a lib_include/. /tmp/beatos/
# sudo chmod +x /tmp/beatos/lib64/ld-linux-x86-64.so.2

sudo mkdir -p /tmp/beatos/lib/modules
sudo cp -a modules-7.4/lib/modules/. /tmp/beatos/lib/modules/ # kernel module stuff [1/3]
sudo mkdir -p /tmp/beatos/lib/firmware #                        firmware blob stuff [2/3]
sudo cp -a firmware/. /tmp/beatos/lib/firmware/ #               firmware blob stuff [3/3]
sudo rm -f /tmp/beatos/lib/modules/7.4.0/build

# echo "Copying contents... [2/2 Java]"

sudo mkdir -p /tmp/beatos/lib /tmp/beatos/lib64
# sudo ldd jvm/bin/java | grep "=>" | awk '{print $3}' | sudo xargs -I '{}' cp -v '{}' /tmp/beatos/lib
# find jvm/lib -name "*.so*" -type f | while read lib; do
#     sudo ldd "$lib" 2>/dev/null | grep "=>" | awk '{print $3}' | sudo xargs -I '{}' cp -v '{}' /tmp/beatos/lib/ 2>/dev/null || true
# done

# sudo cp /lib64/ld-linux-x86-64.so.2 /tmp/beatos/lib64/ 2>/dev/null || \
#  sudo cp /lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 /tmp/beatos/lib64/

# sudo mkdir -p /tmp/beatos/var/jvm
sudo mkdir -p /tmp/beatos/var/apps

# sudo cp -r jvm/. /tmp/beatos/var/jvm

sudo cp -r apps/. /tmp/beatos/var/apps

# sudo ldd apps/runner | awk '{if (match($3,"/")) print $3}' | sudo xargs -I '{}' cp -v '{}' /tmp/beatos/lib/

# sudo mkdir -p /tmp/beatos/opt/{jvm,apps}
# sudo cp -a jvm/. /tmp/beatos/opt/jvm/
# sudo cp -a apps/. /tmp/beatos/opt/apps

cat <<'EOF' | sudo tee /tmp/beatos/etc/fstab >/dev/null
LABEL=beatOS-installer  /  ext4  defaults  0  1
EOF

cat <<'EOF' | sudo tee /tmp/beatos/etc/passwd >/dev/null
root:x:0:0:root:/root:/bin/sh
EOF

cat <<'EOF' | sudo tee /tmp/beatos/etc/group >/dev/null
root:x:0:
EOF

if [ $# -eq 0 ]; then
	read -p "'dev' build or 'prod' build? (dev/prod): " bt
fi

bt=$(echo "$bt" | tr '[:upper:]' '[:lower:]')

echo "Making /sbin/init ..."

# CREATING /sbin/init #

if [ "$bt" == "prod" ]; then
cat <<'EOF' | sudo tee /tmp/beatos/sbin/init >/dev/null
#!/bin/sh

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp

if [ ! -e /bin/java ]; then
	# ln -s /var/jvm/bin/java /bin/java
	:
fi

export ENV=/etc/profile

if [ ! -f /etc/profile ]; then
	echo "alias shutdown='sync; poweroff -f'" > /etc/profile
	echo "alias reboot='sync; reboot -f'" >> /etc/profile
	echo "alias sudo=''" >> /etc/profile
	echo "export TERM=linux" >> /etc/profile
	echo "export SHELL=/bin/sh" >> /etc/profile
fi

if [ ! -f /bin/pkg ]; then
	echo "#!/bin/sh" > /bin/pkg
	echo 'echo yo twin the package manager died somehow... please reinstall or recompile.' >> /bin/pkg
	chmod +x /bin/pkg
fi

mkdir -p /tmp/lower_root /tmp/overlay /mnt/root

if [ ! -f /etc/resolv.conf ]; then
	echo "nameserver 1.1.1.1" > /etc/resolv.conf
fi

mount -t tmpfs tmpfs /lib/modules
mount -t tmpfs tmpfs /lib/firmware
cp -a /bin /sbin /lib /lib64 /opt /etc /usr /mnt /var /tmp/lower_root
umount /lib/modules
umount /lib/firmware
mount -t tmpfs -o size=1024M tmpfs /tmp/overlay
mkdir -p /tmp/overlay/upper /tmp/overlay/work
mount -t overlay overlay -o lowerdir=/tmp/lower_root,upperdir=/tmp/overlay/upper,workdir=/tmp/overlay/work /mnt/root
mkdir -p /mnt/root/lib/modules
mount --bind /lib/modules /mnt/root/lib/modules
mkdir -p /mnt/root/lib/firmware
mount --bind /lib/firmware /mnt/root/lib/firmware

mkdir -p /mnt/root/dev \
	/mnt/root/proc \
	/mnt/root/sys \
	/mnt/root/run \
	/mnt/root/tmp \
	/mnt/root/lib \
	/mnt/root/etc \
	/mnt/root/sbin \
	/mnt/root/opt \
	/mnt/root/usr \
	/mnt/root/var \
	/mnt/root/mnt

mount -t proc proc /mnt/root/proc
mount -t sysfs sysfs /mnt/root/sys
mount -t devtmpfs devtmpfs /mnt/root/dev
mount -t tmpfs tmpfs /mnt/root/run
mount -t tmpfs tmpfs /mnt/root/tmp

for f in /sys/bus/pci/devices/*/modalias /sys/bus/virtio/devices/*/modalias; do
    [ -e "$f" ] || continue
    modprobe "$(cat "$f")" 2>/dev/null
done

echo "[*] Bringing up network devices..."
IFACE=$(ip link | awk -F: '$0 !~ "lo|vir|wl|^[^0-9]"{print $2; getline}' | tr -d ' ' | head -1)

if [ ! -d /etc/udhcpc ]; then
	mkdir -p /etc/udhcpc
fi

if [ ! -f /etc/udhcpc/default.script ]; then
	printf '#!/bin/sh\ncase "$1" in\n\tbound|renew)\n\t\tip addr add $ip/$mask dev $interface\n\t\tip route add default via $router dev $interface\n\t\t;;\n\tdeconfig)\n\t\tip addr flush dev $interface\n\t\t;;\nesac\n' > /etc/udhcpc/default.script
	chmod +x /etc/udhcpc/default.script
fi

for iface in $(ls /sys/class/net/); do
    if [ "$iface" != "lo" ]; then
        ip link set $iface up
        udhcpc -i $iface -n -q -s /etc/udhcpc/default.script 2>/dev/null && break
    fi
done

mount -o remount,ro,errors=remount-ro /

echo "beat!os (Installation Media)"

stty sane

chroot /mnt/root /bin/sh -c "exec setsid cttyhack /bin/sh"


sync
poweroff -f
EOF
else
# DEV BUILD
cat <<'EOF' | sudo tee /tmp/beatos/sbin/init >/dev/null
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp

if [ ! -e /bin/java ]; then
	# ln -s /var/jvm/bin/java /bin/java
	:
fi

if [ ! -f /bin/pkg ]; then
	echo "#!/bin/sh" > /bin/pkg
	echo 'echo yo twin the package manager died somehow... please reinstall or recompile.' >> /bin/pkg
	chmod +x /bin/pkg
fi

export ENV=/etc/profile

if [ ! -f /etc/profile ]; then
	echo "alias shutdown='sync; poweroff -f'" > /etc/profile
	echo "alias reboot='sync; reboot -f'" >> /etc/profile
	echo "export TERM=xterm-256color" >> /etc/profile
	echo "export SHELL=/bin/sh" >> /etc/profile
fi

echo "beat!os (Live Disk)"

stty sane

setsid cttyhack /bin/sh
sync
poweroff -f
EOF
fi
sudo chmod +x /tmp/beatos/sbin/init

# echo "Preparing for chroot ..."
# sudo mount --bind /dev /tmp/beatos/dev
# sudo mount --bind /proc /tmp/beatos/proc
# sudo mount --bind /sys /tmp/beatos/sys
# sudo mount --bind /run /tmp/beatos/run

echo "Installing GRUB..."

echo "Installing GRUB [1/2...] (bios)"
sudo grub-install \
	--target=i386-pc \
	--boot-directory=/tmp/beatos/boot \
	--modules="part_gpt ext2" \
	"$LOOP_DEV"
echo "Installing GRUB [2/2...] (uefi)"
sudo grub-install \
  --target=x86_64-efi \
  --efi-directory=/tmp/beatos/boot/efi \
  --boot-directory=/tmp/beatos/boot \
  --removable \
  --recheck

# sudo grub-install --no-floppy --root-directory=/tmp/beatos "$LOOP_DEV"

sudo mkdir -p /tmp/beatos/boot/grub
sudo mkdir -p /tmp/beatos/boot/efi/boot/grub

cat <<'EOF' | sudo tee /tmp/beatos/boot/grub/grub.cfg >/dev/null
set timeout=5
set default=0

menuentry 'beat!os Installer' {
    linux   /boot/vmlinuz-beatOS root=LABEL=beatOS-installer rw console=ttyS0 console=tty1 panic=1
    initrd  /boot/initramfs-beatOS.cpio.gz
}
EOF

# UEFI crap
cat <<'EOF' | sudo tee /tmp/beatos/boot/grub/grub_UEFI.cfg >/dev/null
set timeout=5
set default=0

menuentry 'beat!os Installer' {
	linux /boot/vmlinuz-beatOS root=LABEL=beatOS-installer rw console=tty1
	initrd /boot/initramfs-beatOS.cpio.gz
}
EOF

cat <<'EOF' | sudo tee /tmp/beatos/boot/efi/boot/grub/grub.cfg >/dev/null

search --label beatOS-installer --set=root
set prefix=($root)/boot/grub
configfile /boot/grub/grub_UEFI.cfg

EOF

# echo "Sorry, this installer is still under construction! Unmount /tmp/beatOS and remove $LOOP_DEV"

echo "beatOS (v$(cat .version)) installation image compiled."
