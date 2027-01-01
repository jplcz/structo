// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/**
 * @file ipc_ring.template.h
 * @brief What a port of reloco_ipc_ring.h has to supply, for a side whose caches the other side does not see.
 *
 * Nothing includes this file. Copy it to `detail/porting/ipc_ring.h`, next to reloco_ipc_ring.h or in a directory of
 * your include path, fill it in, and define `RELOCO_IPC_PORT_CUSTOM` for every file of the program that includes the
 * ring.
 *
 * @par What the port can rely on
 * - Each side writes only its own index, and only the producer writes the payload. The three parts are on lines of
 * their own if the lines of the cache have at most 64 bytes and the capacity is a multiple of 64. So `before_read` can
 * drop whole lines: none of them has anything that this side wrote and did not clean.
 * - `before_read` comes after the index was loaded that says that the bytes are there, and on every read.
 * - `after_write` comes before the index is stored that says so. What was written past it stays with this side.
 *
 * @par What it must do
 * - `before_read` must drop the lines, and not clean them first. A processor that fetches ahead must not be able to
 * bring back what it had fetched before the call.
 * - Nothing of the payload may arrive after what `store_own` stores.
 * - `store_own` must look like one write of 64 bits to the other side, which reads the index once: half of a new one,
 *   when it passes 2^32, looks like an attack, and ends the ring. Two stores of 32 bits and then a clean are not one
 *   write: the line can leave the cache between them. Without an instruction that stores 64 bits at once there is one
 *   other way: both sides end, and begin with a new page, before an index reaches 2^32. Then the upper half stays 0,
 * and one store of 32 bits changes the index.
 * - `load_peer` must not give half of a new index either.
 *
 * Below is a sketch for a 32-bit RISC-V with Zicbom and the D extension, whose lines have 64 bytes. It is an example,
 * and nobody has run it.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* One instruction for every line that has a part of the bytes, and then: nothing later overtakes it. */
#define RELOCO_IPC_PORT_LINES(instruction, at, size)                                                                   \
  do {                                                                                                                 \
    const uintptr_t end_ = (uintptr_t)(at) + (size);                                                                   \
    for (uintptr_t line_ = (uintptr_t)(at) & ~(uintptr_t)63; line_ < end_; line_ += 64)                                \
      __asm__ volatile(instruction " (%0)" : : "r"(line_) : "memory");                                                 \
    __asm__ volatile("fence rw, rw" : : : "memory");                                                                   \
  } while (0)

/* Bytes of the other side are about to be read. */
static inline void reloco_ipc_port_before_read(const void *at, size_t size) {
  RELOCO_IPC_PORT_LINES("cbo.inval", at, size);
}

/* Bytes were written, and the other side is about to be told. */
static inline void reloco_ipc_port_after_write(const void *at, size_t size) {
  RELOCO_IPC_PORT_LINES("cbo.clean", at, size);
}

/* The index of the other side. The line can be fetched again between two reads, so the upper half is read twice. */
static inline uint64_t reloco_ipc_port_load_peer(const uint64_t *index) {
  const volatile uint32_t *half = (const volatile uint32_t *)index;
  uint32_t high, low, again;
  reloco_ipc_port_before_read(index, sizeof(*index));
  do {
    high = half[1];
    __asm__ volatile("fence r, r" : : : "memory");
    low = half[0];
    __asm__ volatile("fence r, r" : : : "memory");
    again = half[1];
  } while (high != again);
  __asm__ volatile("fence r, rw" : : : "memory");
  return (uint64_t)high << 32 | low;
}

/* The index of this side, which nobody else writes. */
static inline uint64_t reloco_ipc_port_load_own(const uint64_t *index) { return *(const volatile uint64_t *)index; }

/* Stores the index of this side. fsd writes all 64 bits at once, and two sw do not; the register is only on the way. */
static inline void reloco_ipc_port_store_own(uint64_t *index, uint64_t value) {
  __asm__ volatile("fence rw, w\n\tfld ft0, %1\n\tfsd ft0, %0" : "=m"(*index) : "m"(value) : "ft0");
  reloco_ipc_port_after_write(index, sizeof(*index));
}
