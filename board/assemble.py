#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Rebuild the PEYM00 Android boot DT table from pinned public kernel sources."""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ORIGINAL = "03e0d6e58f5c6326277169005bce08efa8741cd8"
MODULES = "0e411d1852789e4f1c4f3b3f3e2d90410cfead18"
BASE_SHA = "28cf80ca7d5ea93bb9e8561cb5a9a679e8bc44e263f0856a27d791c8e20e2271"
DTS_SHA = "f1c6dbd67844e5b6a4580872aacdf5ed0b1a2a105ab95b9a75429fdc6ebfee75"
TABLE_SHA = "b2c867a5846a66ca4356b6f094ca9078866d88329a2cbec0a4b32519d8adefee"


def read_blob(repo, rev, path):
    return subprocess.check_output([
        "git", "--no-replace-objects", "-C", repo, "cat-file", "blob", f"{rev}:{path}"
    ])


def checked(name, data, expected):
    digest = sha256(data).hexdigest()
    if digest != expected:
        raise SystemExit(f"{name} differs from the pinned build ({digest})")
    print(f"{digest}  {name}")


def replace_one(file, original, replacement):
    data = file.read_text()
    if data.count(original) != 1:
        raise SystemExit(f"Unexpected input in {file.name}")
    file.write_text(data.replace(original, replacement))


def prop(text, name):
    match = re.search(r"\b" + re.escape(name) + r"\s*=\s*([^;]+);", text)
    if not match:
        raise SystemExit(f"Missing {name} in the pinned source")
    return match.group(1)


def gauge(sources):
    """Translate the 21061 battery profile and five temperature indices."""
    defaults = sources("bat_setting/mt6893_battery_prop.dtsi")
    charge = sources("cust_mt6893_oplus_charge_21061.dtsi")
    rows = sources("bat_setting/mt6893_21061_battery_table_ext.dtsi")
    params = sources("bat_setting/mt6893_21061_battery_prop_dim2_ext.dtsi")
    lines = ["&mtk_gauge {"]
    for name in ["R_FG_VALUE", "FG_METER_RESISTANCE", "CAR_TUNE_VALUE", "EMBEDDED_SEL",
                 *(f"TEMPERATURE_T{i}" for i in range(5))]:
        dst = name.lower().replace("_", "-")
        lines.append(f"{dst} = {prop(defaults, name)};")
    for i in range(5):
        value = prop(charge, f"g_FG_PSEUDO100_T{i}")
        lines.append(f"g-fg-pseudo100-t{i} = {value};")
    lines.append("active-table = <5>;")
    for i in range(5):
        for suffix in ("_num", "_col", ""):
            name = f"battery0_profile_t{i}{suffix}"
            lines.append(f"{name.replace('_', '-')} = {prop(rows, name)};")
    for name in ("g_PMIC_MIN_VOL", "g_PON_SYS_IBOOT", "g_QMAX_SYS_VOL", "g_FG_PSEUDO100"):
        lines.append(f"{name} = {prop(params, name)};")
    return "\n".join(lines + ["};", ""])


def ntc(source):
    """Convert the precise 4.19 table 7 to millidegrees and divider millivolts."""
    raw = source.split("BTS_Temperature_Table7[] = {", 1)[1].split("};", 1)[0]
    head, tail = raw.split("#if defined(APPLY_PRECISE_NTC_TABLE)")
    precise, rest = tail.split("#else")
    data = head + precise + rest.split("#endif")[1]
    cells = []
    for temp, ohms in re.findall(r"\{\s*(-?\d+)\s*,\s*(\d+)\s*\}", data):
        r = int(ohms)
        mv = (1800 * r + (100000 + r) // 2) // (100000 + r)
        cells.extend([f"({int(temp) * 1000})", str(mv)])
    return "temperature-lookup-table = <" + " ".join(cells) + ">;\n"


def prepare(work, folder):
    """Build only the small dependency set, leaving all checkouts untouched."""
    vendor = work / "kernel_modules_6.6"
    for path in (HERE / "sources.list").read_text().splitlines():
        data = read_blob(vendor, MODULES, "kernel/kernel_device_modules-6.6/" + path)
        target = folder / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)

    mtk = folder / "arch/arm64/boot/dts/mediatek"
    replace_one(mtk / "mt6893.dtsi", "uart0: serial@11002000", "apuart0: uart0: serial@11002000")
    replace_one(mtk / "mt6360.dtsi", "subpmic_mtk: mt6360@34 {",
                "i2c-bus { #address-cells = <1>; #size-cells = <0>;\n"
                "mt6360_pmu: subpmic_mtk: mt6360@34 {")
    replace_one(mtk / "mt6360.dtsi", "};\n&mtk_composite_v4l2_1 {", "}; };\n&mtk_composite_v4l2_1 {")

    def source(path):
        data = read_blob(work / "kernel_mtk6893", ORIGINAL, path).decode()
        return re.sub(r"/\*.*?\*/", "", data, flags=re.S)

    def dts(path):
        return source("arch/arm64/boot/dts/mediatek/" + path)

    # Keep the real MT6360 clients from 6.6, dropping the 4.19 placeholders.
    cust = source("arch/arm64/boot/dts/oplus6893_21061/cust.dtsi")
    cust = cust[:cust.index("subpmic_mtk:subpmic@34")] + "};\n" + cust[cust.index("&i2c6 {"):]
    (folder / "cust.dtsi").write_text(cust)
    (folder / "ossi-gauge.dtsi").write_text(gauge(dts))
    base = dts("mt6893.dts")
    panel = dts("oplus6893_21061.dts")
    (folder / "display.dtsi").write_text(
        "&dispsys_config {\nhelper-name = " + prop(base, "helper-name") +
        ";\nhelper-value = " + prop(panel, "helper-value") + ";\n};\n")
    scp = base.split("scp: scp@10700000 {", 1)[1].split("};", 1)[0]
    (folder / "scp.dtsi").write_text("".join(
        f"{name.replace('_', '-')} = {prop(scp, name)};\n"
        for name in ("scp_mem_tbl", "scp_feature_tbl", "send_table")))
    thermal = "drivers/misc/mediatek/thermal/common/thermal_zones/mtk_ts_bts.c"
    (folder / "ntc.dtsi").write_text(ntc(source(thermal)))
    return mtk


def assemble(work, folder):
    mtk = prepare(work, folder)
    includes = [mtk.parent, mtk, folder / "include", folder, HERE,
                work / "kernel_ossi_mainline/ossi-7.3/common/include"]
    base_source = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-x", "assembler-with-cpp",
        *[f"-I{p}" for p in includes], "-"
    ], input=b'#include "mediatek/mt6893.dts"\n#include "peym00.dtsi"\n', cwd=folder,
       env={"PATH": os.environ["PATH"], "LC_ALL": "C", "TMPDIR": str(folder)})
    base = folder / "base.dtb"
    dtc = ["dtc", "-q", "-q", "-q"]
    subprocess.run([*dtc, "-@", "-I", "dts", "-O", "dtb", "-o", base],
                   input=base_source, check=True)
    checked("MT6893 base", base.read_bytes(), BASE_SHA)
    overlay = folder / "ack.dtbo"
    subprocess.run([*dtc, "-i", folder, "-I", "dts", "-O", "dtb",
                    "-o", overlay, HERE / "ack.dtso"], check=True)
    merged = folder / "ack.dtb"
    subprocess.run(["fdtoverlay", "-i", base, "-o", merged, overlay], check=True)
    # Flattened overlays cannot delete properties.
    for line in (HERE / "delete.list").read_text().splitlines():
        path, name = line.split()
        subprocess.run(["fdtput", "-d", merged, path, name], check=True)
    text = subprocess.check_output([*dtc, "-I", "dtb", "-O", "dts", merged])
    checked("mt6893-ossi.dts", text, DTS_SHA)
    data = subprocess.check_output([*dtc, "-I", "dts", "-O", "dtb"], input=text)
    # Android DT table v0, one entry starting immediately after the 64-byte header.
    header = struct.pack(">16I", 0xd7b7ab1e, 64 + len(data), 32, 32, 1, 32, 2048, 0,
                         len(data), 64, 0, 0, 0, 0, 0, 0)
    checked("BOOT/dtb", header + data, TABLE_SHA)
    return text, header + data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workspace", type=Path)
    parser.add_argument("--dtb", type=Path, help="write a verified BOOT/dtb container")
    parser.add_argument("--dts", type=Path, help="write the verified board source")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        text, table = assemble(args.workspace.resolve(), Path(tmp))
    for dest, data in ((args.dtb, table), (args.dts, text)):
        if dest:
            if dest.is_file() and not dest.is_symlink() and dest.read_bytes() == data:
                continue
            with dest.open("xb") as output:
                output.write(data)


if __name__ == "__main__":
    try:
        main()
    except (OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(str(error))
