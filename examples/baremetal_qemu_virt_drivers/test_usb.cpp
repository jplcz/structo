// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// USB: usb_stack on xHCI (by interrupt) and on OHCI (polled), each with a disk behind two hubs; a keyboard and a mouse
// on xHCI, which run.sh operates.

#include "board.hpp"
#include "platform.hpp"

#include <structo/bootldr/usb_stack.hpp>
#include <structo/hw/ohci_hcd.hpp>
#include <structo/hw/xhci_hcd.hpp>
#include <structo/usb/hid.hpp>
#include <structo/usb/mass_storage.hpp>

#include <reloco/allocator.hpp>
#include <reloco/default_allocator.hpp>
#include <reloco/tlsf_allocator.hpp>

#include <cstdint>

namespace {

alignas(4096) std::byte heap_memory[4 << 20];

/** The heap: coroutine frames and the stack's objects, and DMA memory. One CPU, and interrupt handlers do not allocate.
 */
reloco::tlsf_allocator &heap_allocator() noexcept {
  static reloco::tlsf_allocator allocator{reloco::tlsf_allocator_context()};
  static const bool ready = static_cast<bool>(allocator.context()->add_pool(reloco::span<std::byte>(heap_memory)));
  (void)ready;
  return allocator;
}
const reloco::tlsf_allocator_context &heap() noexcept { return *heap_allocator().context(); }

} // namespace

// The kernel's default allocator (RELOCO_DEFAULT_ALLOCATOR_CUSTOM).
reloco::allocator_ref reloco::reloco_global_alloc::default_allocator() noexcept { return heap_allocator().ref(); }

// Deleting destructors refer to it; nothing here is deleted through one.
void operator delete(void *, std::size_t) noexcept { baremetal_panic("delete", __FILE__, __LINE__, "operator delete"); }

namespace {

namespace usb = structo::usb;
namespace hw = structo::hw;
namespace bootldr = structo::bootldr;
namespace pci = structo::pci;

struct usb_env {
  const bootldr::reactor &reactor;
  volatile std::uint32_t *regs;

  std::uint32_t read32(std::size_t offset) const noexcept { return regs[offset / 4]; }
  void write32(std::size_t offset, std::uint32_t v) const noexcept { regs[offset / 4] = v; }
  hw::usb_dma_buffer dma_alloc(std::size_t size, std::size_t align) const noexcept {
    const auto b = heap().allocate(size, align);
    if (!b)
      return {};
    __builtin_memset(b->ptr, 0, size);
    return {b->ptr, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(b->ptr)), size};
  }
  void dma_free(const hw::usb_dma_buffer &b) const noexcept { heap().deallocate(b.virt, b.size); }
  void barrier() const noexcept { asm volatile("dsb sy" ::: "memory"); }
  reloco::local_task<void> delay_ms(unsigned ms) const noexcept {
    (void)co_await reloco::io::sleep_for(reactor, reloco::duration::from_millis(ms));
  }
};

/** What the tasks report. */
struct seen {
  std::size_t write_size = 8192; ///< Bytes per write command.
  bool input = false;            ///< Wait for a key and for the mouse too.
  mutable unsigned attached = 0;
  mutable unsigned failed = 0;
  mutable unsigned disks = 0;
  mutable std::uint32_t disk_path = 0;
  mutable bool disk_ok = false;
  mutable bool key = false;
  mutable bool moved = false;

  bool done() const noexcept { return disks != 0 && (!input || (key && moved)); }
};

void on_event(const seen &s, bootldr::usb_event_kind kind, unsigned,
              reloco::optional<const bootldr::usb_attached_device &>, const reloco::result<void> &) noexcept {
  if (kind == bootldr::usb_event_kind::attached || kind == bootldr::usb_event_kind::unclaimed)
    ++s.attached;
  if (kind == bootldr::usb_event_kind::enumeration_failed)
    ++s.failed;
}

bool is_disk(const seen &, const usb::usb_device &d) noexcept {
  return d.config().find_interface(usb::usb_class::mass_storage).has_value();
}

reloco::local_task<void> disk_task(const seen &s, const bootldr::usb_stack &, bootldr::usb_device_ptr dev) noexcept {
  usb::mass_storage msc;
  static reloco::array<std::uint8_t, 8192> out, in;
  const auto attached = co_await msc.attach(dev->device());
  if (attached && msc.block_size() == 512) {
    const auto head = co_await msc.read_blocks(0, in.as_span().first(512));
    bool ok = head && in[0] == 'u' && in[1] == 's' && in[2] == 'b';
    for (std::size_t i = 0; i < out.size(); ++i)
      out[i] = static_cast<std::uint8_t>(i * 5 + (i >> 9));
    for (std::size_t at = 0; ok && at < out.size(); at += s.write_size)
      ok = static_cast<bool>(co_await msc.write_blocks(3 + at / 512, out.as_span().subspan(at, s.write_size)));
    ok = ok && co_await msc.read_blocks(3, in);
    for (std::size_t i = 0; i < out.size(); ++i)
      ok = ok && in[i] == out[i];
    s.disk_ok = ok;
  }
  s.disk_path = dev->device().route().path;
  ++s.disks;
}

bool is_input(const seen &, const usb::usb_device &d) noexcept { return usb::usb_hid<>::matches(d); }

reloco::local_task<void> input_task(const seen &s, const bootldr::usb_stack &, bootldr::usb_device_ptr dev) noexcept {
  const usb::usb_hid<> hid;
  static reloco::array<std::uint8_t, 256> scratch;
  if (!co_await hid.attach(dev->device(), scratch.as_span()))
    co_return;
  usb::usb_hid_input port(hid);
  const hw::input_device_ref input{port};
  const auto read = [&s, &input]() noexcept {
    while (const auto e = input.try_read_event()) {
      s.key = s.key || (e->is_key(static_cast<std::uint16_t>(hw::hid_key::a)) && e->is_pressed());
      s.moved = s.moved || *e == hw::make_rel_event(hw::input_axis::x, 7);
    }
  };
  (void)input.set_callback(reloco::function_ref<void()>(read));
  (void)co_await hid.run();
}

template <typename Hcd> bool run_stack(Hcd &hcd, const bootldr::reactor &r, const seen &s) noexcept {
  hw::usb_host_controller_ref ref(hcd);
  bootldr::usb_stack stack(r, ref);
  (void)stack.add_driver(bootldr::usb_driver::bind<&is_disk, &disk_task>(s));
  (void)stack.add_driver(bootldr::usb_driver::bind<&is_input, &input_task>(s));
  stack.on_event<&on_event>(s);
  if (!stack.start())
    return false;
  return board::wait_until(
      [&] {
        hcd.irq();
        (void)r.poll();
        return s.done();
      },
      10000);
}

volatile std::uint32_t *registers(const pci::device &dev) noexcept {
  const pci::function fn(board::config(), dev.where);
  (void)fn.set_command(pci::command::bus_master);
  return reinterpret_cast<volatile std::uint32_t *>(static_cast<std::uintptr_t>(dev.bars[0].cpu_address));
}

} // namespace

void test_usb() noexcept {
  bootldr::reactor r;
  (void)r.open();
  const std::size_t free_before = heap().free_bytes();
  const pci::device *dev = board::find_class(pci::class_code::xhci);
  if (board::check(dev != nullptr, "usb: xHCI found on PCI")) {
    const usb_env env{r, registers(*dev)};
    const pci::function fn(board::config(), dev->where);
    const auto msix = fn.find_msix();
    const auto block = board::allocate_msi(dev->where, 1);
    if (msix && *msix && block) {
      auto window = board::map(dev->bars[(*msix)->table_bar].cpu_address, dev->bars[(*msix)->table_bar].decoded.size);
      structo::io_space_ref<structo::device_io_space> table_regs(window);
      pci::msix_table<> table(table_regs, (*msix)->table_offset, (*msix)->vectors);
      (void)table.set(0, block->message);
      (void)fn.enable_msix(**msix);
    }
    static hw::xhci_hcd<usb_env> hcd(env);
    const seen s{8192, true};
    if (board::check(static_cast<bool>(hcd.start()), "usb: xHCI started")) {
      (void)run_stack(hcd, r, s);
      board::check(s.attached == 5 && s.failed == 0, "usb: hubs, disk, keyboard and mouse enumerated (xHCI)");
      board::check(s.disk_path == 0x32, "usb: the disk is behind both hubs");
      board::check(s.disk_ok, "usb: disk read and written (xHCI)");
      board::check(s.key, "usb: key pressed");
      board::check(s.moved, "usb: mouse moved");
      board::check(block && board::vector_hits[block->first] > 10, "usb: transfers raise MSI-X");
    }
    hcd.stop();
    if (msix && *msix)
      (void)fn.disable_msix(**msix);
  }
  dev = board::find_class(pci::class_code::ohci);
  if (board::check(dev != nullptr, "usb: OHCI found on PCI")) {
    const usb_env env{r, registers(*dev)};
    static hw::ohci_hcd<usb_env> hcd(env);
    // QEMU's OHCI model stops with an unrecoverable error when an endpoint sends more than 34 packets in one pass over
    // the list (real controllers stop at the end of the frame), so write 32 packets at a time.
    const seen s{2048, false};
    if (board::check(static_cast<bool>(hcd.start()), "usb: OHCI started")) {
      board::check(run_stack(hcd, r, s) && s.attached == 3 && s.failed == 0,
                   "usb: two hubs and a disk enumerated (OHCI)");
      board::check(s.disk_ok, "usb: disk read and written (OHCI)");
    }
    hcd.stop();
  }
  board::check(heap().free_bytes() == free_before, "usb: all memory returned");
}
