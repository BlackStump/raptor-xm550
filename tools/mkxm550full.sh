#!/bin/sh
# mkxm550full.sh -- one XM550 module's complete 8 MB flash image, for the CH347.
#
#   sh tools/mkxm550full.sh NAME ENV.txt [pb4|ceiling]
#   sh tools/mkxm550full.sh m5 m5-env.txt pb4
#
# ENV.txt is the module's own U-Boot environment as text, taken on the
# running module with `fw_printenv > /tmp/NAME-env.txt` and copied off: it
# carries the module's MAC (ethaddr) and the boot settings that work on
# it. The housing (pb4 or ceiling) goes into the env as housing=, and the
# first boot sets the camera up for it (S95xm550; `housing` on the camera
# changes it later); without one the camera boots as a bare module.
# Writes xm550-NAME[-HOUSING]-full.bin (and its md5) in the current
# directory:
#
#   0x000000  256K  OpenIPC U-Boot (u-boot-xm550-nor.bin)
#   0x040000   64K  U-Boot env: ENV.txt, rebuilt with mkenvimage
#   0x050000    2M  uImage            (the Raptor XM550 build)
#   0x250000    5M  rootfs.squashfs   (the Raptor XM550 build)
#   0x750000  704K  overlay, erased   (first boot formats it: settings,
#                                      root password and keys start fresh)
#
# Check the module's /proc/mtd shows this layout before writing, and read
# the flash twice with the CH347 first, so the module stays recoverable.
#
# UBOOT, KERNEL, ROOTFS and MKENV can be overridden from the environment.

set -e
C=/home/crazyasskooter/Cams
UBOOT=${UBOOT:-$C/openipc-xm550/u-boot/u-boot-xm550-nor.bin}
KERNEL=${KERNEL:-$C/XM550/images/raptor-xm550-uImage}
ROOTFS=${ROOTFS:-$C/XM550/images/raptor-xm550-rootfs.squashfs}
MKENV=${MKENV:-$(command -v mkenvimage || echo "$C/openipc-firmware/firmware-xm550/output/host/bin/mkenvimage")}

NAME=$1
ENV=$2
HOUSING=$3
case "$HOUSING" in
"" | pb4 | ceiling) ;;
*) echo "housing is pb4 or ceiling, not '$HOUSING'"; exit 1 ;;
esac
[ -n "$NAME" ] && [ -f "$ENV" ] || { echo "usage: $0 NAME ENV.txt (fw_printenv output from the module)"; exit 1; }
[ -x "$MKENV" ] || { echo "no mkenvimage (u-boot-tools, or the firmware tree's output/host/bin)"; exit 1; }
for f in "$UBOOT" "$KERNEL" "$ROOTFS"; do
    [ -f "$f" ] || { echo "missing $f"; exit 1; }
done

echo ">>> parts"
fits() { # file limit what
    s=$(wc -c < "$1")
    [ "$s" -le $(($2)) ] || { echo "$3 is $s bytes, more than its $(($2)) byte partition"; exit 1; }
    printf "  %-8s %8d of %8d bytes  %s\n" "$3" "$s" $(($2)) "$1"
}
fits "$UBOOT" 0x40000 u-boot
fits "$KERNEL" 0x200000 kernel
fits "$ROOTFS" 0x500000 rootfs
[ "$(od -An -tx1 -N4 "$KERNEL" | tr -d ' ')" = 27051956 ] || { echo "$KERNEL is not a uImage"; exit 1; }
[ "$(head -c 4 "$ROOTFS")" = hsqs ] || { echo "$ROOTFS is not a squashfs"; exit 1; }

echo ">>> env from $ENV"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
# fw_printenv lines are NAME=value; drop anything else (blank lines, a
# "Warning: Bad CRC" line, CR line ends from a Windows copy)
tr -d '\r' < "$ENV" | grep -E '^[A-Za-z_][A-Za-z0-9_.]*=' > "$T/env.txt"
for k in ethaddr bootcmd; do
    grep -q "^$k=" "$T/env.txt" || { echo "  $ENV has no $k= line -- is it fw_printenv output from a booting module?"; exit 1; }
done
# the housing this image is for, replacing any the module had
sed -i '/^housing=/d' "$T/env.txt"
[ -n "$HOUSING" ] && echo "housing=$HOUSING" >> "$T/env.txt"
MAC=$(sed -n 's/^ethaddr=//p' "$T/env.txt")
echo "$MAC" | grep -Eqi '^([0-9a-f]{2}:){5}[0-9a-f]{2}$' || { echo "  ethaddr '$MAC' is not a MAC"; exit 1; }
sed 's/^/  /' "$T/env.txt" | grep -E '^  (ethaddr|bootcmd|bootargs|mtdparts|osmem|housing)='
"$MKENV" -s 0x10000 -o "$T/env.bin" "$T/env.txt"

IMG=xm550-$NAME${HOUSING:+-$HOUSING}-full.bin
echo ">>> $IMG"
head -c $((0x800000)) /dev/zero | tr '\000' '\377' > "$IMG"
put() { dd if="$1" of="$IMG" bs=1 seek=$(($2)) conv=notrunc status=none; }
put "$UBOOT" 0x000000
put "$T/env.bin" 0x040000
put "$KERNEL" 0x050000
put "$ROOTFS" 0x250000

back() { # file offset what
    s=$(wc -c < "$1")
    dd if="$IMG" bs=1 skip=$(($2)) count="$s" status=none | cmp -s - "$1" ||
        { echo "  $3 in the image does not match"; exit 1; }
}
back "$UBOOT" 0x000000 u-boot
back "$T/env.bin" 0x040000 env
back "$KERNEL" 0x050000 kernel
back "$ROOTFS" 0x250000 rootfs
[ "$(wc -c < "$IMG")" = $((0x800000)) ] || { echo "  image is not 8 MB"; exit 1; }
echo "  ok: 8 MB, all parts read back, ethaddr=$MAC"
md5sum "$IMG" | tee "$IMG.md5" | sed 's/^/  /'
