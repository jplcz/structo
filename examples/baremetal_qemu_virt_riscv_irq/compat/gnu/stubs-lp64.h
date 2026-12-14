/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Empty on purpose. The riscv64-linux-gnu toolchain ships glibc headers for the lp64d ABI only; the freestanding
 * kernel calls no glibc function and is built for a soft-float ABI (no FPU state to save in its traps), so glibc's
 * <gnu/stubs.h> needs this (empty) list of unimplemented functions to let <stdint.h> through.
 */
