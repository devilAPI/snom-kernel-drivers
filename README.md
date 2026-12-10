# snom BCM11107 Linux 6.18 kernel drivers

In-tree Linux 6.18 drivers for the Snom D375, D385 and D785 (Broadcom
BCM11107 / BCMring), reconstructed from the stock 2.6.27 binaries and the
GPL `arch/arm/mach-bcmring` code from Linux 3.0.

## Model support

| Model | SoC | Status |
|---|---|---|
| D375 | BCM11107, ARM1176 | APM audio, ESW Ethernet, NAND, keypad and LCD |
| D385 | BCM11107, ARM1176 | same board design as the D375; machine entry and DTB added |
| D785 | BCM11107, ARM1176 | APM audio and ESW verified in QEMU; its main panel is an ST7586S over SPI and still needs its own driver |
| D815 | DSP Group DVF99, ARM926 | not applicable: different SoC, Linux 3.4 and plain ALSA |

The DMA, APM and ESW drivers match the generic `snom,bcm11107-*`
compatibles. The platform drivers (LCD, keypad, LEDs, NAND) accept both the
model-specific `snom,d375-*` names and `snom,bcm11107-*`, so another
BCM11107 model needs only a DTS and a machine entry.

The machine descriptor is also the name the stock `rcS` reads from
`/proc/cpuinfo` (`Hardware`) to select `PHONE_TYPE`. The entries are
therefore `snomD375`, `snomD385` and `snomD785`, not free-form strings.

## Contents

| Path | Driver |
|---|---|
| `src/arch/arm/mach-snom/dma.c`, `dma.h`, `dma_device.c`, `dma_platform.c`, `csp/dmacHw*` | Broadcom CSP DMA engine (16 channel IRQs from DT) |
| `src/arch/arm/mach-snom/snom-audio.c` | APM codec ALSA PCM (playback/capture, 8–48 kHz, stereo→mono) |
| `src/arch/arm/mach-snom/snom-esw.c` | ESW Ethernet netdev (switch-tag DMA protocol) |
| `patches/0001-...` | BCM11107 platform, DT, LCD, keypad, LEDs and NAND |
| `patches/0002-...` | DMA, APM audio and ESW integration |
| `patches/0003-...` | D385/D785 machines, DTBs and generic compatibles |
| `configs/snom_d375_defconfig` | emulator/QEMU config |
| `configs/snom_d375_phone_defconfig` | phone config |
| `tools/apply.sh` | apply all patches and install the configs |

## Use

Apply all three patches to a 6.18.x tree:

```sh
tools/apply.sh /path/to/linux-6.18.67
```

or manually, in order:

```sh
cd linux-6.18.67
patch -p1 < patches/0001-ARM-add-Snom-D375-BCM11107-platform.patch
patch -p1 < patches/0002-ARM-snom-add-DMA-ESW-and-APM-audio.patch
patch -p1 < patches/0003-ARM-snom-add-D385-D785-and-generic-compatibles.patch
```

Then build:

```sh
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- snom_d375_defconfig
make -j$(nproc) ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- zImage dtbs
```

The result is one `zImage` and three device trees:

```
arch/arm/boot/dts/snom/snom-d375.dtb
arch/arm/boot/dts/snom/snom-d385.dtb
arch/arm/boot/dts/snom/snom-d785.dtb
```

`tools/apply.sh` skips patches that are already applied, so it is safe to
re-run after a partial build.

## Status

Verified in QEMU against the `snom-d375` machine:

- D375, D385 and D785 device trees boot to a console and report the right
  `Hardware` name;
- `tinyplay` plays a 48 kHz stereo WAV through the APM driver (`rc=0`) on
  the D375 and D785 trees;
- the ESW netdev obtains a DHCP lease (`192.0.2.77`) over the QEMU ESW model
  on the D375 and D785 trees.

Real-hardware validation is still pending. Known gaps: ESW PHY/MDIO
provisioning and link polling, APM amp/speaker routing fine-tuning, the
D785 ST7586S/SPI panel driver, and the `/dev/halaudio`/`/dev/amxr`
compatibility ABI (separate repository: `snom-hal-libs`).

## Releases

Pushing to `master` runs `.github/workflows/build-release.yml`. It applies
all patches to a pinned 6.18 tree, builds `zImage` and the three DTBs, and
publishes a GitHub release tagged `dev-N` where `N` is one higher than the
previous `dev-*` tag. The archive contains the patches, the driver sources,
the configs and the built kernel/DTBs.

## License

GPL-2.0. The DMA code is derived from the GPL-2.0 Broadcom CSP code in
Linux 3.0; the original copyright headers are preserved.
