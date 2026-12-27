<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Keyboards, mice and other HID devices

| Header | What it is |
|---|---|
| `hw/hid_report.hpp` | `hid_decoder`: turns HID reports into `input_event`s by the device's report descriptor. C++17, any transport |
| `usb/hid.hpp` | `usb_hid`: the USB class driver, as an [`input_device_ref`](input_device_ref.md) backend. C++20 |

## USB

```cpp
#include <structo/bootldr/usb_stack.hpp>
#include <structo/usb/hid.hpp>

using namespace structo;

// Claims keyboards, mice, tablets and gamepads as usb_stack finds them, also behind hubs.
bool is_input(const app &, const usb::usb_device &d) noexcept { return usb::usb_hid<>::matches(d); }

reloco::local_task<void> input_task(const app &a, const bootldr::usb_stack &, bootldr::usb_device_ptr dev) noexcept {
  const usb::usb_hid<> hid;
  reloco::array<std::uint8_t, 512> scratch;      // for the report descriptor, during attach only
  if (!co_await hid.attach(dev->device(), scratch.as_span()))
    co_return;                                   // no input device the decoder knows
  usb::usb_hid_input port(hid);
  const hw::input_device_ref input{port};
  const auto read = [&]() noexcept {             // called after each report that changed something
    while (const auto e = input.try_read_event())
      a.handle(*e);
  };
  (void)input.set_callback(reloco::function_ref<void()>(read));
  (void)co_await hid.run();                      // until the device is unplugged; held keys are released then
}

(void)stack.add_driver(bootldr::usb_driver::bind<&is_input, &input_task>(a));
```

- A device may have several HID interfaces, as wireless receivers do: one `usb_hid` each, with `attach(dev, scratch, 1)`
  for the second.
- LEDs need a second task next to `run()`: `hid.run_leds()`. Then `input.set_leds(mask)` works.
- USB keyboards send no repeats. Time a held key yourself.
- A reader that falls behind loses nothing: the device is not asked for more reports until the queue has room.
- If a boot keyboard's or mouse's own descriptor cannot be read, the driver uses the boot protocol.

## Other transports

Give `hid_decoder` the report descriptor and then every input report, as HID over I2C or Bluetooth delivers them:

```cpp
hw::hid_decoder<> decoder;
if (const auto r = decoder.parse(descriptor); !r)
  return r;                                      // malformed, too large, or no input device
decoder.decode(report, [&](const hw::input_event &e) noexcept { queue.push(e); });
```

It reads keys (lists and bitmaps), buttons, axes, wheels, hat switches and the tip switch and pressure of the first
finger or pen. It skips media keys, further fingers and vendor pages. At most 32 keys are tracked at once.

Tested with simulated devices, and in QEMU with `usb-kbd` and `usb-mouse`
(`examples/baremetal_qemu_virt_drivers`); not yet with physical ones.
