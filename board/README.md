# Rebuild the PEYM00 boot device tree

This recipe reproduces the A317r4 `BOOT/dtb` and `RECOVERY/dtb` files.
Both use the same single-entry Android DT table. The phone's stock 4.19
boot image predates the MT6893 port. It cannot substitute for this table.

## Prerequisites

Use Linux, Git, Python 3.11+, GNU cpp and device-tree-compiler 1.7.2
(`dtc`, `fdtoverlay`, `fdtput`). Different compiler versions may print or
order properties differently. Use the same `WORK` as for
[ACK restoration](../README.md#restore-sources). The two public Git
repositories only need to contain the specified objects. A bare Git
repository works. No current branch or local changes are read.

| Directory under WORK | Required source |
| --- | --- |
| `kernel_mtk6893` | [4.19 project 21061](https://github.com/wu17481748/android_kernel_mtk6893/tree/03e0d6e58f5c6326277169005bce08efa8741cd8) at `03e0d6e58f5c6326277169005bce08efa8741cd8` |
| `kernel_modules_6.6` | [6.6 device modules](https://github.com/hzyry2046/android_kernel_modules_oplus_mt6893/tree/0e411d1852789e4f1c4f3b3f3e2d90410cfead18) at `0e411d1852789e4f1c4f3b3f3e2d90410cfead18` |
| `kernel_ossi_mainline/ossi-7.3/common` | [ACK_REVISION](../ACK_REVISION), using `include/dt-bindings/{gpio/gpio.h,reset/ti-syscon.h,thermal/thermal.h}` |

## Generate and test

Run from the kernel repository root. The first command checks all three
stages without writing an output. The second also exports a verified DT
table. Add `--dts "$WORK/mt6893-ossi.dts"` for local inspection if needed.

```bash
python3 board/assemble.py "$WORK"
python3 board/assemble.py "$WORK" --dtb "$WORK/board.dtb"
```

Expected output for both commands

```text
28cf80ca7d5ea93bb9e8561cb5a9a679e8bc44e263f0856a27d791c8e20e2271  MT6893 base
f1c6dbd67844e5b6a4580872aacdf5ed0b1a2a105ab95b9a75429fdc6ebfee75  mt6893-ossi.dts
b2c867a5846a66ca4356b6f094ca9078866d88329a2cbec0a4b32519d8adefee  BOOT/dtb
```

All three checks must pass before exporting either file. Reusing identical
output files is safe. The script refuses to overwrite a different file.
Keep generated files outside the repository.

## Source mapping and maintenance

1. [sources.list](sources.list) selects the MT6893 base and headers below
   `kernel/kernel_device_modules-6.6` in the 6.6 tree. The script adds a
   UART label and an I²C bus wrapper for the MT6360.
2. The 4.19 tree provides `arch/arm64/boot/dts/oplus6893_21061/cust.dtsi`.
   The generator removes legacy PMIC placeholders covered by the 6.6
   drivers. Under `arch/arm64/boot/dts/mediatek`, the MT6893 and
   `oplus6893_21061` sources provide SCP and display settings. Project
   charging and battery profiles supply the gauge parameters. The
   sub-board temperature curve uses the precise table 7 in
   `drivers/misc/mediatek/thermal/common/thermal_zones/mtk_ts_bts.c`.
   No device-specific calibration dump, live property or firmware is read.
3. [peym00.dtsi](peym00.dtsi) assembles the project board nodes,
   [peripherals](ossi-peripherals.dtsi), [thermal zones](ossi-thermal.dtsi)
   and [DMA windows](ossi-dma.dtsi). Compiling with `dtc -@` preserves
   the labels needed by the bootloader.
4. [ack.dtso](ack.dtso) applies the PEYM00 port changes for ACK 7.3.
   [delete.list](delete.list) enumerates obsolete properties removed
   with `fdtput -d` because a flattened overlay cannot remove them.
   The script decompiles the result, checks its text, recompiles it and
   adds the Android DT table header. This overlay runs at build time only.

The intermediate digest guards numeric phandle references. On a base
update, review all cross-references against the new handle map before
changing that digest. Recheck the merged DTS, the Android DT table,
the device input pins and the boot and recovery images together.
