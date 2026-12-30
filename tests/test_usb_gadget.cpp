// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// USB device mode: usb_gadget and its functions, on one end of a simulated cable whose other end is this library's own
// host stack. The cable moves packets and checks their data toggles, and the device end is either an ideal controller
// or the DWC2 driver on a model of that core's registers.

#include <gtest/gtest.h>

#include "test_cell.hpp"
#include "usb_test_memory.hpp"

#include <structo/hw/dwc2_udc.hpp>
#include <structo/hw/ram_disk.hpp>
#include <structo/usb/cdc_acm.hpp>
#include <structo/usb/gadget.hpp>
#include <structo/usb/gadget_dfu.hpp>
#include <structo/usb/gadget_disk.hpp>
#include <structo/usb/gadget_serial.hpp>
#include <structo/usb/mass_storage.hpp>
#include <structo/usb/usb_host.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#if RELOCO_HAS_COROUTINES

using namespace structo;
using namespace structo::hw;

namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using usb_sim::test_memory;

enum class answer : u8 { ack, nak, stall };

struct in_packet {
  answer how = answer::nak;
  std::size_t size = 0;
  bool data1 = false;
};

// ---------------------------------------------------------------------------------------------
// An ideal device controller: transfers move as packets come.
// ---------------------------------------------------------------------------------------------

struct ideal_udc {
  struct endpoint {
    reloco::optional<usb_transfer &> t{};
    std::size_t done = 0;
    unsigned mps = 64;
    bool open = false, halted = false, data1 = false;
  };
  reloco::optional<usb_device_handlers> handlers{};
  reloco::array<endpoint, 16> eps{}; // OUT n at 2n, IN n at 2n + 1
  usb_speed max_speed = usb_speed::high;
  u8 endpoints = 7;
  u8 address = 0, next_address = 0;
  unsigned toggle_errors = 0;

  static std::size_t index_of(const usb_pipe &p) noexcept {
    return std::size_t{2} * p.endpoint + (p.direction == usb_direction::in ? 1 : 0);
  }
  void finish(std::size_t i, usb_status st) noexcept {
    if (!eps[i].t)
      return;
    usb_transfer &t = *eps[i].t;
    eps[i].t.reset();
    t.complete(st, eps[i].done);
  }

  // ---- packets ----
  [[nodiscard]] bool connected() const noexcept { return handlers.has_value(); }
  void bus_reset(bool high) noexcept {
    address = next_address = 0;
    for (std::size_t i = 2; i < eps.size(); ++i)
      eps[i].open = false;
    for (std::size_t i = 0; i < eps.size(); ++i)
      finish(i, usb_status::cancelled);
    const usb_device_handlers h = *handlers;
    h.bus(usb_bus_event::reset, high ? usb_speed::high : usb_speed::full);
  }
  void setup(const reloco::array<u8, 8> &b) noexcept {
    eps[0].halted = eps[1].halted = false;
    eps[0].data1 = eps[1].data1 = true;
    finish(0, usb_status::cancelled);
    finish(1, usb_status::cancelled);
    const usb_device_handlers h = *handlers;
    h.setup(usb_setup_packet::from_bytes(b));
  }
  answer out(unsigned ep, reloco::span<const u8> data, bool data1) noexcept {
    const std::size_t i = std::size_t{2} * ep;
    if ((ep != 0 && !eps[i].open) || eps[i].halted)
      return answer::stall;
    if (!eps[i].t)
      return answer::nak;
    if (data1 != eps[i].data1)
      ++toggle_errors;
    eps[i].data1 = !eps[i].data1;
    usb_transfer &t = *eps[i].t;
    const std::size_t left = t.buffer.size() - eps[i].done;
    const std::size_t n = data.size() < left ? data.size() : left;
    for (std::size_t k = 0; k < n; ++k)
      t.buffer[eps[i].done + k] = data[k];
    eps[i].done += n;
    if (data.size() > left)
      finish(i, usb_status::babble);
    else if (data.size() < eps[i].mps || data.size() == left)
      finish(i, usb_status::ok);
    return answer::ack;
  }
  in_packet in(unsigned ep, reloco::span<u8> buf) noexcept {
    const std::size_t i = std::size_t{2} * ep + 1;
    if ((ep != 0 && !eps[i].open) || eps[i].halted)
      return {answer::stall};
    if (!eps[i].t)
      return {answer::nak};
    usb_transfer &t = *eps[i].t;
    const std::size_t left = t.buffer.size() - eps[i].done;
    in_packet p{answer::ack, left < eps[i].mps ? left : eps[i].mps, eps[i].data1};
    for (std::size_t k = 0; k < p.size; ++k)
      buf[k] = t.buffer[eps[i].done + k];
    eps[i].data1 = !eps[i].data1;
    eps[i].done += p.size;
    if (ep == 0)
      address = next_address;
    if (p.size == left)
      finish(i, usb_status::ok);
    return p;
  }
  void service() noexcept {}

  // ---- the driver's side ----
  usb_device_limits limits() const noexcept { return {endpoints, endpoints, max_speed}; }
  reloco::result<void> connect(const usb_device_handlers &h) noexcept {
    RELOCO_UNSAFE("disconnect() drops the handlers, and the gadget calls it before it goes") {
      handlers = *reloco::unsafe_unbound(&h);
    }
    return {};
  }
  void disconnect() noexcept {
    handlers.reset();
    for (std::size_t i = 0; i < eps.size(); ++i)
      finish(i, usb_status::cancelled);
  }
  reloco::result<void> open(const usb_pipe &p) noexcept {
    const std::size_t i = index_of(p);
    eps[i].open = true;
    eps[i].halted = eps[i].data1 = false;
    eps[i].mps = p.max_packet;
    return {};
  }
  void close(const usb_pipe &p) noexcept {
    eps[index_of(p)].open = false;
    finish(index_of(p), usb_status::cancelled);
  }
  void set_halt(const usb_pipe &p, bool halt) noexcept {
    const std::size_t i = index_of(p);
    if (p.endpoint == 0) {
      eps[0].halted = eps[1].halted = true;
      return;
    }
    eps[i].halted = halt;
    if (!halt)
      eps[i].data1 = false;
  }
  reloco::result<void> submit(usb_transfer &t) noexcept {
    const std::size_t i = index_of(t.pipe);
    if (!handlers || (t.pipe.endpoint != 0 && !eps[i].open))
      return reloco::unexpected(reloco::error::invalid_state);
    if (eps[i].t)
      return reloco::unexpected(reloco::error::busy);
    RELOCO_UNSAFE("a transfer is cancelled, which unlinks it, or completed before it is destroyed") {
      eps[i].t = test_pin(t);
    }
    eps[i].done = 0;
    return {};
  }
  void cancel(usb_transfer &t) noexcept {
    for (endpoint &e : eps)
      if (e.t && &*e.t == &t)
        e.t.reset();
  }
};

} // namespace

template <> struct structo::hw::usb_device_traits<ideal_udc> {
  static usb_device_limits limits(const ideal_udc &u) noexcept { return u.limits(); }
  static reloco::result<void> connect(ideal_udc &u, const usb_device_handlers &h) noexcept { return u.connect(h); }
  static void disconnect(ideal_udc &u) noexcept { u.disconnect(); }
  static void set_address(ideal_udc &u, u8 a) noexcept { u.next_address = a; }
  static reloco::result<void> open(ideal_udc &u, const usb_pipe &p) noexcept { return u.open(p); }
  static void close(ideal_udc &u, const usb_pipe &p) noexcept { u.close(p); }
  static void set_halt(ideal_udc &u, const usb_pipe &p, bool h) noexcept { u.set_halt(p, h); }
  static bool halted(const ideal_udc &u, const usb_pipe &p) noexcept { return u.eps[ideal_udc::index_of(p)].halted; }
  static reloco::result<void> submit(ideal_udc &u, usb_transfer &t) noexcept { return u.submit(t); }
  static void cancel(ideal_udc &u, usb_transfer &t) noexcept { u.cancel(t); }
};

namespace {

// ---------------------------------------------------------------------------------------------
// The DWC2 core's registers in device mode, with Internal DMA and dedicated FIFOs.
// ---------------------------------------------------------------------------------------------

struct RELOCO_POINTER sim_dwc2_device {
  struct ep {
    u32 ctl = 0, intr = 0, tsiz = 0, dma = 0;
    bool data1 = false, enabled = false, nak = true, stall = false;
  };
  const test_memory &mem;
  // knobs
  u32 id = 0x4F54330Au;
  u32 cfg2 = (2u << 3) | (7u << 10);
  u32 cfg4 = (1u << 25) | (7u << 26);
  u32 cfg1 = 0;
  u32 depth = 1024;
  bool stop_after_setup = false; // older cores disable endpoint 0 with the SETUP packet, newer ones go on
  // observations
  unsigned toggle_errors = 0;
  unsigned bad = 0;
  unsigned resets = 0;

  u32 gahbcfg = 0, gusbcfg = 0, gintmsk = 0, latched = 0, gotgint = 0;
  u32 dcfg = 0, dctl = 2, dsts = 0, diepmsk = 0, doepmsk = 0, daintmsk = 0;
  u32 rx_fifo = 0, np_fifo = 0;
  reloco::array<u32, 8> tx_fifo{};
  reloco::array<ep, 16> eps{}; // OUT n at 2n, IN n at 2n + 1
  u8 address = 0;

  explicit sim_dwc2_device(const test_memory &m RELOCO_LIFETIMEBOUND) noexcept : mem(m) {}

  u32 daint() const noexcept {
    u32 v = 0;
    for (std::size_t i = 0; i < eps.size(); ++i)
      if ((eps[i].intr & (((i & 1) != 0 ? diepmsk : doepmsk) | 0)) != 0)
        v |= 1u << (i / 2 + ((i & 1) != 0 ? 0 : 16));
    return v;
  }
  u32 gintsts() const noexcept {
    u32 v = latched;
    const u32 d = daint() & daintmsk;
    v |= (d & 0xFFFF) != 0 ? 1u << 18 : 0;
    v |= (d >> 16) != 0 ? 1u << 19 : 0;
    v |= gotgint != 0 ? 1u << 2 : 0;
    v |= (gusbcfg & (1u << 30)) != 0 ? 0 : 1u; // host mode unless forced
    return v;
  }
  bool irq_line() const noexcept { return (gahbcfg & 1) != 0 && (gintsts() & gintmsk) != 0; }

  u32 read32(std::size_t off) noexcept {
    if (off >= 0x900 && off < 0xD00) {
      const ep &e = eps[2 * ((off & 0x1FF) / 0x20 % 8) + (off < 0xB00 ? 1 : 0)];
      switch (off & 0x1F) {
      case 0x00:
        return e.ctl | (e.enabled ? 1u << 31 : 0) | (e.nak ? 1u << 17 : 0) | (e.stall ? 1u << 21 : 0);
      case 0x08:
        return e.intr;
      case 0x10:
        return e.tsiz;
      case 0x14:
        return e.dma;
      default:
        ++bad;
        return 0;
      }
    }
    switch (off) {
    case 0x004:
      return gotgint;
    case 0x008:
      return gahbcfg;
    case 0x00C:
      return gusbcfg;
    case 0x010:
      return 1u << 31;
    case 0x014:
      return gintsts();
    case 0x018:
      return gintmsk;
    case 0x040:
      return id;
    case 0x044:
      return cfg1;
    case 0x048:
      return cfg2;
    case 0x04C:
      return depth << 16;
    case 0x050:
      return cfg4;
    case 0x800:
      return dcfg;
    case 0x804:
      return dctl;
    case 0x808:
      return dsts;
    case 0x818:
      return daint();
    case 0x81C:
      return daintmsk;
    default:
      ++bad;
      return 0;
    }
  }

  void write_ep(std::size_t i, std::size_t reg, u32 v) noexcept {
    ep &e = eps[i];
    const bool in = (i & 1) != 0;
    switch (reg) {
    case 0x00:
      e.ctl = v & ~((1u << 17) | (1u << 21) | (0x3Fu << 26));
      if (i >= 2)
        e.stall = (v & (1u << 21)) != 0;
      else if ((v & (1u << 21)) != 0)
        e.stall = true; // endpoint 0: only a SETUP packet ends it
      if ((v & (1u << 28)) != 0 && i >= 2)
        e.data1 = false;
      if ((v & (1u << 26)) != 0)
        e.nak = false;
      if ((v & (1u << 27)) != 0) {
        e.nak = true;
        if (in && e.enabled)
          e.intr |= 1u << 6;
      }
      if ((v & (1u << 31)) != 0) {
        if ((v & (1u << 30)) != 0 || (gahbcfg & (1u << 5)) == 0 || (e.dma & 3) != 0)
          ++bad;
        if (in && e.enabled) // reprogrammed while it worked
          ++bad;
        if (!in && i != 0 && (e.tsiz & 0x7FFFF) % (v & 0x7FF) != 0)
          ++bad;
        if (in && i >= 2 && ((v >> 22) & 0xF) != i / 2)
          ++bad;
        e.enabled = true;
      }
      if ((v & (1u << 30)) != 0) {
        // Endpoint 0 OUT cannot be disabled; an OUT endpoint needs the global NAK first, an IN one its own.
        if (i == 0 || !e.enabled || (!in && (latched & (1u << 7)) == 0) || (in && !e.nak))
          ++bad;
        e.enabled = false;
        e.intr |= 1u << 1;
      }
      break;
    case 0x08:
      e.intr &= ~v;
      break;
    case 0x10:
      e.tsiz = v;
      break;
    case 0x14:
      e.dma = v;
      break;
    default:
      ++bad;
    }
  }
  void write32(std::size_t off, u32 v) noexcept {
    if (off >= 0x900 && off < 0xD00) {
      write_ep(2 * ((off & 0x1FF) / 0x20 % 8) + (off < 0xB00 ? 1 : 0), off & 0x1F, v);
      return;
    }
    if (off >= 0x104 && off < 0x124) {
      tx_fifo[(off - 0x104) / 4] = v;
      return;
    }
    switch (off) {
    case 0x004:
      gotgint &= ~v;
      break;
    case 0x008:
      gahbcfg = v;
      break;
    case 0x00C:
      gusbcfg = v;
      break;
    case 0x010:
      if ((v & 1) != 0) { // core reset
        ++resets;
        gahbcfg = gintmsk = latched = gotgint = dcfg = daintmsk = diepmsk = doepmsk = 0;
        dctl = 2;
        address = 0;
        eps = {};
      }
      break;
    case 0x014:
      latched &= ~v;
      break;
    case 0x018:
      gintmsk = v;
      break;
    case 0x024:
      rx_fifo = v;
      break;
    case 0x028:
      np_fifo = v;
      break;
    case 0x800:
      dcfg = v;
      if (((v >> 4) & 0x7F) == 0)
        address = 0;
      break;
    case 0x804:
      if ((v & (1u << 9)) != 0)
        latched |= 1u << 7;
      if ((v & (1u << 10)) != 0)
        latched &= ~(1u << 7);
      dctl = v & ~(3u << 9);
      break;
    case 0x810:
      diepmsk = v;
      break;
    case 0x814:
      doepmsk = v;
      break;
    case 0x81C:
      daintmsk = v;
      break;
    case 0xE00:
      break;
    default:
      ++bad;
    }
  }

  // ---- packets ----
  bool connected() const noexcept { return (gusbcfg & (1u << 30)) != 0 && (dctl & 2) == 0; }
  void bus_reset(bool high) noexcept {
    address = 0;
    for (std::size_t i = 0; i < eps.size(); ++i)
      eps[i].stall = false;
    latched |= (1u << 12) | (1u << 13);
    dsts = high && (dcfg & 3) == 0 ? 0 : (dcfg & 3) == 3 ? 3u << 1 : 1u << 1;
  }
  void setup(const reloco::array<u8, 8> &b) noexcept {
    if (!eps[0].enabled) {
      ++bad; // a device must always be ready for a SETUP packet
      return;
    }
    put(0, b.as_span());
    eps[0].stall = eps[1].stall = false;
    eps[0].nak = eps[1].nak = true;
    eps[0].data1 = eps[1].data1 = true;
    if (stop_after_setup)
      eps[0].enabled = false;
    eps[0].intr |= 1u << 3;
  }
  void put(std::size_t i, reloco::span<const u8> data) noexcept {
    const auto to = mem.window(eps[i].dma, data.size());
    for (std::size_t k = 0; k < data.size(); ++k)
      to[k] = data[k];
    eps[i].dma += static_cast<u32>((data.size() + 3) & ~std::size_t{3});
  }
  answer out(unsigned n, reloco::span<const u8> data, bool data1) noexcept {
    ep &e = eps[std::size_t{2} * n];
    if (e.stall || (n != 0 && (e.ctl & (1u << 15)) == 0))
      return answer::stall;
    if (!e.enabled || e.nak || (latched & (1u << 7)) != 0)
      return answer::nak;
    if (data1 != e.data1)
      ++toggle_errors;
    e.data1 = !e.data1;
    const u32 size_mask = n == 0 ? 0x7F : 0x7FFFF;
    const u32 size = e.tsiz & size_mask, packets = (e.tsiz >> 19) & (n == 0 ? 1 : 0x3FF);
    if (packets == 0 || data.size() > size)
      ++bad;
    e.tsiz = (e.tsiz & ~(size_mask | (n == 0 ? 1u << 19 : 0x3FFu << 19))) | ((packets - 1) << 19) |
             (size - static_cast<u32>(data.size()));
    const u32 mps = n == 0 ? 64 : e.ctl & 0x7FF;
    if (packets == 1 || data.size() < mps) {
      e.enabled = false;
      e.nak = true;
      e.intr |= 1;
    }
    put(std::size_t{2} * n, data);
    return answer::ack;
  }
  in_packet in(unsigned n, reloco::span<u8> buf) noexcept {
    ep &e = eps[std::size_t{2} * n + 1];
    if (e.stall || (n != 0 && (e.ctl & (1u << 15)) == 0))
      return {answer::stall};
    if (!e.enabled || e.nak)
      return {answer::nak};
    const u32 size = e.tsiz & (n == 0 ? 0x7F : 0x7FFFF), packets = (e.tsiz >> 19) & 0x3FF;
    const u32 mps = n == 0 ? 64 : e.ctl & 0x7FF;
    const u32 now = size < mps ? size : mps;
    if (packets == 0 || packets != (size == 0 ? 1 : (size + mps - 1) / mps))
      ++bad;
    const in_packet p{answer::ack, now, e.data1};
    const auto from = now != 0 ? mem.window(e.dma, now) : reloco::span<u8>{};
    for (std::size_t k = 0; k < now; ++k)
      buf[k] = from[k];
    e.dma += now;
    e.data1 = !e.data1;
    e.tsiz = ((packets - 1) << 19) | (size - now);
    if (n == 0)
      address = static_cast<u8>((dcfg >> 4) & 0x7F);
    if (packets == 1) {
      e.enabled = false;
      e.intr |= 1;
    }
    return p;
  }
};

struct RELOCO_POINTER dwc2_env {
  const test_memory &mem;
  const test_cell<sim_dwc2_device> &hw;
  u32 read32(std::size_t off) const noexcept { return hw->read32(off); }
  void write32(std::size_t off, u32 v) const noexcept { hw->write32(off, v); }
  usb_dma_buffer dma_alloc(std::size_t size, std::size_t align) const noexcept { return mem.dma_alloc(size, align); }
  void dma_free(const usb_dma_buffer &b) const noexcept { mem.dma_free(b); }
  void barrier() const noexcept {}
  reloco::local_task<void> delay_ms(unsigned) const noexcept { co_return; }
};

// ---------------------------------------------------------------------------------------------
// The two device ends a test can have, each with a driver handle and the packets.
// ---------------------------------------------------------------------------------------------

struct ideal_end {
  const test_cell<ideal_udc> udc{};
  const usb_device_controller_ref ref{*udc};
  ideal_udc &wire() const noexcept { return *udc; }
  void service() const noexcept {}
  void full_speed() const noexcept { udc->max_speed = usb_speed::full; }
  void check() const { EXPECT_EQ(udc->toggle_errors, 0u); }
};

template <bool StopAfterSetup> struct dwc2_end {
  const test_memory mem{};
  const test_cell<sim_dwc2_device> hw{mem};
  const dwc2_env env{mem, hw};
  const test_cell<dwc2_udc<dwc2_env>> udc;
  const usb_device_controller_ref ref{*udc};
  explicit dwc2_end(const dwc2_device_config &cfg = small()) : udc(env, cfg) { hw->stop_after_setup = StopAfterSetup; }
  static dwc2_device_config small() noexcept {
    dwc2_device_config c;
    c.rx_fifo_words = 200;
    c.tx_fifo_words = {256, 256, 256, 0, 0, 0, 0, 0};
    c.buffer_bytes = 2000; // so that long transfers go in pieces
    return c;
  }
  sim_dwc2_device &wire() const noexcept { return *hw; }
  void service() const noexcept {
    for (int i = 0; i < 20 && hw->irq_line(); ++i)
      udc->irq();
  }
  void full_speed() const noexcept {}
  void check() const {
    EXPECT_EQ(hw->toggle_errors, 0u);
    EXPECT_EQ(hw->bad, 0u);
    EXPECT_EQ(mem.violations.get(), 0u);
    udc->disconnect();
    EXPECT_EQ(mem.live_blocks(), 0u);
  }
};

// ---------------------------------------------------------------------------------------------
// The cable, as the host's controller sees it.
// ---------------------------------------------------------------------------------------------

template <typename End> struct RELOCO_POINTER cable {
  const End &end;
  explicit cable(const End &e RELOCO_LIFETIMEBOUND) noexcept : end(e) {}

  struct job {
    reloco::optional<usb_transfer &> t{};
    unsigned stage = 0; // control: 0 setup, 1 data, 2 status
    std::size_t done = 0;
    bool data1 = false;
  };
  reloco::array<job, 8> jobs{};
  reloco::array<bool, 32> toggles{};
  bool high = true;
  bool enabled = false;
  unsigned toggle_errors = 0;
  unsigned stalls = 0;

  static std::size_t toggle_of(const usb_pipe &p) noexcept {
    return std::size_t{2} * p.endpoint + (p.direction == usb_direction::in ? 1 : 0);
  }
  void reset() noexcept {
    toggles = {};
    end.wire().bus_reset(high);
    end.service();
    enabled = true;
  }

  // One packet of a job; whether it moved.
  bool step(std::size_t i) noexcept {
    job j = jobs[i]; // worked on here, and put back unless finished
    usb_transfer &t = *j.t;
    const usb_pipe p = t.pipe;
    if (!end.wire().connected() || end.wire().address != p.address) {
      finish(i, j.done, usb_status::timeout);
      return true;
    }
    reloco::array<u8, 512> buf{};
    const bool control = p.type == usb_transfer_type::control;
    if (control && j.stage == 0) {
      end.wire().setup(t.setup.to_bytes());
      j.stage = t.setup.length != 0 ? 1 : 2;
      j.data1 = true;
      jobs[i] = j;
      return true;
    }
    const bool status = control && j.stage == 2;
    const bool in = status ? !(t.setup.device_to_host() && t.setup.length != 0) : t.is_in();
    const std::size_t left = status ? 0 : t.buffer.size() - j.done;
    const bool data1 = control ? j.data1 : toggles[toggle_of(p)];
    std::size_t n = 0;
    if (in) {
      const in_packet r = end.wire().in(p.endpoint, buf.as_span());
      if (r.how == answer::nak)
        return false;
      if (r.how == answer::stall) {
        ++stalls;
        finish(i, j.done, usb_status::stall);
        return true;
      }
      if (r.data1 != data1)
        ++toggle_errors;
      n = r.size;
      if (n > left) {
        finish(i, j.done, usb_status::babble);
        return true;
      }
      for (std::size_t k = 0; k < n; ++k)
        t.buffer[j.done + k] = buf[k];
    } else {
      n = left < p.max_packet ? left : p.max_packet;
      const answer r = end.wire().out(
          p.endpoint, status ? reloco::span<const u8>{} : reloco::span<const u8>(t.buffer.subspan(j.done, n)), data1);
      if (r == answer::nak)
        return false;
      if (r == answer::stall) {
        ++stalls;
        finish(i, j.done, usb_status::stall);
        return true;
      }
    }
    if (control)
      j.data1 = !data1;
    else
      toggles[toggle_of(p)] = !data1;
    j.done += n;
    jobs[i] = j;
    if (status) {
      if (t.setup.request == usb::request::set_configuration && t.setup.request_type == 0)
        toggles = {};
      finish(i, j.done, usb_status::ok);
    } else if (n < p.max_packet || j.done == t.buffer.size()) {
      if (control) {
        jobs[i].stage = 2;
        jobs[i].data1 = true;
      } else {
        finish(i, j.done, usb_status::ok);
      }
    }
    return true;
  }
  void finish(std::size_t i, std::size_t done, usb_status st) noexcept {
    usb_transfer &t = *jobs[i].t;
    jobs[i] = job{};
    t.complete(st, done);
  }
  void pump() noexcept {
    for (std::size_t i = 0; i < jobs.size(); ++i)
      for (int k = 0; k < 4 && jobs[i].t && step(i); ++k)
        end.service();
    end.service();
  }
};

} // namespace

template <typename End> struct structo::hw::usb_host_traits<cable<End>> {
  using host = cable<End>;
  static unsigned port_count(host &) noexcept { return 1; }
  static reloco::result<usb_port_status> port_status(host &h, unsigned) noexcept {
    usb_port_status s;
    s.connected = h.end.wire().connected();
    s.enabled = h.enabled && s.connected;
    s.speed = h.high ? usb_speed::high : usb_speed::full;
    return s;
  }
  static reloco::local_task<void> reset_port(host &h, unsigned) noexcept {
    h.reset();
    co_return;
  }
  static reloco::result<void> submit(host &h, usb_transfer &t) noexcept {
    for (auto &j : h.jobs)
      if (!j.t) {
        RELOCO_UNSAFE("a transfer is cancelled, which unlinks it, or completed before it is destroyed") {
          j.t = test_pin(t);
        }
        return {};
      }
    return reloco::unexpected(reloco::error::try_again);
  }
  static void cancel(host &h, usb_transfer &t) noexcept {
    for (auto &j : h.jobs)
      if (j.t && &*j.t == &t)
        j = {};
  }
  static void reset_data_toggle(host &h, const usb_pipe &p) noexcept { h.toggles[host::toggle_of(p)] = false; }
};

namespace {

constexpr std::size_t disk_blocks = 64;

/** The board: a serial port and a disk behind one gadget. */
template <typename End> struct board {
  const End end{};
  const test_cell<reloco::array<std::byte, disk_blocks * 512>> medium{};
  const test_cell<ram_disk> disk_device{medium->as_span()};
  const usb::usb_serial_function<> serial{};
  const test_cell<reloco::array<u8, 2048>> disk_buffer{};
  const usb::usb_disk_function disk{block_device_ref(*disk_device), disk_buffer->as_span(), "Test disk"};
  const test_cell<reloco::array<u8, 256>> descriptors{};
  const usb::usb_gadget gadget{end.ref, identity(), descriptors->as_span()};
  const test_cell<reloco::local_task<void>> t_gadget{gadget.run()};
  const test_cell<reloco::local_task<void>> t_rx{serial.run_rx()};
  const test_cell<reloco::local_task<void>> t_tx{serial.run_tx()};
  const test_cell<reloco::local_task<void>> t_disk{disk.run()};

  // The host.
  const test_cell<cable<End>> wire{end};
  const usb_host_controller_ref hc{*wire};
  const usb::usb_host host{hc};
  const test_cell<reloco::array<u8, 512>> cfg{};
  const usb::usb_device dev{hc, cfg->as_span()};

  static usb::gadget_identity identity() noexcept {
    usb::gadget_identity id;
    id.vendor_id = 0x1209;
    id.product_id = 0x0001;
    id.manufacturer = "structo";
    id.product = "Board";
    id.serial = "0123456789AB";
    return id;
  }
  void start(bool with_serial = true, bool with_disk = true) const {
    if (with_serial) {
      EXPECT_TRUE(gadget.add(serial).has_value());
    }
    if (with_disk) {
      EXPECT_TRUE(gadget.add(disk).has_value());
    }
    t_gadget->resume();
    t_rx->resume();
    t_tx->resume();
    t_disk->resume();
  }
  void pump(int n = 50) const {
    for (int i = 0; i < n; ++i)
      wire->pump();
  }
  template <typename T> reloco::result<T> run(reloco::local_task<T> t) const {
    t.resume();
    for (int i = 0; i < 20000 && !t.done(); ++i)
      wire->pump();
    EXPECT_TRUE(t.done());
    if (!t.done())
      return reloco::unexpected(reloco::error::timed_out);
    return t.take();
  }
  bool enumerate() const { return run(host.enumerate(0, dev)).has_value(); }
  void finish() const {
    gadget.stop();
    serial.stop();
    disk.stop();
    EXPECT_TRUE(t_gadget->done());
    EXPECT_TRUE(t_rx->done());
    EXPECT_TRUE(t_tx->done());
    EXPECT_TRUE(t_disk->done());
    EXPECT_EQ(wire->toggle_errors, 0u);
    end.check();
  }
};

template <typename End> class UsbGadget : public ::testing::Test {};
using ends = ::testing::Types<ideal_end, dwc2_end<false>, dwc2_end<true>>;
TYPED_TEST_SUITE(UsbGadget, ends);

TYPED_TEST(UsbGadget, Enumerates) {
  const board<TypeParam> b;
  b.start();
  EXPECT_FALSE(b.gadget.configured());
  ASSERT_TRUE(b.enumerate());
  b.pump();
  EXPECT_TRUE(b.gadget.configured());
  EXPECT_EQ(b.gadget.speed(), usb_speed::high);
  EXPECT_EQ(b.dev.descriptor().vendor_id, 0x1209);
  reloco::array<char, 32> text{};
  auto n = b.run(b.dev.get_string(2, text.as_span()));
  ASSERT_TRUE(n.has_value());
  EXPECT_EQ(reloco::string_view(reloco::span<const char>(text).first(*n)), "Board");
  EXPECT_FALSE(b.run(b.dev.get_string(9, text.as_span())).has_value()); // refused, and the next request works
  EXPECT_TRUE(b.run(b.dev.get_string(3, text.as_span())).has_value());

  // Two interfaces of the serial port and one of the disk, for this speed and the other.
  const auto disk = b.dev.config().find_interface(usb::usb_class::mass_storage);
  ASSERT_TRUE(disk.has_value());
  EXPECT_EQ(disk->number, 2);
  EXPECT_EQ(disk->endpoints[0].max_packet, 512);
  reloco::array<u8, 200> other{};
  const auto size =
      b.run(b.dev.control({0x80, 6, usb::descriptor_type::other_speed_configuration << 8, 0, 200}, other.as_span()));
  ASSERT_TRUE(size.has_value());
  EXPECT_EQ(*size, 98u);
  EXPECT_EQ(other[1], usb::descriptor_type::other_speed_configuration);
  EXPECT_EQ(other[2], 98);
  EXPECT_EQ(other[4], 3);
  b.finish();
}

TYPED_TEST(UsbGadget, StandardRequests) {
  const board<TypeParam> b;
  b.start();
  ASSERT_TRUE(b.enumerate());
  const test_cell<reloco::array<u8, 64>> d{};
  auto ask = [&](u8 type, u8 request, std::uint16_t value, std::uint16_t index, std::uint16_t length) {
    return b.run(b.dev.control({type, request, value, index, length}, d->as_span().first(length)));
  };
  ASSERT_TRUE(ask(0x80, 0, 0, 0, 2).has_value()); // status of the device
  EXPECT_EQ((*d)[0], 0);
  ASSERT_TRUE(ask(0x80, 8, 0, 0, 1).has_value()); // the configuration
  EXPECT_EQ((*d)[0], 1);
  ASSERT_TRUE(ask(0x81, 10, 0, 1, 1).has_value()); // an interface's setting
  EXPECT_FALSE(ask(0x81, 10, 0, 3, 1).has_value());
  // An endpoint can be halted, says so, and recovers.
  ASSERT_TRUE(ask(0x02, 3, 0, 0x81, 0).has_value());
  ASSERT_TRUE(ask(0x82, 0, 0, 0x81, 2).has_value());
  EXPECT_EQ((*d)[0], 1);
  ASSERT_TRUE(ask(0x02, 1, 0, 0x81, 0).has_value());
  ASSERT_TRUE(ask(0x82, 0, 0, 0x81, 2).has_value());
  EXPECT_EQ((*d)[0], 0);
  EXPECT_FALSE(ask(0x82, 0, 0, 0x85, 2).has_value()); // no such endpoint
  EXPECT_FALSE(ask(0x00, 3, 1, 0, 0).has_value());    // remote wake-up is not offered
  EXPECT_FALSE(ask(0x00, 9, 5, 0, 0).has_value());    // no such configuration
  EXPECT_FALSE(ask(0x40, 1, 0, 0, 0).has_value());    // nobody's vendor request
  EXPECT_FALSE(ask(0x21, 0x99, 0, 0, 8).has_value()); // with data, refused after it
  // Without a configuration, the functions rest.
  ASSERT_TRUE(ask(0x00, 9, 0, 0, 0).has_value());
  EXPECT_FALSE(b.gadget.configured());
  EXPECT_FALSE(ask(0x81, 10, 0, 1, 1).has_value());
  ASSERT_TRUE(ask(0x00, 9, 1, 0, 0).has_value());
  EXPECT_TRUE(b.gadget.configured());
  b.finish();
}

TYPED_TEST(UsbGadget, SerialPort) {
  const board<TypeParam> b;
  b.start();
  const test_cell<usb::usb_serial_port<usb::usb_serial_function<>>> port{b.serial};
  const uart_ref uart{*port};
  for (const char c : reloco::string_view("early "))
    ASSERT_TRUE(uart.try_put_byte(static_cast<u8>(c)).has_value());
  ASSERT_TRUE(b.enumerate());
  b.pump();
  EXPECT_FALSE(b.serial.connected());

  const test_cell<usb::cdc_acm<4096, 1024>> acm{};
  ASSERT_TRUE(b.run(acm->attach(b.dev)).has_value());
  EXPECT_TRUE(b.serial.connected());
  const test_cell<usb::cdc_acm_parts<4096, 1024>> parts{acm->split()};
  const test_cell<reloco::local_task<void>> rx{parts->rx.run()};
  const test_cell<reloco::local_task<void>> tx{parts->tx.run()};
  rx->resume();
  tx->resume();
  uart_config line;
  line.baud_rate = 9600;
  line.parity = uart_parity::even;
  ASSERT_TRUE(parts->port.configure(line).has_value());
  b.pump();
  EXPECT_EQ(b.serial.line().baud_rate, 9600u);
  EXPECT_EQ(b.serial.line().parity, uart_parity::even);
  reloco::array<u8, 7> coding{};
  ASSERT_TRUE(b.run(b.dev.control({0xA1, 0x21, 0, 0, 7}, coding.as_span())).has_value());
  EXPECT_EQ(coding[0] | (coding[1] << 8), 9600);

  // What was written before the port was open has arrived now, and more follows, a full packet included.
  for (const char want : reloco::string_view("early ")) {
    const auto c = parts->port.get();
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(static_cast<char>(*c), want);
  }
  unsigned sent = 0, got = 0;
  for (int round = 0; round < 100 && got < 5000; ++round) {
    while (sent < 5000 && uart.try_put_byte(static_cast<u8>(sent * 7)).has_value())
      ++sent;
    b.pump(5);
    while (parts->port.rx_ready()) {
      ASSERT_EQ(parts->port.get().value_or(0), static_cast<u8>(got * 7));
      ++got;
    }
  }
  EXPECT_EQ(got, 5000u);

  // The other way; the board reads late, so the host has to wait.
  sent = got = 0;
  for (int round = 0; round < 200 && got < 5000; ++round) {
    while (sent < 5000 && parts->port.put(static_cast<u8>(sent * 5)).has_value())
      ++sent;
    b.pump(5);
    if (round % 3 != 0)
      continue;
    for (auto c = uart.try_get_byte(); c.has_value(); c = uart.try_get_byte()) {
      ASSERT_EQ(*c, static_cast<u8>(got * 5));
      ++got;
    }
  }
  EXPECT_EQ(got, 5000u);

  acm->detach();
  b.pump();
  b.finish();
  b.pump(); // the host finds the device gone
}

TYPED_TEST(UsbGadget, Disk) {
  const board<TypeParam> b;
  for (std::size_t i = 0; i < b.medium->size(); ++i)
    (*b.medium)[i] = static_cast<std::byte>(i / 512 + i);
  b.start(false);
  ASSERT_TRUE(b.enumerate());
  const test_cell<usb::mass_storage> msc{};
  ASSERT_TRUE(b.run(msc->attach(b.dev)).has_value());
  EXPECT_EQ(msc->block_size(), 512u);
  EXPECT_EQ(msc->block_count(), disk_blocks);

  const test_cell<reloco::array<u8, disk_blocks * 512>> data{};
  ASSERT_TRUE(b.run(msc->read_blocks(0, data->as_span())).has_value());
  for (std::size_t i = 0; i < data->size(); ++i)
    ASSERT_EQ((*data)[i], static_cast<u8>(i / 512 + i)) << i;
  for (std::size_t i = 0; i < 5 * 512; ++i)
    (*data)[i] = static_cast<u8>(i * 3);
  ASSERT_TRUE(b.run(msc->write_blocks(7, reloco::span<const u8>(data->as_span().first(5 * 512)))).has_value());
  for (std::size_t i = 0; i < 5 * 512; ++i)
    ASSERT_EQ((*b.medium)[7 * 512 + i], static_cast<std::byte>(i * 3)) << i;
  EXPECT_EQ((*b.medium)[12 * 512], static_cast<std::byte>(12));
  EXPECT_TRUE(b.run(msc->flush()).has_value());
  b.finish();
}

/** Sends a command as it is, and returns the status byte of the answer. */
struct RELOCO_POINTER raw_disk {
  const usb::usb_device &dev;
  usb_pipe in, out;
  explicit raw_disk(const usb::usb_device &d RELOCO_LIFETIMEBOUND) noexcept : dev(d) {
    const auto itf = d.config().find_interface(usb::usb_class::mass_storage);
    in = d.pipe_for(itf->endpoints[0]);
    out = d.pipe_for(itf->endpoints[1]);
  }
  reloco::local_task<int> command(reloco::array<u8, 16> cdb, reloco::span<u8> data, bool to_host,
                                  std::size_t &moved) const noexcept {
    reloco::array<u8, 31> cbw{'U', 'S', 'B', 'C', 9, 8, 7, 6};
    cbw[8] = static_cast<u8>(data.size());
    cbw[9] = static_cast<u8>(data.size() >> 8);
    cbw[12] = to_host ? 0x80 : 0;
    cbw[14] = 16;
    for (std::size_t i = 0; i < 16; ++i)
      cbw[15 + i] = cdb[i];
    co_await (co_await dev.controller().out(out, reloco::span<const u8>(cbw.as_span()))).to_result();
    if (!data.empty()) {
      const usb_completion c = to_host ? co_await dev.controller().in(in, data)
                                       : co_await dev.controller().out(out, reloco::span<const u8>(data));
      moved = c.actual;
      if (c.status == usb_status::stall)
        co_await co_await dev.clear_halt(to_host ? in : out);
    }
    reloco::array<u8, 13> csw{};
    usb_completion c = co_await dev.controller().in(in, csw.as_span());
    if (c.status == usb_status::stall) {
      co_await co_await dev.clear_halt(in);
      c = co_await dev.controller().in(in, csw.as_span());
    }
    if (!c.ok() || c.actual != 13 || csw[3] != 'S' || csw[4] != 9 || csw[7] != 6)
      co_return -1;
    if (csw[8] + csw[9] * 256u != data.size() - moved)
      co_return -2;
    co_return csw[12];
  }
};

TYPED_TEST(UsbGadget, DiskCommands) {
  const board<TypeParam> b;
  b.start();
  ASSERT_TRUE(b.enumerate());
  const raw_disk raw(b.dev);
  const test_cell<reloco::array<u8, 4096>> data{};
  const test_cell<std::size_t> moved{0u};
  auto send = [&](reloco::array<u8, 16> cdb, std::size_t size, bool to_host = true) {
    *moved = 0;
    return b.run(raw.command(cdb, data->as_span().first(size), to_host, *moved)).value_or(-9);
  };
  auto sense = [&] {
    EXPECT_EQ(send({0x03, 0, 0, 0, 18}, 18), 0);
    return ((*data)[2] << 16) | ((*data)[12] << 8) | (*data)[13];
  };

  // INQUIRY into more room than the answer: a short packet, and the rest reported.
  EXPECT_EQ(send({0x12, 0, 0, 0, 200}, 200), 0);
  EXPECT_EQ(*moved, 36u);
  EXPECT_EQ((*data)[1], 0x80);
  EXPECT_EQ((*data)[16], 'T');
  EXPECT_EQ(send({0x12, 1, 0x80, 0, 200}, 200), 1); // no such page: the endpoint halts instead of data
  EXPECT_EQ(*moved, 0u);
  EXPECT_EQ(sense(), 0x052400);
  EXPECT_EQ(sense(), 0); // told once

  EXPECT_EQ(send({0xFF}, 0), 1);
  EXPECT_EQ(sense(), 0x052000);
  EXPECT_EQ(send({0x28, 0, 0, 0, 0, disk_blocks - 1, 0, 0, 2}, 1024), 1); // past the end
  EXPECT_EQ(sense(), 0x052100);
  EXPECT_EQ(send({0x2A, 0, 0, 0, 0, disk_blocks, 0, 0, 1}, 512, false), 1);
  EXPECT_EQ(sense(), 0x052100);
  EXPECT_EQ(send({0x28, 0, 0, 0, 0, 0, 0, 0, 2}, 512), 2);        // needs more than the host will take
  EXPECT_EQ(send({0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 512, false), 2); // the wrong direction
  EXPECT_EQ(send({0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 2048), 0);       // less than the host expects
  EXPECT_EQ(*moved, 512u);
  EXPECT_EQ(send({0x28}, 0), 0); // nothing at all

  EXPECT_EQ(send({0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32}, 32), 0);
  EXPECT_EQ((*data)[7], disk_blocks - 1);
  EXPECT_EQ(send({0x88, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 1}, 512), 0);
  EXPECT_EQ(send({0x23, 0, 0, 0, 0, 0, 0, 0, 252}, 252), 0);
  EXPECT_EQ(*moved, 12u);
  EXPECT_EQ(send({0x5A, 0, 0x3F, 0, 0, 0, 0, 0, 192}, 192), 0);
  EXPECT_EQ((*data)[3], 0);

  // The host ejects the disk; the board offers it again later.
  EXPECT_EQ(send({0x1B, 0, 0, 0, 2}, 0), 0);
  EXPECT_TRUE(b.disk.ejected());
  EXPECT_EQ(send({0x00}, 0), 1);
  EXPECT_EQ(sense(), 0x023A00);
  EXPECT_EQ(send({0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 512), 1);
  b.disk.insert();
  EXPECT_EQ(send({0x12, 0, 0, 0, 36}, 36), 0); // INQUIRY never fails for this
  EXPECT_EQ(send({0x00}, 0), 1);
  EXPECT_EQ(sense(), 0x062800);
  EXPECT_EQ(send({0x00}, 0), 0);

  // Something that is not a command: the host resets the interface, clears both halts, and it works again.
  reloco::array<u8, 5> noise{};
  auto junk = [&]() -> reloco::local_task<void> {
    co_await (co_await b.dev.controller().out(raw.out, reloco::span<const u8>(noise.as_span()))).to_result();
    const auto r = co_await b.dev.controller().in(raw.in, noise.as_span());
    if (r.status != usb_status::stall)
      co_await reloco::unexpected(reloco::error::invalid_state);
    co_await co_await b.dev.control({0x21, 0xFF, 0, 2, 0});
    co_await co_await b.dev.clear_halt(raw.in);
    co_await co_await b.dev.clear_halt(raw.out);
  };
  EXPECT_TRUE(b.run(junk()).has_value());
  EXPECT_EQ(send({0x00}, 0), 0);
  b.finish();
}

TYPED_TEST(UsbGadget, ResetInTheMiddle) {
  const board<TypeParam> b;
  b.start();
  const test_cell<reloco::array<u8, 16384>> data{};
  for (int round = 0; round < 40; ++round) {
    ASSERT_TRUE(b.enumerate()) << round;
    const test_cell<usb::mass_storage> msc{};
    ASSERT_TRUE(b.run(msc->attach(b.dev)).has_value()) << round;
    // The host gives up at some point of a transfer and starts over.
    reloco::local_task<void> t = msc->read_blocks(0, data->as_span());
    t.resume();
    b.pump(round);
  }
  ASSERT_TRUE(b.enumerate());
  EXPECT_TRUE(b.gadget.configured());
  b.finish();
}

TYPED_TEST(UsbGadget, HostGivesUpOnRequests) {
  const board<TypeParam> b;
  b.start();
  ASSERT_TRUE(b.enumerate());
  reloco::array<u8, 200> d{};
  for (int steps = 0; steps < 6; ++steps) {
    {
      reloco::local_task<std::size_t> t = b.dev.control({0x80, 6, 2 << 8, 0, 200}, d.as_span());
      t.resume();
      for (int i = 0; i < steps; ++i)
        if (b.wire->jobs[0].t)
          b.wire->step(0);
      b.end.service();
    } // cancelled here; the next request replaces it
    const auto n = b.run(b.dev.control({0x80, 6, 1 << 8, 0, 18}, d.as_span().first(18)));
    ASSERT_TRUE(n.has_value()) << steps;
    EXPECT_EQ(*n, 18u);
  }
  b.finish();
}

TYPED_TEST(UsbGadget, FullSpeedBus) {
  const board<TypeParam> b;
  b.wire->high = false;
  b.end.full_speed();
  b.start();
  ASSERT_TRUE(b.enumerate());
  EXPECT_EQ(b.gadget.speed(), usb_speed::full);
  const auto disk = b.dev.config().find_interface(usb::usb_class::mass_storage);
  ASSERT_TRUE(disk.has_value());
  EXPECT_EQ(disk->endpoints[0].max_packet, 64);
  const test_cell<usb::mass_storage> msc{};
  ASSERT_TRUE(b.run(msc->attach(b.dev)).has_value());
  const test_cell<reloco::array<u8, 8192>> data{};
  EXPECT_TRUE(b.run(msc->read_blocks(3, data->as_span())).has_value());
  b.finish();
}

/** Where firmware goes. */
struct dfu_target {
  reloco::array<std::byte, 700> data{};
  std::size_t size = 0;
  bool finished = false;
  reloco::result<void> write(std::size_t offset, reloco::span<const std::byte> piece) noexcept {
    if (reloco::saturating_sum(offset, piece.size()) > data.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    data.as_span().subspan(offset, piece.size()).copy_from(piece);
    return {};
  }
  reloco::result<void> finish(std::size_t n) noexcept {
    size = n;
    finished = true;
    return {};
  }
  reloco::result<std::size_t> read(std::size_t offset, reloco::span<std::byte> out) noexcept {
    const std::size_t n = size - offset < out.size() ? size - offset : out.size();
    out.first(n).copy_from(data.as_span().subspan(offset, n));
    return n;
  }
};

TYPED_TEST(UsbGadget, TakesFirmware) {
  const test_cell<dfu_target> target{};
  reloco::dfu_options options;
  options.transfer_size = 128; // the gadget's buffer has 256
  const usb::usb_dfu_function<dfu_target> dfu{*target, options};
  const usb::usb_dfu_runtime_function runtime{options};
  const board<TypeParam> b;
  ASSERT_TRUE(b.gadget.add(dfu).has_value());
  ASSERT_TRUE(b.gadget.add(runtime).has_value());
  b.start(false, false);
  ASSERT_TRUE(b.enumerate());
  const auto itf = b.dev.config().find_interface(usb::usb_class::application_specific, 1, 2);
  ASSERT_TRUE(itf.has_value());
  EXPECT_EQ(itf->number, 0);

  const test_cell<reloco::array<u8, 300>> d{};
  auto ask = [&](u8 type, u8 request, std::uint16_t value, std::uint16_t length, u8 interface = 0) {
    return b.run(b.dev.control({type, request, value, interface, length}, d->as_span().first(length)));
  };
  auto state = [&]() { return ask(0xA1, 3, 0, 6).value_or(0) == 6 ? (*d)[4] : u8{0xFF}; };
  EXPECT_EQ(state(), 2);
  reloco::local_task<void> done = dfu.finished();
  done.resume();
  for (std::uint16_t block = 0; block < 5; ++block) {
    for (std::size_t i = 0; i < 128; ++i)
      (*d)[i] = static_cast<u8>(i + block);
    ASSERT_TRUE(ask(0x21, 1, block, block == 4 ? 50 : 128).has_value());
    EXPECT_EQ(state(), 5);
  }
  EXPECT_EQ(dfu.received(), 562u);
  EXPECT_FALSE(done.done());
  ASSERT_TRUE(ask(0x21, 1, 5, 0).has_value());
  EXPECT_FALSE(target->finished);
  EXPECT_EQ(state(), 8);
  EXPECT_TRUE(target->finished);
  EXPECT_TRUE(done.done());
  EXPECT_TRUE(dfu.done());
  EXPECT_EQ(target->size, 562u);
  for (std::size_t i = 0; i < 562; ++i)
    ASSERT_EQ(target->data[i], static_cast<std::byte>(i % 128 + i / 128)) << i;
  EXPECT_FALSE(ask(0x21, 1, 0, 128).has_value()); // it waits to be restarted
  EXPECT_FALSE(ask(0xA1, 1, 0, 128).has_value()); // the wrong way round

  // The interface that is there before that.
  EXPECT_FALSE(runtime.is_wanted());
  ASSERT_TRUE(ask(0xA1, 5, 0, 1, 1).has_value());
  EXPECT_EQ((*d)[0], 0);
  EXPECT_FALSE(ask(0x21, 1, 0, 8, 1).has_value());
  reloco::local_task<void> wanted = runtime.wanted();
  wanted.resume();
  EXPECT_FALSE(wanted.done());
  ASSERT_TRUE(ask(0x21, 0, 1000, 0, 1).has_value());
  EXPECT_TRUE(wanted.done());
  b.finish();
}

TYPED_TEST(UsbGadget, SendsFirmware) {
  const test_cell<dfu_target> target{};
  target->size = 300;
  for (std::size_t i = 0; i < 300; ++i)
    target->data[i] = static_cast<std::byte>(i);
  const usb::usb_dfu_function<dfu_target> dfu{*target};
  const board<TypeParam> b;
  ASSERT_TRUE(b.gadget.add(dfu).has_value());
  b.start(false, false);
  ASSERT_TRUE(b.enumerate());
  const test_cell<reloco::array<u8, 300>> d{};
  auto ask = [&](std::uint16_t block, std::uint16_t length) {
    return b.run(b.dev.control({0xA1, 2, block, 0, length}, d->as_span().first(length)));
  };
  EXPECT_FALSE(ask(0, 300).has_value()); // more than the gadget has room for
  EXPECT_EQ(ask(0, 200).value_or(0), 200u);
  EXPECT_EQ(ask(1, 200).value_or(0), 100u);
  EXPECT_EQ((*d)[99], static_cast<u8>(299));
  ASSERT_TRUE(ask(0, 200).has_value());
  ASSERT_TRUE(b.enumerate()); // the host starts over
  EXPECT_EQ(ask(0, 200).value_or(0), 200u);
  b.finish();
}

TEST(UsbGadgetCore, NeedsAFunctionAndRoom) {
  const test_cell<ideal_udc> udc{};
  const usb_device_controller_ref ref{*udc};
  const test_cell<reloco::array<u8, 256>> room{};
  const usb::usb_serial_function<> s1{}, s2{};
  auto run = [](reloco::local_task<void> t) {
    t.resume();
    return t.done() ? t.take() : reloco::result<void>{};
  };
  {
    const usb::usb_gadget g(ref, {}, room->as_span());
    EXPECT_EQ(run(g.run()).error(), reloco::error::invalid_state);
    ASSERT_TRUE(g.add(s1).has_value());
    ASSERT_TRUE(g.add(s2).has_value());
    udc->endpoints = 3; // two serial ports need four IN endpoints
    EXPECT_EQ(run(g.run()).error(), reloco::error::capacity_exceeded);
    EXPECT_FALSE(udc->connected());
  }
  udc->endpoints = 7;
  const usb::usb_gadget small(ref, {}, room->as_span().first(128));
  ASSERT_TRUE(small.add(s1).has_value());
  ASSERT_TRUE(small.add(s2).has_value()); // 141 bytes of descriptors
  EXPECT_EQ(run(small.run()).error(), reloco::error::capacity_exceeded);
  const usb::usb_gadget unbound(usb_device_controller_ref{}, {}, room->as_span());
  ASSERT_TRUE(unbound.add(s1).has_value());
  EXPECT_FALSE(run(unbound.run()).has_value());
}

// ---------------------------------------------------------------------------------------------
// What only the DWC2 driver can get wrong.
// ---------------------------------------------------------------------------------------------

struct dwc2_fixture {
  const dwc2_end<false> end{};
  const reloco::cell<unsigned> setups{0};
  const reloco::cell<unsigned> events{0};
  const reloco::cell<usb_setup_packet> last{};
  const reloco::cell<usb_bus_event> last_event{};
  static void on_setup(const dwc2_fixture &f, const usb_setup_packet &s) noexcept {
    f.setups.set(f.setups.get() + 1);
    f.last.set(s);
  }
  static void on_bus(const dwc2_fixture &f, usb_bus_event e, usb_speed) noexcept {
    f.events.set(f.events.get() + 1);
    f.last_event.set(e);
  }
  usb_device_handlers handlers() const noexcept RELOCO_LIFETIMEBOUND {
    return {reloco::function_ref<void(const usb_setup_packet &)>(reloco::nontype<&dwc2_fixture::on_setup>, *this),
            reloco::function_ref<void(usb_bus_event, usb_speed)>(reloco::nontype<&dwc2_fixture::on_bus>, *this)};
  }
  ~dwc2_fixture() { end.udc->disconnect(); }
};

TEST(Dwc2Udc, ChecksTheCore) {
  const dwc2_fixture f;
  f.end.hw->id = 0x12345678;
  EXPECT_EQ(f.end.udc->connect(f.handlers()).error(), reloco::error::unsupported_operation);
  f.end.hw->id = 0x4F54330A;
  f.end.hw->cfg4 = 7u << 26; // one transmit FIFO for all
  EXPECT_EQ(f.end.udc->connect(f.handlers()).error(), reloco::error::unsupported_operation);
  f.end.hw->cfg4 = (1u << 25) | (7u << 26);
  f.end.hw->depth = 500;
  EXPECT_EQ(f.end.udc->connect(f.handlers()).error(), reloco::error::invalid_argument);
  f.end.hw->depth = 1024;
  f.end.mem.fail_alloc.set(true);
  EXPECT_EQ(f.end.udc->connect(f.handlers()).error(), reloco::error::allocation_failed);
  f.end.mem.fail_alloc.set(false);
  EXPECT_TRUE(f.end.udc->connect(f.handlers()).has_value());
  EXPECT_EQ(f.end.udc->connect(f.handlers()).error(), reloco::error::invalid_state);
  // FIFOs follow one another.
  EXPECT_EQ(f.end.hw->rx_fifo, 200u);
  EXPECT_EQ(f.end.hw->np_fifo, (32u << 16) | 200u);
  EXPECT_EQ(f.end.hw->tx_fifo[0], (256u << 16) | 232u);
  EXPECT_EQ(f.end.hw->tx_fifo[2], (256u << 16) | 744u);
}

TEST(Dwc2Udc, LimitsFollowTheCore) {
  const dwc2_fixture f;
  EXPECT_EQ(f.end.udc->limits().in_endpoints, 3); // FIFOs for no more
  EXPECT_EQ(f.end.udc->limits().out_endpoints, 4);
  f.end.hw->cfg1 = (2u << 4) | (1u << 6); // endpoint 2 is OUT only, 3 IN only
  EXPECT_EQ(f.end.udc->limits().in_endpoints, 1);
  EXPECT_EQ(f.end.udc->limits().out_endpoints, 2);
}

TEST(Dwc2Udc, LastOfSeveralSetupPackets) {
  const dwc2_fixture f;
  ASSERT_TRUE(f.end.udc->connect(f.handlers()).has_value());
  f.end.hw->bus_reset(true);
  f.end.service();
  EXPECT_EQ(f.events.get(), 1u);
  f.end.hw->setup({0x80, 6, 0, 1, 0, 0, 8, 0});
  f.end.hw->setup({0x80, 6, 0, 2, 0, 0, 9, 0}); // before the interrupt handler ran
  f.end.service();
  EXPECT_EQ(f.setups.get(), 1u);
  EXPECT_EQ(f.last.get().length, 9);
  f.end.hw->setup({0x80, 6, 0, 3, 0, 0, 10, 0});
  f.end.service();
  EXPECT_EQ(f.last.get().length, 10);
  EXPECT_EQ(f.end.mem.violations.get(), 0u);
}

TEST(Dwc2Udc, SuspendResumeAndUnplugging) {
  const dwc2_fixture f;
  ASSERT_TRUE(f.end.udc->connect(f.handlers()).has_value());
  f.end.hw->latched |= 1u << 11;
  f.end.service();
  EXPECT_EQ(f.last_event.get(), usb_bus_event::suspend);
  f.end.hw->latched |= 1u << 31;
  f.end.service();
  EXPECT_EQ(f.last_event.get(), usb_bus_event::resume);
  f.end.hw->gotgint = 1u << 2;
  f.end.service();
  EXPECT_EQ(f.last_event.get(), usb_bus_event::disconnect);
  f.end.udc->disconnect();
  EXPECT_EQ(f.end.mem.live_blocks(), 0u);
}

} // namespace

#endif // RELOCO_HAS_COROUTINES
