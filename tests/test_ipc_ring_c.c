// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file test_ipc_ring_c.c
 * @brief reloco_ipc_ring.h is plain C: this only has to compile, and to have the same page as in C++. */

#include <structo/reloco_ipc_ring.h>

typedef char page_has_192_bytes[sizeof(struct reloco_ipc_spsc_page) == 192 ? 1 : -1];

int ipc_ring_in_c(void);
int ipc_ring_in_c(void) {
  struct reloco_ipc_consumer c;
  return reloco_ipc_consumer_init(&c, 0, 64) == -1 && sizeof(page_has_192_bytes) == 1;
}
