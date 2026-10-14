# PL061 GPIO simulator block

`structo::sim::gpio_pl061` (`include/structo/sim/blocks/gpio_pl061.hpp`) models the Arm PL061 8-pin GPIO on the
[sim framework](sim.md). Its register map is `structo::arch::arm::pl061_regs` (`arch/arm/gpio_pl061.hpp`).
Freestanding-safe: no allocation, function-pointer callbacks only.

## Usage

```cpp
structo::sim::gpio_pl061 gpio;
structo::sim::bus<4, 2> bus;
(void)bus.try_map(0x0903'0000, gpio.registers("gpio0"));   // QEMU virt's GPIO address; 4 KiB window

// Output sink: called whenever a pin that is currently an OUTPUT changes.
// levels = level of all 8 pins, changed = bitmask of the output pins that moved (e.g. drive an LED model).
gpio.set_output_sink(&on_pins, &board);

// Combined interrupt line (level, high while (RIS & IE) != 0).
gpio.irq().connect(&set_gic_spi, &gic);

gpio.set_input(3, true);          // external world drives pin 3 (only visible while pin 3 is an input)
gpio.set_inputs(0b0000'1010);     // or all 8 at once
auto levels = gpio.pins();        // what the guest would read from GPIODATA (mask 0xff)
```

## Rule set

| Offset | Register | Behaviour |
|---|---|---|
| 0x000-0x3FC | `GPIODATA` | Address bits [9:2] are a pin mask. Read: pin levels & mask. Write: updates the output latch for masked pins. Offset must be word aligned, access size <= 4. |
| 0x400 | `GPIODIR` | 1 = output. Reset 0. |
| 0x404 | `GPIOIS` | 1 = level-sensitive, 0 = edge. |
| 0x408 | `GPIOIBE` | 1 = both edges (edge mode). |
| 0x40C | `GPIOIEV` | Edge: 1 rising / 0 falling. Level: 1 high / 0 low. |
| 0x410 | `GPIOIE` | Interrupt mask. |
| 0x414/0x418 | `GPIORIS`/`GPIOMIS` | Raw / masked status, read-only. |
| 0x41C | `GPIOIC` | Write 1 clears **edge** latches only; level interrupts follow the pin. |
| 0x420 | `GPIOAFSEL` | Storage only; `alt_function()` exposes it. Alternate functions are not modelled. |
| 0xFE0.. | PeriphID0-3, PCellID0-3 | 0x61 0x10 0x04 0x00 / 0x0D 0xF0 0x05 0xB1. |

1. Pin level = output latch for outputs, external level for inputs. The latch keeps its value while a pin is an input
   and becomes visible when it turns into an output.
2. Edges are detected on any pin-level change, whatever the cause (host `set_input`, guest `GPIODATA` write, `GPIODIR`
   change), so an output can trigger its own interrupt.
3. Reset clears registers, latch and interrupts; external input levels are kept.
4. All registers are 8 bits wide; upper bits are RAZ/WI. Unmapped offsets inside the window read 0 and ignore writes.
   No security checks (put a TZPC/TZASC filter in front if needed).

## Limits
No pad electrical modelling (pull-ups, open-drain, contention), no alternate-function routing, no glitch/debounce,
and register layout is from memory of the PL061 TRM.
