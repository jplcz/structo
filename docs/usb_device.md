<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# USB device mode

The board is the device on the cable: a PC sees it as a serial port, a disk, or both; or it takes new firmware. C++20 (coroutines).

| Header | What it is |
|---|---|
| `usb/gadget.hpp` | `usb_gadget`: enumeration, descriptors and standard requests, over any device controller |
| `usb/gadget_serial.hpp` | `usb_serial_function`: a serial port (CDC-ACM), as a [`uart_ref`](uart_ref.md) backend |
| `usb/gadget_disk.hpp` | `usb_disk_function`: a disk (mass storage) over any [`block_device_ref`](block_device_ref.md) |
| `usb/gadget_dfu.hpp` | `usb_dfu_function`, `usb_dfu_runtime_function`: takes new firmware (DFU 1.1, `dfu-util`) |
| `hw/dwc2_udc.hpp` | `dwc2_udc<Env>`: device mode of the Synopsys DWC2 core |
| `hw/usb_device_controller_ref.hpp` | The contract for other controllers |

## A serial port and a disk

```cpp
#include <structo/hw/dwc2_udc.hpp>
#include <structo/usb/gadget_disk.hpp>
#include <structo/usb/gadget_serial.hpp>

using namespace structo;

hw::dwc2_udc<my_usb_env> udc(env);                      // the Env of the host drivers: see usb_host.md
hw::usb_device_controller_ref controller(udc);

usb::usb_serial_function<> serial;
usb::usb_disk_function disk(blocks, disk_buffer.as_span(), "Boot disk");

usb::gadget_identity id;
id.vendor_id = 0x1234;                                  // your own
id.product_id = 0x5678;
id.product = "My board";
id.serial = "0123456789AB";
usb::usb_gadget gadget(controller, id, descriptors.as_span()); // 256 bytes is enough for these two
(void)gadget.add(serial);
(void)gadget.add(disk);

// Tasks on the reactor. They live through every reset and reconnection.
//   gadget.run()   serial.run_rx()   serial.run_tx()   disk.run()

usb::usb_serial_port port(serial);
hw::uart_ref uart(port);                                // a console, a log sink, a shell, ...
```

Call `udc.irq()` from the controller's interrupt handler or often from a loop. The gadget, its functions and that handler
must not run at the same time: keep them on one core, with the interrupt masked while a task runs.

To stop: `gadget.stop()` first, then `serial.stop()` and `disk.stop()`; after that the tasks have ended.

- **Serial port:** what is written before a program on the host opens the port waits in the ring; once the ring is full,
  writes fail with `try_again`. `serial.connected()` tells whether the port is open.
- **Disk:** the host caches file system state, so the board must keep off the disk while `gadget.configured()`, until
  `disk.ejected()`. A read-only block device appears write protected.
- **Vendor and product IDs** must be yours to use. The ones in the tests are for tests.

## New firmware (DFU)

`dfu-util -D firmware.bin` sends firmware to a `usb_dfu_function`. The target is a class with `write` and `finish`, as
`reloco/dfu.hpp` shows; `finish` should check a signature, since anybody at the port can send something.

```cpp
usb::usb_dfu_runtime_function detach;      // in the program, beside other functions
co_await detach.wanted();                  // the host wants to send firmware: restart in DFU mode

usb::usb_dfu_function dfu(target);         // in DFU mode, the only function; descriptors need 1024 bytes
co_await dfu.finished();                   // all of it is there; go on running for some 10 ms, then restart
```

## Your own function

A class with `describe`, `enable`, `disable` and `control`, all `const`; `usb/gadget.hpp` documents them and
`gadget_serial.hpp` is an example. `gadget.add` takes up to four.

## DWC2

`dwc2_device_config` has the PHY, the speed limit and the FIFO sizes. Endpoints are numbered in the order the functions
describe them, so give each IN endpoint's FIFO room for its packets: 128 words for high-speed bulk. An endpoint that does
not fit makes the host's SET_CONFIGURATION fail. The serial port uses IN 1 (interrupt) and 2, and OUT 1; a disk added
after it uses IN 3 and OUT 2. On small full-speed cores:

```cpp
hw::dwc2_device_config cfg;
cfg.phy = hw::dwc2_phy::fs_serial;
cfg.rx_fifo_words = 128;
cfg.ep0_tx_fifo_words = 16;
cfg.tx_fifo_words = {16, 64, 64};                       // 288 of the 320 words
```

The core needs Internal DMA and dedicated transmit FIFOs; `connect()` fails with `unsupported_operation` otherwise. The
full-speed cores of many STM32 parts have no DMA. The driver does not touch board details: clocks, PHY power, and VBUS
detection where no pin is wired to it.

## Limits

No isochronous endpoints, alternate settings, remote wake-up, or USB 3.

Tested against this library's own host stack over a simulated cable, with a model of the DWC2 registers
(`tests/test_usb_gadget.cpp`). QEMU has no device-mode controller, and it has not run on hardware or with other hosts yet.
