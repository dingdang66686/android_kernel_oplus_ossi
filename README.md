# OPPO K9 Pro (PEYM00) Linux 7.3 kernel

Start with [the unofficial LineageOS 24.0 build instructions](https://github.com/dingdang66686/android_manifest_ossi)
for workspace setup, pinned drivers, vendor inputs and the Android build.
This repository supplies the PEYM00 Android common kernel changes and
the recipe to build the Android boot device tree from source.

## Source provenance

[ACK_REVISION](ACK_REVISION) pins the
[Android common kernel](https://android.googlesource.com/kernel/common/+/6c1b2710eb24b74ebdd031ff0cedec364e17f95b).
[ossi.patch](ossi.patch) edits 77 existing files. [additions](additions)
contains 70 board files. The MT6893 low-power code and display calibration
recipe draw on the original 4.19 kernel. The clock and GPU adaptations
also use the 6.6 device modules. [Source notes](SOURCES.md) identify both
upstream revisions and the private input required to generate the display
header locally.

## Standalone test

On Linux with Bash, Git, GNU tar, gzip, coreutils, diffutils and Python
3.11+, run this from the repository root. It uses a temporary fixture
without network access, an Android checkout, a phone or vendor files.

```bash
bash tests/restore.sh
```

Expect `Restore tests passed`. The fixture checks source selection,
repacked archives, changed files, paths containing spaces, a nested Git
workspace, a dirty upstream checkout and recovery after a failed patch.

## Restore sources

Use a case-sensitive Linux filesystem and install curl and a C11 host
compiler in addition to the test dependencies. Set WORK to the same
absolute workspace path in every step. Commands below run from this
repository. The restore creates the common directory in a fresh workspace.

```bash
mkdir -p "$WORK"
bash restore.sh "$WORK"
```

The default command fetches the exact Gitiles source archive over HTTPS and
verifies [ACK_TREE](ACK_TREE) and [ACK_FILES_SHA256](ACK_FILES_SHA256)
before unpacking. The archive carries per-request timestamps. These pins
cover file contents, names, executable flags and symbolic links while
allowing a different timestamp or compression level. For offline builds,
supply a cached archive or a local Git repository containing the commit.

```bash
# Choose one of these alternatives to the default command.
bash restore.sh "$WORK" /path/to/common.tar.gz
bash restore.sh "$WORK" --git /path/to/kernel/common
```

The Git path checks the commit and tree IDs, then exports the pinned
commit directly, ignoring the checked-out branch and working tree. If the
commit is missing, fetch it from the upstream kernel/common project first.
The restore compares the patched
files to the Git blob identifiers in the patch and checks every board
addition byte for byte. A failed restore can be retried. Existing common
and ACK_REVISION paths are preserved.

## Build the boot device tree

Once ACK and the two pinned MediaTek trees are available, install
`device-tree-compiler` 1.7.2 and GNU cpp. The [board instructions](board/)
describe the required checkouts and the assembly process.

```bash
python3 board/assemble.py "$WORK" --dtb "$WORK/board.dtb"
```

Use the resulting Android DT table as `BOOT/dtb` for the device input
recipe. This step also checks the exact source text used by the device
build. It needs no phone, extracted boot image or private vendor files.

## Prepare display data

After restoring the vendor inputs as described in android_manifest_ossi,
run the following commands before compiling the kernel.

```bash
python3 prepare-color.py "$WORK"
python3 verify.py "$WORK/kernel_ossi_mainline/ossi-7.3/common"
python3 prepare-color.py --check "$WORK"
```

The generator needs the pinned kernel_mtk6893 source checkout at the
workspace root and the stock file at
`los/lineage-24/vendor/oplus/ossi/proprietary/vendor/etc/cust_color_21061_samsung.xml`.
The XML is supplied by the device input recipe. The script checks the XML
and all three MediaTek source files before building a small host program.
The program records the register writes selected by the original COLOR
driver. It does not access hardware. The result must match the header
validated on A317. An existing matching header can be reused. A different
file is never overwritten.

The board build lives in android_device_oplus_ossi/ack and expects
android_kernel_modules_oplus_ossi to populate the adjacent modules and
midgard directories. Use the manifest repository's build entry point to
compile the kernel, drivers and Android images together.

## Maintenance

For a release, run both verification commands above against the real
workspace, then compile with the pinned module and device revisions.

Consult [COPYING](COPYING), the SPDX notices and the [source notes](SOURCES.md)
when changing the upstream revision or importing new driver code. Keep
private inputs, generated display data and signing material outside this
repository.
