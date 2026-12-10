#!/bin/sh
# Apply the Snom D375/D385/D785 kernel patches to a Linux 6.18 tree.
#
#   tools/apply.sh /path/to/linux-6.18.x
#
# The patches are applied in order (0001 platform, 0002 DMA/APM/ESW,
# 0003 D385/D785 and generic compatibles).  Patches that are already
# applied are skipped, so the script can be re-run after a partial build.
set -e
TREE=${1:?usage: tools/apply.sh /path/to/linux-6.18.x}
HERE=$(cd "$(dirname "$0")/.." && pwd)

[ -f "$TREE/Makefile" ] || {
	echo "not a kernel tree: $TREE" >&2
	exit 1
}

for p in "$HERE"/patches/*.patch; do
	name=$(basename "$p")
	if patch -p1 -d "$TREE" --dry-run --forward < "$p" >/dev/null 2>&1; then
		echo "applying $name"
		patch -p1 -d "$TREE" --forward < "$p"
	elif patch -p1 -d "$TREE" --dry-run --reverse < "$p" >/dev/null 2>&1; then
		echo "already applied: $name"
	else
		echo "cannot apply $name cleanly" >&2
		exit 1
	fi
done

if [ -d "$HERE/configs" ]; then
	install -m 644 "$HERE"/configs/*_defconfig "$TREE/arch/arm/configs/"
fi

echo
echo "applied; build with:"
echo "  make -C $TREE ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- snom_d375_defconfig"
echo "  make -C $TREE ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- zImage dtbs"
echo
echo "DTBs: snom-d375.dtb, snom-d385.dtb, snom-d785.dtb"
