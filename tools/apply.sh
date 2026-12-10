#!/bin/sh
# Apply the Snom D375 6.18 driver patch to a kernel tree.
set -e
TREE=${1:?usage: tools/apply.sh /path/to/linux-6.18.x}
HERE=$(cd "$(dirname "$0")/.." && pwd)

[ -f "$TREE/arch/arm/boot/dts/snom/snom-d375.dts" ] || {
	echo "no Snom platform in $TREE; apply 0001 first" >&2
	exit 1
}

if grep -q 'bcm11107-dma' "$TREE/arch/arm/boot/dts/snom/snom-d375.dts"; then
	echo "already applied"
	exit 0
fi

cd "$TREE"
patch -p1 --forward < "$HERE/patches/0002-ARM-snom-add-DMA-ESW-and-APM-audio.patch"
echo "applied; select CONFIG_SND_SNOM_APM and CONFIG_SNOM_ESW"
