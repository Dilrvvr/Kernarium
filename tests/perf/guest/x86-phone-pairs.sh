#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The /init of one boot of tests/perf/x86_phone_pairs.py. It runs the programs
# the payload's plan names, prints what they print, and powers the guest off.
# The boot base's BusyBox has few applets: cat, dmesg and poweroff are not
# among them.

PATH=/bin:/sbin
export PATH

mkdir -p /proc /sys /dev /tmp
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null
mount -t tmpfs tmpfs /tmp
# Kernel messages would land between the programs' rows.
echo 1 >/proc/sys/kernel/printk

worst=0

replay() {
	while IFS= read -r line || [ -n "$line" ]; do
		printf '%s\n' "$line"
	done <"$1"
}

# program NAME COPIES COMMAND...: the copies run together, and each one's
# output follows its own line.
program() {
	name=$1
	copies=$2
	shift 2
	copy=1
	pids=
	while [ "$copy" -le "$copies" ]; do
		"$@" >"/tmp/$name.$copy" 2>&1 &
		pids="$pids $!"
		copy=$((copy + 1))
	done
	copy=1
	for pid in $pids; do
		wait "$pid"
		status=$?
		printf 'X86PAIR:program %s copy %s status %s\n' "$name" "$copy" "$status"
		replay "/tmp/$name.$copy"
		[ "$status" -eq 0 ] || worst=$status
		copy=$((copy + 1))
	done
}

# The runner writes the plan into the payload.
# shellcheck source=/dev/null
. /payload/x86pair/plan

echo "UML_SESSION_EXIT:$worst"
sync
# PID 1 may not exit: the kernel would panic.
echo o >/proc/sysrq-trigger
sleep 60
echo "X86PAIR:error the guest did not power off"
