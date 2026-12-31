# Kernel source and update notes

[Linux COPYING](COPYING) and the source files' SPDX identifiers and
copyright notices describe the kernel code. Keep the Android common kernel
license files when assembling a complete checkout. The upstream references
below identify source material for maintenance.

| Area | Source |
| --- | --- |
| Baseline and edited files | [Android common](https://android.googlesource.com/kernel/common/+/6c1b2710eb24b74ebdd031ff0cedec364e17f95b) at ACK_REVISION plus ossi.patch |
| MT6885 low power, battery NTC and display COLOR | [MT6893 Linux 4.19](https://github.com/wu17481748/android_kernel_mtk6893/tree/03e0d6e58f5c6326277169005bce08efa8741cd8) |
| Clocks, GPU OPPs, DRAM frequency tables, touch panel events and gralloc ABI | [MT6893 Linux 6.6 device modules](https://github.com/hzyry2046/android_kernel_modules_oplus_mt6893/tree/0e411d1852789e4f1c4f3b3f3e2d90410cfead18) |
| Display calibration | Private PEYM00 vendor input, provided locally through android_device_oplus_ossi |

The [board recipe](board/README.md) uses the 6.6 SoC description,
4.19 project 21061 settings and three ACK binding headers at these same
revisions. The local board fragments and the 7.3 overlay record the
PEYM00 port changes. The recipe generates the full tree and parameter
tables in a temporary directory.

The SPM headers correspond to
`drivers/misc/mediatek/lpm/modules/include/mt6885` in the 4.19 tree.
The 166 resistance values in `mt6359p-ossi-ntc.h` come from
`battery_temp_table` in the [Oplus MT6893R charger driver](https://github.com/wu17481748/android_kernel_mtk6893/blob/03e0d6e58f5c6326277169005bce08efa8741cd8/drivers/power/oplus/v1/charger_ic/oplus_battery_mtk6893R.c),
copyright 2018–2020 Oplus, GPL-2.0-only. The board Makefile in
`drivers/clk/mediatek/ossi` selects the adapted clock sources.

The private panel profile is excluded from the source repository.
[prepare-color.py](prepare-color.py) reproduces the A317 register table
from the stock XML, `drivers/gpu/drm/mediatek/mtk_disp_color.c`,
`mtk_disp_color.h` and `include/uapi/drm/mediatek_drm.h` in the 4.19
checkout. The driver and headers retain the MediaTek GPL-2.0 notices in
that checkout. The generated header retains its original generator comment
for byte-for-byte reproduction. No vendor XML is needed to run the
standalone restore smoke test.

## Reviewing an ACK update

1. Select a specific upstream commit. Confirm its tree ID with
   `git -C "$ACK_REPO" rev-parse "$rev^{tree}"` in a trusted checkout.
2. Fetch the corresponding Gitiles archive and run
   `python3 check-archive.py --show-pins "$archive"`. Check the reported
   tree against the commit before updating ACK_REVISION, ACK_TREE and
   ACK_FILES_SHA256 together. The SHA-256 digest covers entries sorted by
   raw path bytes. Each entry consists of the Git file mode, a space,
   the path, a NUL byte and the binary SHA-256 digest of the file data
   or symbolic link target. Timestamps, owners and gzip metadata are
   excluded.
3. Rebase ossi.patch onto that exact commit. Use a Git diff with
   `--full-index` when regenerating it. Preserve the paths and source
   notices under additions. Keep generated files outside additions.
4. Restore into a fresh directory. Repeat the module import checks, the
   board build and device tests before advancing the release lock.
