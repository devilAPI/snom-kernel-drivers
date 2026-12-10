# snom D375 6.18 kernel drivers

In-tree Linux 6.18 drivers for the Snom D375/D385 (Broadcom BCM11107 /
BCMring), reconstructed from the stock 2.6.27 binaries and the GPL
`arch/arm/mach-bcmring` code from Linux 3.0.

## Contents

| Path | Driver |
|---|---|
| `src/arch/arm/mach-snom/dma.c`, `dma.h`, `dma_device.c`, `dma_platform.c`, `csp/dmacHw*` | Broadcom CSP DMA engine (16 channel IRQs from DT) |
| `src/arch/arm/mach-snom/snom-audio.c` | APM codec ALSA PCM (playback/capture, 8–48 kHz, stereo→mono) |
| `src/arch/arm/mach-snom/snom-esw.c` | ESW Ethernet netdev (switch-tag DMA protocol) |
| `patches/0002-ARM-snom-add-DMA-ESW-and-APM-audio.patch` | Kconfig/Makefile/DTS integration for the above |

## Use

Apply to a 6.18.x tree that already has the Snom platform patch
(`0001-ARM-add-Snom-D375-BCM11107-platform.patch`):

```sh
tools/apply.sh /path/to/linux-6.18.67
```

or manually:

```sh
cd linux-6.18.67
patch -p1 < patches/0002-ARM-snom-add-DMA-ESW-and-APM-audio.patch
```

The patch adds `CONFIG_SND_SNOM_APM` and `CONFIG_SNOM_ESW`; enable them in
your defconfig. The DTS nodes are `snom,bcm11107-dma`,
`snom,bcm11107-apm` and `snom,bcm11107-esw`.

## Status

Verified in QEMU against the `snom-d375` machine:

- `tinyplay` plays a 48 kHz stereo WAV through the APM driver (`rc=0`);
- the ESW netdev obtains a DHCP lease (`192.0.2.77`) over the QEMU ESW model.

Real-hardware validation is still pending. Known gaps: ESW PHY/MDIO
provisioning and link polling, APM amp/speaker routing fine-tuning, and the
`/dev/halaudio`/`/dev/amxr` compatibility ABI (separate repository:
`snom-hal-libs`).

## License

GPL-2.0. The DMA code is derived from the GPL-2.0 Broadcom CSP code in
Linux 3.0; the original copyright headers are preserved.
