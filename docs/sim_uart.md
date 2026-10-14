# PL011 UART simulator block

`structo::sim::pl011` (`include/structo/sim/blocks/pl011.hpp`) is a behavioural PL011 model built on the
[sim framework](sim.md). It uses the register map `structo::arch::arm::pl011_regs` (`arch/arm/uart_pl011.hpp`), the
same one the `pl011_uart` driver uses, so drivers run unchanged against it (see `bus_io_space` in [sim_tz.md](sim_tz.md)).
Freestanding-safe: no allocation, no Lua, function-pointer callbacks only.

## Usage

```cpp
structo::sim::pl011 uart;                       // default config: 24 MHz UARTCLK (baud_rate() only)
structo::sim::bus<4, 2> bus;                    // 4 mappings, 2 filters
(void)bus.try_map(0x0900'0000, uart.registers("uart0"));   // window defaults to 0x1000 bytes

// Sink: receives every transmitted byte (not in loopback). ctx is passed through untouched.
uart.set_tx_sink(&put_to_console, &console);

// UARTINTR line: level, high while (RIS & IMSC) != 0. Wire it to your interrupt controller model.
uart.irq().connect(&set_gic_spi, &gic);

// Host -> guest: bytes typed on the console. Returns false if dropped (see RX rules).
uart.rx_push('x');
uart.rx_push("hello\n");                        // returns the number of accepted bytes
uart.rx_push(0x00, structo::arch::arm::pl011_regs::dr_be);   // a BREAK, flagged in UARTDR[10]

// Line idle for 32 bit times: raises the receive-timeout interrupt (host decides when).
uart.rx_idle();

// Inputs of the modem status lines, given as UARTFR bit positions (fr_cts, fr_dsr, fr_dcd, fr_ri).
uart.set_modem_inputs(structo::arch::arm::pl011_regs::fr_cts);

// Test the guest-visible "TX FIFO full" state: hold bytes until the host drains them.
uart.set_tx_instant(false);
uart.tx_drain(4);                               // transmit up to 4 queued bytes
```

## Rule set

### Registers
| Offset | Register | Behaviour |
|---|---|---|
| 0x000 | `UARTDR` | Read pops RX FIFO: data in [7:0], FE/PE/BE/OE in [11:8] (0 when empty). Write pushes TX FIFO (lost when full). |
| 0x004 | `UARTRSR/ECR` | Read: sticky error flags of popped characters (FE, PE, BE, OE in [3:0]). Any write clears. |
| 0x018 | `UARTFR` | Read-only: CTS/DSR/DCD/RI from `set_modem_inputs`, BUSY (TX FIFO non-empty), RXFE, TXFF, RXFF, TXFE. |
| 0x020 | `UARTILPR` | 8-bit storage only. |
| 0x024/0x028 | `UARTIBRD`/`UARTFBRD` | 16/6 bits; `baud_rate()` = `clk*4 / (64*IBRD + FBRD)`; no real timing. |
| 0x02C | `UARTLCR_H` | 8 bits; bit 4 FEN selects 16-deep FIFOs, otherwise depth 1; `frame()` decodes it. |
| 0x030 | `UARTCR` | Reset 0x300 (TXE, RXE set, UARTEN clear); writable bits 0xFF87. |
| 0x034 | `UARTIFLS` | Reset 0x12 (1/2, 1/2); [2:0] TX, [5:3] RX trigger: 1/8, 1/4, 1/2, 3/4, 7/8 = 2, 4, 8, 12, 14 bytes (reserved = 1/2). |
| 0x038 | `UARTIMSC` | 11-bit mask. |
| 0x03C/0x040 | `UARTRIS`/`UARTMIS` | Raw / masked status (read-only). |
| 0x044 | `UARTICR` | Write 1 clears sticky bits; reads 0. |
| 0x048 | `UARTDMACR` | 3 bits, storage only. |
| 0xFE0.. | PeriphID0-3, PCellID0-3 | 0x11 0x10 0x14 0x00 / 0x0D 0xF0 0x05 0xB1. |

### Transmit
1. Bytes move out of the TX FIFO only while `UARTEN && TXE`; written earlier they wait, and are sent when enabled.
2. Default instant mode drains immediately; `set_tx_instant(false)` keeps them until `tx_drain()`.
3. `CR.LBE` (loopback) routes transmitted bytes into the RX path instead of the sink.
4. Without FIFO enable the FIFO is one byte deep.

### Receive
1. `rx_push` is accepted only while `UARTEN && RXE`; otherwise it returns false.
2. When the FIFO is full the byte is dropped, `RSR.OE` and `OERIS` are set, and false is returned.
3. Error flags given to `rx_push` (FE/PE/BE) travel with the byte and raise `FERIS/PERIS/BERIS`.
4. `rx_idle()` raises `RTRIS` if the RX FIFO is non-empty; cleared by `ICR`, new data, or draining the FIFO.

### Interrupts
1. FIFO-level interrupts are edge-latched: `RXRIS` latches when the RX level rises to the trigger (and stays while it holds), `TXRIS` when the TX level falls to the trigger. Both clear via `ICR` and also drop when the condition goes away. With FIFOs disabled the triggers are 1 (RX) and 0 (TX).
2. After reset the TX FIFO is empty, so `TXRIS` is set.
3. Modem interrupts latch on any change of the corresponding input; cleared by `ICR`.
4. `UARTINTR` = `(RIS & IMSC) != 0`; single combined line, no per-source outputs.

## Limits
No bit-time modelling (baud is informational), no DMA handshakes, no IrDA/SIR, no separate modem output lines
(RTS/DTR), the receive timeout is host-triggered, and `UARTFR` is always read-only. Register layout follows the
public PL011 TRM from memory; check it if you rely on edge cases.

## Testing the real driver
`tests/test_sim_pl011.cpp` runs `structo::arch::arm::pl011_uart` against the model through `bus_io_space`:

```cpp
structo::sim::pl011 uart;
structo::sim::bus<4, 2> fabric;
(void)fabric.try_map(0x0900'0000, uart.registers());
structo::sim::bus_io_space<structo::sim::bus<4, 2>> port(fabric, structo::sim::security_state::non_secure, 0);
structo::io_space_ref<structo::device_io_space> regs(port);
structo::arch::arm::pl011_uart drv(regs, 0x0900'0000);
drv.set_clock_hz(24'000'000);                   // must match what the guest believes UARTCLK is
(void)drv.configure(structo::hw::uart_config{}); // enables UART, TX, RX, FIFOs
```
