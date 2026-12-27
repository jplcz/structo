<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# I2C, SPI and SPI NOR flash (`hw/i2c_ref.hpp`, `hw/spi_ref.hpp`)

Drivers for what is on a board's small buses, and for the controllers of these buses. A device driver takes a handle,
`hw::i2c_ref` or `hw::spi_ref`, and does not know which controller is behind it.

All transfers are polled: a call returns when the transfer is over. Only one thread may use a bus at a time.

## I2C

```cpp
hw::i2c_imx<my_env> controller(regs, env, {hw::i2c_imx_divider(66'000'000, 100'000)});
hw::i2c_ref i2c(controller);

RELOCO_ASSIGN_OR_RETURN(const bool there, i2c.probe(0x48));
RELOCO_RETURN_IF_ERROR(i2c.write_read(0x48, reg, value));   // writes, then reads after a repeated start

hw::i2c_eeprom<my_env> eeprom(i2c, 0x50, env, options);     // 24Cxx: read(at, out), write(at, data)
```

| Bus | For | Tested on QEMU |
|---|---|---|
| `hw/i2c_gpio.hpp` | two pins of any board | `vexpress-a9` (32-bit Arm) |
| `hw/i2c_imx.hpp` | NXP i.MX | `sabrelite` (32-bit Arm), `imx8mp-evk` (AArch64) |
| `hw/i2c_designware.hpp` | Synopsys DesignWare, in SoCs of all architectures | no: QEMU has none |
| `arch/x86/smbus_ich.hpp` | SMBus of Intel chipsets | `q35` (i386, x86-64) |

`error::not_found` means that nobody answers at the address, `io_error` that the device refused a byte. An SMBus
controller cannot tell these apart, and has short transfers only: at most three bytes to write, or one byte of command
and 32 of reply. So it cannot use EEPROMs with two address bytes. `max_reply()` and `max_write()` tell the limits.

## SPI

```cpp
hw::spi_sifive<my_env> controller(regs, env, {500'000'000});       // the controller's clock
hw::spi_device device(controller, {0, 0, 25'000'000});             // chip select, mode, highest clock
hw::spi_ref spi(device);

RELOCO_RETURN_IF_ERROR(spi.write_read(command, reply));             // the device stays selected in between
RELOCO_RETURN_IF_ERROR(spi.exchange(out, in));                      // both at the same time
```

| Controller | For | Tested on QEMU |
|---|---|---|
| `hw/spi_gpio.hpp` | four pins of any board | no |
| `hw/spi_cadence.hpp` | Xilinx Zynq, ZynqMP, Versal | `xilinx-zynq-a9` (32-bit Arm), `xlnx-zcu102` (AArch64) |
| `hw/spi_sifive.hpp` | SiFive | `sifive_u` (RV64, RV32) |
| `hw/spi_designware.hpp` | Synopsys DesignWare SSI, in SoCs of all architectures | no: QEMU has none |

DesignWare's own chip select ends a transfer whenever the CPU is late. Give its `Env` a `chip_select()` that drives a
GPIO.

## SPI NOR flash

`hw::spi_nor` finds out by itself what a chip can do (SFDP), and is a `Flash` for reloco's `flash_store` and
`firmware_slots`, and for the [boot loader](ab_boot.md).

```cpp
RELOCO_ASSIGN_OR_RETURN(auto flash, hw::spi_nor<my_env>::try_probe(hw::spi_ref(device), env));
RELOCO_ASSIGN_OR_RETURN(auto settings, reloco::flash_store<hw::spi_nor<my_env>>::open(std::move(flash)));
```

- Old chips do not describe themselves. `spi_nor_options` has what the driver cannot guess from their ID.
- Chips ignore writes to protected sectors. The driver reads back what it wrote and fails with `io_error`;
  `clear_protection()` turns the protection off. `spi_nor_options::verify` turns the reading off.
- Data goes over one line. Quad and octal transfers, and chips with sectors of several sizes, are not supported.

## Tested

[`examples/baremetal_qemu_i2c_spi`](../examples/baremetal_qemu_i2c_spi) boots on the boards of the tables above. What
these say was not tested there runs in unit tests, against simulated registers or pins. None of it ran on hardware.
