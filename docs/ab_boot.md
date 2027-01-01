<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# A/B boot with rollback protection (`boot/ab_loader.hpp`)

`boot::ab_loader` is the core of a boot loader for devices that update themselves. Two slots hold two versions of a
program. A new version starts on trial, and the old one comes back if the new one does not say that it works. Versions
older than the last security fix are refused, even though they are signed.

The slots and the download are reloco's `firmware_update.hpp`, which the program uses to install an update.

```cpp
boot::otp_rollback_counter counter(otp, 0x40, 4);           // fuses: 32 steps, two copies
boot::ab_loader loader(flash, layout, maker, counter);      // maker: a verifier with the built-in public key
auto image = loader.choose(work);                           // signature, content, trials, epoch
if (!image)
  enter_recovery();
auto program = loader.load(*image, ram);                    // copies it, and checks the copy
RELOCO_UNSAFE("signed, and linked for this address") { boot::start_image(*program, image->slot, 0); }
```

> **Warning:** This is as secure as the signature code. Without a crypto library, reloco uses its own, which is **not
> meant for security**. Choose a library as `reloco/signature.hpp` describes, and protect the boot loader itself.

## Epochs

The counter holds the upper bits of the version, `version >> epoch_shift` (24 by default). Raise them only in a version
that fixes a security hole: a device can then go back to any version since that fix.

The counter goes up when a program with a higher epoch was confirmed and starts again. From then on the other slot has
nothing to go back to until the next update. Have a way to recover.

## Where things go

| Part | Choices |
|---|---|
| Program | `hw/spi_nor.hpp` (SPI NOR), `hw/cfi_flash.hpp` (parallel NOR), `boot/block_flash.hpp` ([eMMC, SD cards](mmc.md), NVMe, any `block_device_ref`), or any `Flash` of reloco |
| Counter | `otp_rollback_counter` (fuses), `rpmb_rollback_counter` (RPMB of eMMC or UFS), `tpm::rollback_counter` ([TPM 2.0](tpm.md#rollback-protection)), or a class with `read()` and `advance_to()` |

- Lock the fuses after `choose()`, if the hardware can. A program could burn all of them otherwise.
- The RPMB counter needs a key that only the boot loader has.
- A counter in ordinary flash protects from nothing.
- Start a watchdog before the program: a program that hangs must be reset to count as a failed trial.

## RPMB (`hw/rpmb.hpp`)

`hw::rpmb<Transport, Env>` reads and writes authenticated blocks of 256 bytes. `Transport` sends and receives frames of
512 bytes: `mmc_card::rpmb_port()` for an [eMMC](mmc.md). `Env` makes the HMAC, with `rpmb_key` or a crypto unit, and
random numbers. `program_key()` works once in the life of a device. NVMe's RPMB has another format and is not supported.

Several blocks can be read and written at once, if the device and its controller can. A write that failed may still be
done later, if somebody between the host and the device wants so (CVE-2020-13799). `write()` is never deceived by such an
older write, but after an error, or a start, write something before you trust what you read; `hw/rpmb.hpp` says more.

## Tested

[`examples/baremetal_qemu_virt_ab_boot`](../examples/baremetal_qemu_virt_ab_boot) goes through updates, a broken version
and a rollback on QEMU, on AArch64, 32-bit Arm, RV64, RV32, x86-64 and i386. Fuses were only simulated;
the RPMB counter runs on QEMU's eMMC in
[`examples/baremetal_qemu_virt_sdhci`](../examples/baremetal_qemu_virt_sdhci).
