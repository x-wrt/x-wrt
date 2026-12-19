#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build outside the kernel tree, using the exact SMI and table helpers of the
# prepared ZTE driver. No kernel or target package is replaced.
set -eu
kernel=$(realpath "${1:?pass the prepared linux-7.3.x directory}")
src="$kernel/drivers/net/ethernet/zte/zx279133-rtl8372n.c"
out=${2:?pass a temporary build directory}
test -s "$kernel/Module.symvers"
mkdir -p "$out"
out=$(realpath "$out")
cp "$(dirname "$0")/sr1010_l2.c" "$out/"
echo 'obj-m := sr1010_l2.o' > "$out/Kbuild"
awk '
  /^#define RTL8372N_/ && !/\\$/ {print; next}
  /^static int rtl8372n_(wait_ready|read_reg|write_reg|modify_reg|table_wait_ready|vlan_read|l2_next_uc)\(/ {emit=1; n++}
  emit {print}
  /^}/ {emit=0}
  END {if (n != 7) exit 1}
' "$src" > "$out/smi.h"
make -C "$kernel" M="$out" ARCH=arm64 \
	CROSS_COMPILE="${CROSS_COMPILE:-aarch64-openwrt-linux-musl-}" modules
