// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file ipc_ring.h
 * @brief The port that test_ipc_ring_port.cpp gives to reloco_ipc_ring.h: it asks the model of the caches there. */

#pragma once

#include <stddef.h>
#include <stdint.h>

uint64_t reloco_ipc_port_load_peer(const uint64_t *index);
uint64_t reloco_ipc_port_load_own(const uint64_t *index);
void reloco_ipc_port_store_own(uint64_t *index, uint64_t value);
void reloco_ipc_port_before_read(const void *at, size_t size);
void reloco_ipc_port_after_write(const void *at, size_t size);
