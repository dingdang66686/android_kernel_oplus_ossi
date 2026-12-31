#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

usage() {
    echo "Usage: $0 WORKSPACE [ACK_ARCHIVE | --git LOCAL_REPOSITORY]" >&2
    exit 2
}

case $# in
    1) mode=download ;;
    2) [[ $2 != --git && -f $2 ]] || usage; mode=archive ;;
    3) [[ $2 == --git && -d $3 ]] || usage; mode=git ;;
    *) usage ;;
esac
[[ -n $1 ]] || usage
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
dst=$(realpath -- "$1")/kernel_ossi_mainline/ossi-7.3
rev=$(<"$here/ACK_REVISION")
tree=$(<"$here/ACK_TREE")
if [[ ! $rev =~ ^[0-9a-f]{40}$ || ! $tree =~ ^[0-9a-f]{40}$ ]]; then
    echo "Invalid ACK pin" >&2
    exit 1
fi
mkdir -p -- "$dst"
for entry in "$dst/common" "$dst/ACK_REVISION"; do
    if [[ -e $entry || -L $entry ]]; then
        echo "Refusing to replace $entry. Use a fresh workspace." >&2
        exit 1
    fi
done

# Stage alongside the destination. A failed download, unpack or patch should
# leave the workspace reusable, including any separate module directories.
stage=$(mktemp -d "$dst/.restore-XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
mkdir "$stage/common"
if [[ $mode == git ]]; then
    repo=$(realpath -- "$3")
    if [[ $(git --no-replace-objects -C "$repo" cat-file -t "$rev") != commit ]]; then
        echo "Fetch ACK commit $rev into $repo first." >&2
        exit 1
    fi
    if [[ $(git --no-replace-objects -C "$repo" rev-parse "$rev^{tree}") != "$tree" ]]; then
        echo "ACK commit and source tree pins disagree" >&2
        exit 1
    fi
    git --no-replace-objects -C "$repo" archive --format=tar "$rev" |
        tar -xf - -C "$stage/common"
else
    if [[ $mode == download ]]; then
        archive=$stage/common.tar.gz
        curl --proto '=https' --proto-redir '=https' --retry 3 -fLSs \
            "https://android.googlesource.com/kernel/common/+archive/$rev.tar.gz" \
            -o "$archive"
    else
        archive=$(realpath -- "$2")
    fi
    # Gitiles assigns the request time to members of each tar archive.
    python3 "$here/check-archive.py" "$archive"
    tar -xzf "$archive" -C "$stage/common"
fi

# Do not let git apply discover a surrounding workspace repository and
# silently skip paths relative to its top level.
export GIT_CEILING_DIRECTORIES="$stage"
git -C "$stage/common" apply --whitespace=nowarn "$here/ossi.patch"
cp -a "$here/additions/." "$stage/common/"
python3 "$here/verify.py" "$stage/common"
cp "$here/ACK_REVISION" "$stage/"
mv -T "$stage/common" "$dst/common"
mv -T "$stage/ACK_REVISION" "$dst/ACK_REVISION"
echo "Restored ACK $rev. Run prepare-color.py after restoring the vendor inputs."
