/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_bi.c - RETIRED in pure-kernel build (2026-12-21).
 *
 * The companion-APK ioctl bridge (/dev/kbridge0) was removed to enforce a
 * zero-userspace, zero-device-node kernel build.  Target-process memory reads
 * are performed entirely in-kernel by nova_aim.c via access_process_vm()
 * (no ptrace, no fd, no syscalls).  This translation unit is intentionally
 * empty: no misc device, no initcall, no symbols, no logs.
 */
