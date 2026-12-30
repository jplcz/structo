<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# TPM 2.0

`structo::tpm` talks to a TPM 2.0 from a boot loader or kernel, without an operating system, allocation or threads: it
measures what is started, keeps keys that only an unchanged system gets back, and counts versions up.

| Header | |
|---|---|
| `tpm/tis.hpp` | The FIFO interface: `tis_mmio` for PCs and SoCs, `tis_spi` and `tis_i2c` for chips on a bus. |
| `tpm/crb.hpp` | The Command Response Buffer of TPMs in firmware. |
| `tpm/tpm2.hpp` | The commands. |
| `tpm/event_log.hpp` | Measured boot, and its log. |
| `tpm/seal.hpp` | Sealed keys. |
| `tpm/rollback_counter.hpp` | A counter for `boot/ab_loader.hpp`. |

```cpp
const structo::tpm::tis_mmio registers(window);    // at 0xFED4'0000 in a PC
const structo::tpm::tis wire(registers, env);      // env: now_ms(), barrier(), relax()
reloco::array<std::byte, 1024> buffer;
structo::tpm::tpm2 tpm(wire, buffer);
RELOCO_RETURN_IF_ERROR(tpm.startup());             // does no harm if the firmware did it
RELOCO_RETURN_IF_ERROR(tpm.self_test());
```

Everything waits until the TPM is done. Most commands take milliseconds, a new RSA key seconds: `seal` and `unseal` use
an elliptic curve key for that reason.

An SPI controller has to keep the chip selected while the TPM asks for time (`spi_transfer::waits`). Those in structo
can; `spi_designware` only with a chip select that software controls.

## Measured boot

A PCR cannot be set, only extended, so its value stands for everything that was measured into it. The log says what
that was. `measurer` does both, in all the banks that the TPM has:

```cpp
structo::tpm::event_log log(memory);               // some KiB that the next program gets too
RELOCO_RETURN_IF_ERROR(log.begin(*tpm.active_banks()));     // or resume() a log that is there
structo::tpm::measurer measure(tpm, log, log.banks());
RELOCO_RETURN_IF_ERROR(measure(8, structo::tpm::event::ipl, kernel, "kernel 6.1"));
RELOCO_RETURN_IF_ERROR(measure.separate(8));       // what follows is somebody else's
```

Measure a program before you start it. The log has the format of the TCG PC Client specification, which UEFI and Linux
use. `event_log_reader::replay` computes the PCR that a log leads to: if the TPM has another one, the log is wrong.

## Sealed keys

`seal` wraps a secret of up to 128 bytes so that only this TPM opens it, only while the chosen PCRs have certain values,
and only with the PIN if there is one. The TPM checks both; it locks itself after too many wrong PINs. The result is not
secret: store it anywhere.

- After an update the PCRs change. Seal the key again before that, with `expected_pcrs` for the new system.
- Extend one of the PCRs once you have the key, so that nobody after you gets it.
- The secret crosses the wires to the TPM as it is: there are no encrypted sessions, since reloco has no key agreement
  that a TPM knows. Somebody who opens the machine can read it there. Use a PIN, or a TPM in the CPU.
- The PIN's HMAC is reloco's own without a `RELOCO_CRYPTO_*` macro, which is **not meant for security**: choose a crypto
  library.

## Rollback protection

`tpm::rollback_counter` is a counter for [A/B boot](ab_boot.md). It belongs to the platform, so only the first program
can use it: `lock()` it, and call `tpm.disable_platform()`, before starting the next one. The firmware of a PC has done
that already; there, use a counter of the owner (`nv::counter`, `nv_increment`).

## What is not here

Attestation (quotes, endorsement certificates), encrypted sessions, and the resource manager that several programs using
one TPM need. `tpm.open()` and `tpm.run()` send other commands.

## Tests

`tests/test_tpm.cpp` runs everything against [swtpm](https://github.com/stefanberger/swtpm), if that is installed,
behind models of the registers. [`examples/baremetal_qemu_virt_tpm`](../examples/baremetal_qemu_virt_tpm/README.md) does
it in a kernel on QEMU, for all architectures. The I2C and SPI interfaces have been tried with models only.
