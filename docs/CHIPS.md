# Which chip do I have?

The PowerVR SGX is the 3D part of many chips from about 2008 to 2013: Intel Atom netbooks,
nettops, tablets and media boxes, and ARM boards from TI and Allwinner. This page lists the
ones this project knows, and how to find out which one a machine has.

## The detection tool

`powervr-sgx-detect` names the chip, its SGX core and the core's status, and says what to
install, or that the driver is already installed and working. It only reads, needs no root,
and installs nothing. Run it straight from GitHub:

```bash
curl -fsSL https://raw.githubusercontent.com/The1TrueJoe/powervr_sgx/main/tools/detect/powervr-sgx-detect | python3
```

It needs only Python 3. Once the firmware package is installed it is also on the system as
`powervr-sgx-detect`. With `--json` it prints the same report for scripts.

## By hand

On an Intel machine, list the graphics devices with their PCI IDs:

```bash
lspci -nn | grep -i -E 'vga|display'
```

The ID is the pair in brackets at the end of the line, such as `[8086:0be1]`. On an ARM
board, the GPU's device tree node names the chip:

```bash
find /sys/firmware/devicetree/base -name compatible -path '*gpu*' -exec cat {} + | tr '\0' '\n'
```

Then find the ID in the table below.

## The chips

<!-- cores.json:chips -->
| Chip | Found in | ID | Core | Status | Install |
|---|---|---|---|---|---|
| Intel Cedarview (GMA 3600/3650) | Atom N2600, N2800, D2500, D2550, D2700 | PCI `8086:0be0` to `8086:0bef` | SGX545 | **Supported** | [Cedarview netbooks and nettops](devices/cedarview.md) |
| Intel Atom CE5300 / CE5310 | CE5300 set-top and media boards | PCI `8086:089b` | SGX545 | **Supported** | [Intel Atom CE5300 boards](devices/ce5300.md) |
| Intel Clover Trail (Atom Z2760) | Windows 8 tablets such as the HP ElitePad 900 | PCI `8086:08cf` | SGX545 | **Supported** | [Clover Trail tablets](devices/clovertrail.md) |
| TI OMAP3630 / DM3730 | BeagleBoard-xM and other OMAP3630 boards | `ti,omap3630-gpu` | SGX530 | **Experimental** | [TI OMAP3 boards](devices/omap3.md) |
| TI OMAP3430 | BeagleBoard and other OMAP3430 boards | `ti,omap3430-gpu` | SGX530 | **Experimental**, untried | [TI OMAP3 boards](devices/omap3.md) |
| TI AM335x | BeagleBone and other AM335x boards | `ti,am3352-gpu` | SGX530 | **Experimental**, untried | [TI OMAP3 boards](devices/omap3.md) |
| TI AM3517 | AM3517 boards | `ti,am3517-gpu` | SGX530 | **Experimental**, untried | [TI OMAP3 boards](devices/omap3.md) |
| Allwinner A31 | A31 tablets and boards | `allwinner,sun6i-a31-gpu` | SGX544 | **Experimental** | [Allwinner A31 and A83T boards](devices/allwinner.md) |
| Allwinner A83T | A83T boards | `allwinner,sun8i-a83t-gpu` | SGX544 | **Experimental**, untried | [Allwinner A31 and A83T boards](devices/allwinner.md) |
| TI OMAP5 / AM57xx | OMAP5 and AM57xx boards | `ti,omap5432-gpu`, `ti,am5728-gpu` | SGX544 | **Experimental**, untried | None yet |
| Intel CE4100 | Logitech Revue | PCI `8086:2e5b` | SGX535 | **Experimental** | [Intel CE4100 (Logitech Revue)](devices/ce4100.md) |
| Intel Poulsbo (GMA 500) | Atom Z5xx netbooks and tablets | PCI `8086:8108`, PCI `8086:8109` | SGX535 | **Experimental**, untried | None yet |
| MediaTek MT8377 | A tablet ([#70](https://github.com/The1TrueJoe/powervr_sgx/issues/70)): open microkernel, 3D transfers and host-tiled rendering | None in mainline | SGX531 | **Bring-up** | None yet |
| MediaTek MT6513 / MT6573 / MT6575 / MT6577 | Phones and tablets | None in mainline | SGX531 | **Bring-up**, untried | None yet |
| TI OMAP4430 / OMAP4460 | PandaBoard and other OMAP4 boards | `ti,omap4430-gpu` | SGX540 | **Wanted** | None yet |
| Ingenic JZ4780 | MIPS Creator CI20 | `ingenic,jz4780-gpu` | SGX540 | **Wanted** | None yet |
| Samsung Exynos 3110 (S5PV210) | S5PV210 phones and tablets | None in mainline | SGX540 | **Wanted** | None yet |
| Intel Atom Z2420 / Z2460 | Medfield and Lexington phones and tablets | None in mainline | SGX540 | **Wanted** | None yet |
| Apple A5 / A5X / A6 | iPhone 4S and 5, iPad 2 and 3 | None in mainline | SGX543 | **Wanted** | None yet |
| Sony PS Vita | PS Vita | None in mainline | SGX543 | **Wanted** | None yet |
| Renesas R-Car H1 | R-Car H1 automotive boards | None in mainline | SGX543 | **Wanted** | None yet |
| Apple A6X | iPad (4th generation) | None in mainline | SGX554 | **Wanted** | None yet |
<!-- /cores.json:chips -->

**Supported** chips are tested before every release. **Experimental** ones ship in the
same packages but stay off until a module option turns them on; the detection tool names
the option and what it means. **Bring-up** and **wanted** chips have nothing to install
yet. [CORES.md](CORES.md) says what each status means and what each core can do.

An ID that isn't in this table, but whose chip has an SGX, is worth an issue: say which
machine it is and paste the `lspci -nn` line or the `compatible` string.
