#!/bin/bash
# Makes the kernel source build.sh takes: Linux 6.6.166 from kernel.org with
# Ingenic's X2600 support from their kernel 6.6 SDK. See README.md.
#
#   ./prepare.sh SDK_KERNEL NEW_DIR
#
# SDK_KERNEL  kernel/kernel-6.6 from ingenic-linux-kernel6.6-x2600-v1.0-20250221,
#             as it comes out of the archive (build.sh patches the tree it builds)
# NEW_DIR     where the source goes; must not exist
set -euo pipefail

VERSION=6.6.166
SHA256=b8711627ab54b5bb81f62125a1d811b935640822151b6fa4e9e2598142e974e8
URL=https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$VERSION.tar.xz

SDK=$(realpath "${1:?SDK kernel dir}")
NEW=${2:?new dir}
HERE=$(cd "$(dirname "$0")" && pwd)

die() { echo "prepare: $*" >&2; exit 1; }

[ -f "$SDK/arch/mips/xburst2/Kconfig" ] || [ -d "$SDK/arch/mips/xburst2" ] || die "$SDK is not Ingenic's kernel"
[ ! -e "$SDK/module_drivers/drivers/misc/c5_mcu.c" ] || die "$SDK was built with build.sh: extract it again"
[ ! -e "$NEW" ] || die "$NEW exists"

TAR=${TAR:-$(dirname "$NEW")/linux-$VERSION.tar.xz}
[ -f "$TAR" ] || curl -fL -o "$TAR" "$URL" || die "can't download $URL"
echo "$SHA256  $TAR" | sha256sum -c --quiet || die "$TAR: unexpected checksum"

mkdir -p "$NEW"
tar -xf "$TAR" -C "$NEW" --strip-components=1
# What Ingenic added, then their changes to files Linux has, then what
# 6.6.166 needs changed in both
tar -c -C "$SDK" -T "$HERE/sdk/added.txt" | tar -x -C "$NEW"
for p in changes newer-6.6; do
    patch -d "$NEW" -p1 -s < "$HERE/sdk/$p.patch" || die "$p.patch doesn't apply"
done
echo "$NEW is ready for build.sh"
