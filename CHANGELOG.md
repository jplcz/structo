# Changelog

## Unreleased

## v0.15.0

Needs reloco 0.18.0 and microfmt 0.12.0 or newer.

- New directory `display/` for the firmware of display controllers (`docs/display.md`). It is small enough for RISC-V
  cores without multiplication and division:
  - `video_timing.hpp`: the standard modes of CTA-861 and VESA DMT, the formulas GTF and CVT, and `mode_picker`, which
    finds the best mode that the monitor and the hardware can both do.
  - `edid.hpp`: reads an EDID with CTA-861 and DisplayID extensions, block by block, and gives on each mode at once.
    `edid_writer.hpp` makes one, such as for the model of a monitor.
  - `infoframe.hpp`: the InfoFrames of HDMI (picture, source, sound, HDR), and the packets of DisplayPort for the same.
  - `dp_aux.hpp`: the AUX channel of DisplayPort: registers of the monitor and its EDID, with the retries that real
    monitors need.
  - `dp_link.hpp`: trains the link of DisplayPort 1.1 to 1.4, with slower links for bad cables, and computes what the
    source must send with the picture.
  - `display_connector.hpp`: makes events of the hot-plug wire, and reads the EDID and chooses the mode, with 640x480 if
    all else fails.
- `examples/baremetal_qemu_unit_tests`: unit tests in a kernel on QEMU, for all six architectures, with reloco's test
  framework.
- `fixed_bitmap::count()` and the others that count bits no longer end an AArch64 kernel that was compiled with GCC and
  has floating point off.
- `hw/hid_report.hpp`: a USB device with extreme limits in its report descriptor no longer makes a subtraction overflow.

## v0.14.0

Needs reloco 0.17.0 and microfmt 0.11.0 or newer.

- `reloco_ipc_ring.h` with `RELOCO_IPC_PORT_CUSTOM`: a port for a side whose caches the other side does not see, or that
  has no 64-bit atomics. The page stays the same.
- `reloco_ipc_consumer_init_at` and `ipc_consumer::create_at` go on at a given index after a crash; `index()` tells where
  each side is.
- `commit` and `consume` of a ring's transaction stop the program if they are given more bytes than it has.
- `reloco_ipc_ring.h` compiles as C again.
- `fs/rpmb_files.hpp`: encrypted files in the RPMB of an eMMC or UFS device, which nobody without the keys can read,
  change or set back (`docs/rpmb_files.md`). `fs/rpmb_filesystem.hpp` has them behind `filesystem_ref`.
- `hw::rpmb`:
  - `write` is no longer deceived by an older write that was held back and comes through in its place (CVE-2020-13799).
    It also tries again after an error.
  - Reads and writes several blocks at once, where the eMMC and its controller can. It goes back to one block if that
    fails.
  - Keeps the write counter, so a write has 3 transfers instead of 5.
- `ticket_spin_lock`:
  - Works on 32-bit cores without 64-bit atomics (RV32). Its tickets are as wide as a pointer and may wrap around.
  - `try_lock` sees what the last holder wrote, also on cores that reorder memory accesses.
- The spin locks need no 64-bit atomics for the default limit of `softlock_detector`. A 32-bit target keeps at most
  2^32 - 1 of it.
- `Traits::backoff_limit`, optional, for all spin locks: how many `spin_loop()` calls there are at most between two looks
  at the lock.
- `sdhci_options::max_blocks`, for SD host controllers that fail with more than one block in a command.

## v0.13.0

Needs reloco 0.16.0 and microfmt 0.11.0 or newer.

- `guarded_spin_mutex` and `guarded_rw_spin_mutex` are `Sync` when their value allows it, so a global one passes
  reloco-tidy.

## v0.12.0

Needs reloco 0.15.0 and microfmt 0.11.0 or newer.

- `fs/squashfs.hpp`, `fs/erofs.hpp`, `fs/cpio.hpp`: the read-only filesystems of root partitions and of Linux's
  initramfs, behind `filesystem_ref`. `fs/block_decompressor.hpp` picks the compression formats that are built in.
- `fs/iso9660.hpp`: reads CDs, DVDs and their images, with Rock Ridge and Joliet, and finds what a BIOS or UEFI starts.
- Raw NAND flash as a `block_device_ref` disk, which spreads the wear, replaces bad blocks and survives a loss of power
  (`hw/nand_disk.hpp`), with drivers for SPI NAND and ONFI chips and error correction in software (`docs/nand.md`).
- A sampling profiler, for flame graphs of a kernel (`debug/profiler.hpp`), and code coverage without a C library, for
  `llvm-cov` and `gcov` (`debug/coverage.hpp`, `debug/coverage_gcov.hpp`; `docs/profiling.md`).
- IPv6 on Ethernet: neighbour discovery, SLAAC, DHCPv6 and multicast listener reports, for TCP and UDP sockets
  (`netstack<Mtu, true>`, `docs/ipv6.md`). Sockets take a `net::ip_address` now, which IPv4 addresses turn into, and
  packet handlers a `net::ip_packet`.
- `hw/ahci.hpp`: a driver for SATA disks and CD/DVD drives on AHCI controllers (`docs/ahci.md`).
- `hw/verity_disk.hpp` and `hw/crypt_disk.hpp`: disks that check everything they read against one hash, or that are
  encrypted, in the formats of Linux's dm-verity and dm-crypt (`docs/disk_layers.md`).
- `hw/raid_md.hpp`: RAID 0, 1 and 5 on the same disks as Linux's md, with rebuilding, scrubbing and new arrays
  (`docs/disk_layers.md`).
- `runtime/kcsan.hpp`: finds data races in a kernel compiled with `-fsanitize=thread`, by watching a sample of its
  memory accesses as Linux's KCSAN does (`docs/kcsan.md`).
- `power/`: CPU frequency, idle states and thermal limits, also from a device tree, with drivers for PSCI, SBI, MWAIT
  and x86 P-states (`docs/power.md`).
- `sync/lock_order.hpp`: finds locks that are taken in different orders, or shared with interrupt handlers in a wrong way
  (`docs/lock_order.md`).
- `acpi/`: reads ACPI tables on x86, Arm and RISC-V: CPUs, interrupt controllers, PCI, NUMA, timers, console and IOMMUs
  (`docs/acpi.md`).
- `tpm/`: TPM 2.0 over memory-mapped registers, SPI and I2C: measured boot with an event log, keys that only an
  unchanged system gets back, and a rollback counter for `boot/ab_loader.hpp` (`docs/tpm.md`). `hw::spi_transfer` has
  `waits` for devices that ask for time.
- `riscv::sbi::client::set_timer` passes all 64 bits of the deadline on RV32.
- `arch/page_table_range.hpp`: a table whose last entry ends at the end of the address space, as the top one with 32-bit
  addresses, is walked, not taken for empty.
- The parsers of disks, images, packets and tables are fuzzed (`docs/fuzzing.md`).

### Fixed

- `boot/elf_loader.hpp`: a damaged image whose tables say they are nearly as long as a number can be is refused. Relocating
  it took nearly for ever.
- `buddy_allocator::allocate_constrained` gave out pages in front of its blocks for a `low_pfn` near the greatest number.
- `mmio_text_console` and `mmio_gpu_command_buffer_device` refuse sizes whose bytes do not fit a `size_t`; they allocated
  too little.

## v0.11.0

- `bootldr/ymodem.hpp`: YMODEM, which sends several files over a serial line with their names and exact sizes.

## v0.10.0

Needs reloco 0.13.0 or newer.

- `usb/gadget_dfu.hpp`: a USB gadget that takes new firmware (DFU 1.1, `dfu-util`).

## v0.9.0

Needs reloco 0.12.0 and microfmt 0.10.0 or newer.

- `boot/decompress.hpp` decompresses zstd, with the new `payload_workspace`; a `reloco::inflate_workspace` still does for
  the other formats.
- `crypto/backends/reloco.hpp`: hashes and ECDSA P-256 over reloco's `digest.hpp` and `signature.hpp`, so with any crypto
  library those support.
- `pci/`: PCI and PCI Express. Configuration space through ECAM or the x86 ports, bus numbering, BAR and bridge window
  placement, MSI and MSI-X (`docs/pci.md`).
- virtio-net, both ends: `virtio_net_driver` for kernels and `virtio_net_function` for hypervisors. Drivers reach their
  device over PCI or MMIO (`pci_transport`, `mmio_transport`); `virtio_pci_device` gives guests any virtio device as a
  PCI function (`docs/virtio_drivers.md`).
- NVMe driver whose namespaces are `block_device_ref` disks (`hw/nvme.hpp`).
- IOMMUs: Arm SMMUv3, the RISC-V IOMMU and Intel VT-d with interrupt remapping (`iommu/`, `docs/iommu.md`), and PCI
  passthrough to guests (`hypervisor/pci_passthrough.hpp`).
- A/B boot with rollback protection (`boot/ab_loader.hpp`, `docs/ab_boot.md`), with counters in fuses or RPMB
  (`hw/rpmb.hpp`), and programs in parallel NOR flash (`hw/cfi_flash.hpp`) or on a disk (`boot/block_flash.hpp`).
- I2C and SPI buses with drivers for common controllers, EEPROMs, and SPI NOR flash for reloco's `flash_store` and the
  boot loader (`hw/i2c_ref.hpp`, `hw/spi_ref.hpp`, `hw/spi_nor.hpp`, `docs/i2c_spi.md`).
- SD cards and eMMC as `block_device_ref` disks, with boot partitions and RPMB, on SDHCI controllers
  (`hw/mmc_card.hpp`, `hw/sdhci.hpp`, `docs/mmc.md`).
- USB hubs: `bootldr::usb_stack` manages them by itself, `usb/hub.hpp` does it without the stack (`docs/usb_host.md`).
- USB keyboards, mice, tablets and gamepads (`usb/hid.hpp`), over a HID report decoder for any transport
  (`hw/hid_report.hpp`, `docs/hid.md`).
- USB device mode: the board as a serial port, a disk or both (`usb/gadget*.hpp`), with a driver for DWC2 cores
  (`hw/dwc2_udc.hpp`, `docs/usb_device.md`).
- TCP: `bootldr::tcp_connect` and `tcp_listener` on the network stack, with streams that reloco's TLS, HTTP and MQTT run
  on (`bootldr/tcp_socket.hpp`); `net::tcp_connection` is the protocol without I/O (`docs/tcp.md`). `udp_demux`'s
  `send_datagram` hook is now `send_ip`.
- `debug::gdb_stub`: GDB on a running kernel over a serial port or UDP, for 32- and 64-bit Arm, RISC-V
  and x86 (`docs/gdb_stub.md`).
- Crash dumps: registers, stacks and the log survive a reset (`debug/crash_dump.hpp`), for a report by the next boot or
  a core file for GDB (`scripts/crash_dump.py`, `docs/crash_dump.md`). `log_ring_sink::try_lock`.
- `usb::event` forgets a task that is destroyed while it waits; `notify()` resumed freed memory.
- `xhci_hcd::stop()` resets the controller: a transfer that was still pending could write to freed memory.
- `dma_region.hpp`: memory shared with a device.
- `examples/baremetal_qemu_virt_drivers` runs the device drivers on QEMU's `virt` board.

## v0.8.0

structo now follows reloco's Rust-style memory safety, checked by reloco-tidy. Needs reloco 0.11.0 and microfmt 0.9.0
or newer.

### Breaking

- `bootldr/scheduler.hpp` is gone: the boot loader's components run on `bootldr::reactor`, the build's
  `reloco::io::reactor` (`bootldr/reactor.hpp`). On boards use `structo::io::bare_metal_platform`.
- Operations that trust a raw pointer or address are unsafe functions (`RELOCO_UNSAFE`); many take spans and references
  instead of pointers.
- Shared objects work through `const` access: USB devices and hosts, framebuffers, simulated devices, allocators.
  Custom `*_traits` get `const` contexts.
- USB and boot loader coroutines return `reloco::local_task`.
- `lazy_context` takes `reloco::optional<Context &>` and keeps identities, not pointers, per CPU.

### Added

- Arm GIC drivers: GICv2 and GICv3, the ITS, and the hypervisor interfaces (`docs/gic.md`).
- Arm Generic Timer driver (`docs/generic_timer.md`).
- RISC-V interrupt controllers: PLIC, CLINT, ACLINT, APLIC and IMSIC (`docs/riscv_irq.md`).
- `framebuffer_console` draws Unicode glyphs, 256 and RGB colours and text attributes; `ttf_to_font_header.py` makes
  fonts with chosen character ranges.
- `vt100_callbacks::scrolled_off` reports rows leaving the screen, for a scrollback.
- `ipc_split` mounts both ends of a `reloco_ipc_ring` in one process.

### Changed

- CMake fetches the reloco and microfmt releases this version was tested with, not `master`.
  `JPLCZ_STRUCTO_RELOCO_GIT_TAG` and `JPLCZ_STRUCTO_MICROFMT_GIT_TAG`, now also read from the environment, select
  others.

### Fixed

- The Conan recipe and the vcpkg port ask for reloco and microfmt versions that work.
- The vcpkg port builds: it uses the installed reloco and microfmt (`JPLCZ_STRUCTO_USE_INSTALLED_DEPENDENCIES`).
