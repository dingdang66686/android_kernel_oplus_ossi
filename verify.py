#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the board patch and additions in a restored ACK common tree."""
from argparse import ArgumentParser
from hashlib import sha1
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
ADDITIONS = HERE / "additions"
COLOR = Path("drivers/gpu/drm/mediatek/ossi-color.h")


def verify(root):
    patch = (HERE / "ossi.patch").read_text()
    paths = set()
    for entry in re.split(r"^diff --git ", patch, flags=re.MULTILINE)[1:]:
        match = re.match(r"a/(\S+) b/\1\nindex [0-9a-f]+\.\.([0-9a-f]{7,40}) 100644\n", entry)
        if not match:
            raise SystemExit(f"Unknown patch entry {entry.splitlines()[0]}")
        name, expected = match.groups()
        path = root / name
        data = path.read_bytes()
        oid = sha1(f"blob {len(data)}\0".encode() + data).hexdigest()
        if path.is_symlink() or not oid.startswith(expected):
            raise SystemExit(f"Patch result differs for {name}")
        paths.add(Path(name))
    if not paths:
        raise SystemExit("No board patch entries found")

    added = 0
    for source in ADDITIONS.rglob("*"):
        if source.is_dir():
            continue
        name = source.relative_to(ADDITIONS)
        if source.is_symlink() or name in paths or name == COLOR:
            raise SystemExit(f"Unexpected board file {name}")
        target = root / name
        if target.is_symlink() or target.read_bytes() != source.read_bytes():
            raise SystemExit(f"Board file differs for {name}")
        added += 1
    print(f"Verified {len(paths)} patched files and {added} additions")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("common", type=Path)
    try:
        verify(parser.parse_args().common)
    except OSError as error:
        raise SystemExit(str(error))
