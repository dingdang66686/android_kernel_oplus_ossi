#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify a Gitiles archive without relying on its per-download timestamps."""
from argparse import ArgumentParser
from hashlib import sha1, sha256
from pathlib import Path
import tarfile


def oid(kind, data):
    return sha1(kind + b" " + str(len(data)).encode() + b"\0" + data).digest()


def tree_id(entries):
    objects = []
    for name, item in entries.items():
        if isinstance(item, dict):
            mode, digest = b"40000", tree_id(item)
            ordering = name + b"/"
        else:
            mode, digest = item
            ordering = name
        objects.append((ordering, mode + b" " + name + b"\0" + digest))
    return oid(b"tree", b"".join(row for _, row in sorted(objects)))


def inspect(archive):
    tree = {}
    files = {}
    with tarfile.open(archive, "r|gz", bufsize=1024 * 128) as src:
        for entry in src:
            path = entry.name.encode("utf-8", "surrogateescape")
            parts = path.split(b"/")
            if any(p in (b"", b".", b"..", b".git") for p in parts):
                raise SystemExit(f"Invalid member path {entry.name!r}")
            items = tree
            directories = parts if entry.isdir() else parts[:-1]
            for part in directories:
                items = items.setdefault(part, {})
                if not isinstance(items, dict):
                    raise SystemExit(f"Conflicting member path {entry.name!r}")
            if entry.isdir():
                continue
            if parts[-1] in items:
                raise SystemExit(f"Repeated member path {entry.name!r}")
            if entry.issym():
                mode = b"120000"
                data = entry.linkname.encode("utf-8", "surrogateescape")
            elif entry.isfile():
                mode = b"100755" if entry.mode & 0o111 else b"100644"
                data = src.extractfile(entry).read()
            else:
                raise SystemExit(f"Unsupported member {entry.name!r}")
            items[parts[-1]] = (mode, oid(b"blob", data))
            files[path] = (mode, sha256(data).digest())
    index = sha256()
    for path, (mode, digest) in sorted(files.items()):
        index.update(mode + b" " + path + b"\0" + digest)
    return tree_id(tree).hex(), index.hexdigest(), len(files)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--show-pins", action="store_true", help="report candidate pins for review")
    args = parser.parse_args()
    try:
        tree, digest, count = inspect(args.archive)
    except (OSError, EOFError, tarfile.TarError) as error:
        raise SystemExit(f"Cannot read archive {args.archive}: {error}")
    if args.show_pins:
        print(f"ACK_TREE={tree}")
        print(f"ACK_FILES_SHA256={digest}")
    else:
        here = Path(__file__).resolve().parent
        if tree != (here / "ACK_TREE").read_text().strip():
            raise SystemExit("ACK tree differs from the pinned commit")
        if digest != (here / "ACK_FILES_SHA256").read_text().strip():
            raise SystemExit("ACK file manifest SHA-256 mismatch")
        print(f"Verified Git tree and SHA-256 manifest for {count} files")
