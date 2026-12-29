/* SPDX-FileCopyrightText: 2026 Jarosław Pelczar

   SPDX-License-Identifier: BSD-2-Clause */

SECTIONS {
  .gcov_info : { __gcov_info_start = .; KEEP(*(.gcov_info)) __gcov_info_end = .; }
}
INSERT AFTER .data;
