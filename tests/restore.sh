#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Offline smoke test of source selection, clean failure and patch replay.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd -P)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
fixture=$tmp/fixture
repo=$tmp/upstream
workspace="$tmp/work tree"
common=$workspace/kernel_ossi_mainline/ossi-7.3/common

expect_error() {
    if "$@" >"$tmp/log" 2>&1; then
        echo "Expected an error running $*" >&2
        exit 1
    fi
}

mkdir -p "$fixture/additions/drivers"
cp "$here"/{restore.sh,verify.py,check-archive.py} "$fixture/"
echo board > "$fixture/additions/drivers/board.c"
git init -q "$repo"
echo old > "$repo/Makefile"
mkdir "$repo/bin"
echo tool > "$repo/bin/tool"
chmod +x "$repo/bin/tool"
ln -s bin/tool "$repo/tool"
git -C "$repo" add Makefile bin tool
git -C "$repo" -c user.name=Test -c user.email=test@example.invalid \
    -c commit.gpgSign=false commit -qm fixture
git -C "$repo" rev-parse HEAD > "$fixture/ACK_REVISION"
git -C "$repo" archive --format=tar.gz HEAD > "$tmp/test archive.tgz"
git -C "$repo" rev-parse 'HEAD^{tree}' > "$fixture/ACK_TREE"
python3 "$fixture/check-archive.py" --show-pins "$tmp/test archive.tgz" |
    sed -n 's/^ACK_FILES_SHA256=//p' > "$fixture/ACK_FILES_SHA256"
# A repack with a different timestamp has the same tree and file digest.
tar -czf "$tmp/repacked.tgz" --mtime=@1 -C "$repo" Makefile bin tool
python3 "$fixture/check-archive.py" "$tmp/repacked.tgz"
cp "$fixture/ACK_FILES_SHA256" "$tmp/good-digest"
echo wrong > "$fixture/ACK_FILES_SHA256"
expect_error python3 "$fixture/check-archive.py" "$tmp/repacked.tgz"
mv "$tmp/good-digest" "$fixture/ACK_FILES_SHA256"
echo new > "$repo/Makefile"
git -C "$repo" diff --full-index > "$fixture/ossi.patch"

# A workspace inside another repository must use the kernel source as its root.
git init -q "$workspace"
expect_error "$fixture/restore.sh" "$workspace" "$tmp/missing"
expect_error "$fixture/restore.sh" "$workspace" "$fixture/ACK_REVISION"
expect_error "$fixture/restore.sh" "$workspace" --git "$workspace"
tar -czf "$tmp/changed.tgz" -C "$repo" Makefile bin tool
expect_error "$fixture/restore.sh" "$workspace" "$tmp/changed.tgz"
grep -q "ACK tree differs" "$tmp/log"
test ! -e "$common"
"$fixture/restore.sh" "$workspace" "$tmp/test archive.tgz"
grep -qx new "$common/Makefile"
grep -qx board "$common/drivers/board.c"
cmp "$fixture/ACK_REVISION" "$common/../ACK_REVISION"
expect_error "$fixture/restore.sh" "$workspace" --git "$repo"

git init -q "$tmp/local"
"$fixture/restore.sh" "$tmp/local" --git "$repo"
diff -r "$common" "$tmp/local/kernel_ossi_mainline/ossi-7.3/common"
echo unexpected >> "$common/drivers/board.c"
expect_error python3 "$fixture/verify.py" "$common"
echo invalid > "$fixture/ossi.patch"
expect_error "$fixture/restore.sh" "$tmp/retry" --git "$repo"
test -z "$(ls -A "$tmp/retry/kernel_ossi_mainline/ossi-7.3")"
echo "Restore tests passed"
