#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Run from a private directory in /tmp on the SR1010. Keep the sampler
# independent of SSH, including the period when management is unreachable.
set -eu
umask 077
cd "${1:?specify a private capture directory}"
test -r /sys/kernel/debug/sr1010_l2
test ! -e trace

carrier() {
	for iface in lan1 lan2 lan3 lan4; do
		read -r state < "/sys/class/net/$iface/carrier"
		printf '%s' "$state"
	done
}

sample() {
	read -r uptime rest < /proc/uptime
	echo "===== t=$uptime links=$(carrier)"
	cat /sys/kernel/debug/sr1010_l2
	for iface in lan-cpu0 lan1 lan2 lan3 lan4; do
		printf '%s ' "$iface"
		ethtool -S "$iface" | awk '
			$1 ~ /^(s00_p08_)?(rx_discarded_frames|rx_unicast_frames|tx_unicast_frames|rx_broadcast_frames|tx_broadcast_frames|rx_crc_align_errors):$/ {
				sub(/^s00_p08_/, "", $1)
				printf "%s%s ", $1, $2
			}
			END { print "" }'
	done
	bridge fdb show br br-lan | grep -v permanent || :
}

initial=$(carrier)
sample > trace
echo "armed $initial" > state
i=0
while [ "$(carrier)" = "$initial" ]; do
	if [ -e stop ] || [ "$i" -ge 600 ]; then
		echo unused > state
		exit 0
	fi
	i=$((i+1))
	sleep 1
done
echo recording > state
i=0
while [ "$i" -lt 156 ] && [ ! -e stop ]; do
	sample >> trace
	i=$((i+1))
	if [ "$i" -lt 60 ]; then
		sleep 1
	else
		sleep 4
	fi
done
dmesg | grep -E 'lan[1-4].*Link is|br-lan: port|NETDEV WATCHDOG' | tail -30 >> trace
echo "done" > state
