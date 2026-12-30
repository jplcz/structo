// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A windowed demo of the virtio-gpu device (`virtio_gpu_function`) presented in an SDL3 window.
//
// The "guest" below is a tiny stand-in for Linux's virtio_gpu driver. Its RAM is a plain byte array,
// and it talks to the device the way a real driver does: through the virtio-mmio registers and a split
// virtqueue (using the library's own `split_virtq_driver`).
//
//   1. GET_DISPLAY_INFO          learns the scanout size
//   2. RESOURCE_CREATE_2D        a width x height B8G8R8X8 resource
//   3. RESOURCE_ATTACH_BACKING   its pixels live in four scattered "RAM bands" (scatter-gather)
//   4. SET_SCANOUT               shows the resource on scanout 0
//   5. every frame: move a box in the backing, then TRANSFER_TO_HOST_2D + RESOURCE_FLUSH of just the
//      changed rectangle (the first frame transfers and flushes everything)
//
// On the host side the device's `Display` is `framebuffer_accel_display`: flushed pixels land in an
// `mmio_framebuffer_device` surface (fills go through a `hw::gpu_accel_ref`), and this program copies
// that surface into an SDL texture each frame.
//
// Usage: sdl3_virtio_gpu_demo [--frames N]   (exit after N frames; handy with SDL_VIDEODRIVER=dummy)
//
// Only built when SDL3 development files are found (see `examples/CMakeLists.txt`).

#include <structo/hypervisor/mmio_framebuffer_device.hpp>
#include <structo/virtio/split_ring.hpp>
#include <structo/virtio/virtio_gpu.hpp>
#include <structo/virtio/virtio_gpu_accel.hpp>
#include <structo/virtio/virtio_mmio.hpp>

#include "sdl3_app.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include <reloco/array.hpp>
#include <reloco/c_file.hpp>
#include <reloco/command_line.hpp>
#include <reloco/lifetime.hpp>

namespace {

using namespace structo;
using namespace structo::virtio;
namespace reg = structo::virtio::mmio_reg;

constexpr std::uint32_t width = 640;
constexpr std::uint32_t height = 480;
constexpr std::uint32_t resource_id = 1;

struct guest_space {};
using gaddr = phys_addr<void, guest_space>;
using gmem = direct_virtq_memory<guest_space>;
using driver_t = split_virtq_driver<guest_space, guest_space, gmem>;
using sg_t = sg_entry<guest_space, std::uint64_t>;
using gmem_traits = virtq_memory_traits<gmem, guest_space>;

// Guest "physical" layout.
constexpr std::uint64_t ram_base = 0x10000;
constexpr std::uint64_t ram_size = 4u << 20;
constexpr std::uint64_t ring_addr = ram_base;         // one ring per queue, 0x1000 apart
constexpr std::uint64_t cmd_buf = ram_base + 0x4000;  // request buffer
constexpr std::uint64_t resp_buf = ram_base + 0x6000; // response buffer
constexpr std::uint32_t ring_size = 8;

// The resource's pixels are scattered over four bands with gaps between them.
constexpr std::uint32_t bands = 4;
constexpr std::uint64_t band_bytes = std::uint64_t{width} * (height / bands) * 4;
constexpr std::uint64_t band_stride = 0x60000;
constexpr std::uint64_t band_base = ram_base + 0x100000;
static_assert(band_bytes <= band_stride, "bands must not overlap");

[[noreturn]] void die(reloco::string_view what) {
  microfmt::println(reloco::c_file::err(), "demo failure: {}", what);
  std::exit(1);
}

using display_t = framebuffer_accel_display<hw::rgba8888>;
using gpu_t = virtio_gpu_function<guest_space, display_t>;
using device_t = virtio_mmio_device<guest_space, gmem, gpu_t>;

// Guest RAM, shared (Rust's vm-memory `GuestMemory`, used through `&self`): the device reads the guest's buffers
// through `mem`, and the guest driver writes them through it too.
struct guest_ram {
  guest_ram() = default;
  // `mem` views `bytes` of this same object: a copy would still view the original's.
  guest_ram(const guest_ram &) = delete;
  guest_ram &operator=(const guest_ram &) = delete;

  std::vector<std::byte> bytes{ram_size};
  gmem mem{reloco::span<std::byte>(bytes), gaddr{ram_base}};
};

class RELOCO_POINTER guest {
public:
  guest(device_t &dev RELOCO_LIFETIMEBOUND, const guest_ram &ram RELOCO_LIFETIMEBOUND) : dev_(dev), ram_(ram) {}

  using ring_slots = reloco::array<split_driver_slot, ring_size>;

  // Brings the device up the way a driver would: features, one ring per queue (its slots from @p slots, which the
  // caller owns), DRIVER_OK.
  void probe(reloco::span<ring_slots> slots RELOCO_LIFETIME_CAPTURE_BY_THIS) {
    if (slots.size() < drv_.size())
      die("ring slots");
    if (read(reg::device_id) != gpu::device_id)
      die("not a virtio-gpu device");
    write(reg::status, 0);
    write(reg::status, reg::status_acknowledge | reg::status_driver);
    write(reg::driver_features_sel, 0);
    write(reg::driver_features, 0);
    write(reg::driver_features_sel, 1);
    write(reg::driver_features, 1u << (feature_version_1 - 32));
    write(reg::status, reg::status_acknowledge | reg::status_driver | reg::status_features_ok);
    if ((read(reg::status) & reg::status_features_ok) == 0)
      die("feature negotiation rejected");
    std::uint32_t q = 0;
    for (ring_slots &ring : slots.first(drv_.size())) { // disjoint elements (Rust's iter_mut)
      auto layout = try_split_layout(ring_size, false);
      if (!layout)
        die("ring layout");
      auto a =
          split_ring_addrs<guest_space>::try_from_contiguous(gaddr{ring_addr + std::uint64_t{0x1000} * q}, *layout);
      if (!a)
        die("ring addresses");
      write(reg::queue_sel, q);
      write(reg::queue_num, ring_size);
      write(reg::queue_desc_low, static_cast<std::uint32_t>(a->desc.value));
      write(reg::queue_driver_low, static_cast<std::uint32_t>(a->avail.value));
      write(reg::queue_device_low, static_cast<std::uint32_t>(a->used.value));
      write(reg::queue_ready, 1);
      auto d = driver_t::try_create(ram_.mem, *a, ring_size, ring.as_span());
      if (!d)
        die("driver ring");
      drv_[q].emplace(*d);
      ++q;
    }
    const std::uint32_t status = read(reg::status);
    write(reg::status, status | reg::status_driver_ok);
  }

  // Sends one control command (a header followed by 32-bit words); returns the response type.
  std::uint32_t command(std::uint32_t type, std::initializer_list<std::uint32_t> words,
                        std::uint32_t resp_len = gpu::header_size) {
    reloco::array<std::byte, 128> req{};
    const reloco::span<std::byte> out(req);
    store_le<std::uint32_t>(out.first(4), type);
    std::size_t len = gpu::header_size;
    for (const std::uint32_t w : words) {
      store_le<std::uint32_t>(out.subspan(len, 4), w);
      len += 4;
    }
    return submit(reloco::span<const std::byte>(req).first(len), resp_len);
  }

  std::uint32_t submit(reloco::span<const std::byte> req, std::uint32_t resp_len = gpu::header_size) {
    if (!gmem_traits::try_write(ram_.mem, gaddr{cmd_buf}, req))
      die("request out of guest RAM");
    const reloco::array<sg_t, 1> out{{{gaddr{cmd_buf}, req.size()}}};
    const reloco::array<sg_t, 1> in{{{gaddr{resp_buf}, resp_len}}};
    if (!(*drv_[0]).try_add(reloco::span<const sg_t>(out), reloco::span<const sg_t>(in), 1) ||
        !(*drv_[0]).try_publish())
      die("queue add");
    write(reg::queue_notify, 0); // the device runs the command synchronously
    auto done = (*drv_[0]).try_get_used();
    if (!done || !done->has_value())
      die("no completion");
    return read_u32(resp_buf);
  }

  // Display size as the device reports it (scanout 0).
  gpu::extent display_info() {
    if (command(gpu::cmd_get_display_info, {}, gpu::header_size + 16 * 24) != gpu::resp_ok_display_info)
      die("GET_DISPLAY_INFO");
    // pmodes[0]: a rect {x, y, width, height}, then enabled and flags.
    return gpu::extent{read_u32(resp_buf + gpu::header_size + 8), read_u32(resp_buf + gpu::header_size + 12)};
  }

  // Attaches the four scattered bands as the resource's backing.
  void attach_backing() {
    reloco::array<std::byte, gpu::header_size + 8 + bands * 16> req{};
    const reloco::span<std::byte> out(req);
    store_le<std::uint32_t>(out.first(4), gpu::cmd_resource_attach_backing);
    store_le<std::uint32_t>(out.subspan(24, 4), resource_id);
    store_le<std::uint32_t>(out.subspan(28, 4), bands);
    for (std::uint32_t i = 0; i < bands; ++i) {
      store_le<std::uint64_t>(out.subspan(32 + i * 16, 8), band_base + i * band_stride);
      store_le<std::uint32_t>(out.subspan(40 + i * 16, 4), static_cast<std::uint32_t>(band_bytes));
    }
    if (submit(reloco::span<const std::byte>(req)) != gpu::resp_ok_nodata)
      die("ATTACH_BACKING");
  }

  // Writes pixel (x, y) of the resource's backing in guest RAM, through the scatter list (B, G, R, X).
  void put(std::uint32_t x, std::uint32_t y, std::uint8_t r, std::uint8_t g, std::uint8_t b) const {
    const std::uint64_t linear = (std::uint64_t{y} * width + x) * 4;
    const gaddr at{band_base + (linear / band_bytes) * band_stride + linear % band_bytes};
    const reloco::array<std::byte, 4> px{std::byte{b}, std::byte{g}, std::byte{r}, std::byte{0}};
    if (!gmem_traits::try_write(ram_.mem, at, reloco::span<const std::byte>(px)))
      die("pixel out of guest RAM");
  }

  // Tells the device which rectangle of the guest backing changed, then shows it.
  void present(const gpu::rect &r) {
    const std::uint64_t offset = (std::uint64_t{r.y} * width + r.x) * 4;
    if (command(gpu::cmd_transfer_to_host_2d, {r.x, r.y, r.width, r.height, static_cast<std::uint32_t>(offset),
                                               static_cast<std::uint32_t>(offset >> 32), resource_id, 0}) !=
        gpu::resp_ok_nodata)
      die("TRANSFER_TO_HOST_2D");
    if (command(gpu::cmd_resource_flush, {r.x, r.y, r.width, r.height, resource_id, 0}) != gpu::resp_ok_nodata)
      die("RESOURCE_FLUSH");
  }

private:
  // A little-endian word of guest RAM.
  std::uint32_t read_u32(std::uint64_t addr) const {
    reloco::array<std::byte, 4> b{};
    if (!gmem_traits::try_read(ram_.mem, gaddr{addr}, reloco::span<std::byte>(b)))
      die("read out of guest RAM");
    return load_le<std::uint32_t>(reloco::span<const std::byte>(b));
  }

  std::uint32_t read(std::uint64_t off) {
    reloco::array<std::byte, 4> b{};
    if (!dev_.try_read(off, reloco::span<std::byte>(b)))
      die("mmio read");
    return load_le<std::uint32_t>(reloco::span<const std::byte>(b));
  }
  void write(std::uint64_t off, std::uint32_t v) {
    reloco::array<std::byte, 4> b{};
    store_le<std::uint32_t>(reloco::span<std::byte>(b), v);
    if (!dev_.try_write(off, reloco::span<const std::byte>(b)))
      die("mmio write");
  }

  device_t &dev_;
  const guest_ram &ram_;
  reloco::array<reloco::optional<driver_t>, 2> drv_{};
};

// Background the guest paints once and repaints under the moving box.
void paint_background(const guest &g, const gpu::rect &r) {
  for (std::uint32_t y = r.y; y - r.y < r.height; ++y)
    for (std::uint32_t x = r.x; x - r.x < r.width; ++x) {
      const bool grid = (x % 32 == 0) || (y % 32 == 0);
      g.put(x, y, static_cast<std::uint8_t>(grid ? 70 : 20 + x * 40 / width),
            static_cast<std::uint8_t>(grid ? 70 : 20 + y * 40 / height), static_cast<std::uint8_t>(grid ? 110 : 60));
    }
}

void paint_box(const guest &g, const gpu::rect &r, std::uint8_t shade) {
  for (std::uint32_t y = r.y; y - r.y < r.height; ++y)
    for (std::uint32_t x = r.x; x - r.x < r.width; ++x)
      g.put(x, y, 255, static_cast<std::uint8_t>(120 + shade / 2), static_cast<std::uint8_t>(shade));
}

} // namespace

int main(int argc, char **argv) {
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }
  const long max_frames = args.integer_of<long>("--frames").value_or(-1);

  auto sdl = sdl3::context::init(SDL_INIT_VIDEO);
  if (!sdl)
    return 1;
  auto window = sdl3::window::create(*sdl, "structo: virtio-gpu", width, height);
  if (!window)
    return 1;
  auto renderer = sdl3::renderer::create(*window);
  if (!renderer)
    return 1;
  auto texture = sdl3::texture::create_streaming_rgba32(*renderer, width, height);
  if (!texture)
    return 1;

  // Host side: the scanout surface, and the virtio-gpu device presenting into it. `rgba8888`'s byte
  // order (R, G, B, A) matches SDL_PIXELFORMAT_RGBA32, so the surface can be uploaded as is.
  auto screen = hypervisor::mmio_framebuffer_device<hw::rgba8888>::try_create(width, height);
  if (!screen)
    die("framebuffer allocation");
  hw::gpu_accel_ref accel(screen->pixels());
  display_t display(screen->pixels(), accel);
  gpu_t gpu(display);

  guest_ram ram;
  device_t device(ram.mem, gpu);
  reloco::array<guest::ring_slots, 2> slots{}; // the guest driver's ring state, one per queue
  guest drv(device, ram);

  // ---- guest driver start-up -------------------------------------------------------------------------
  drv.probe(slots.as_span());
  const gpu::extent size = drv.display_info();
  if (size.width != width || size.height != height)
    die("unexpected display size");
  if (drv.command(gpu::cmd_resource_create_2d, {resource_id, gpu::format_b8g8r8x8, size.width, size.height}) !=
      gpu::resp_ok_nodata)
    die("RESOURCE_CREATE_2D");
  drv.attach_backing();
  if (drv.command(gpu::cmd_set_scanout, {0, 0, size.width, size.height, 0, resource_id}) != gpu::resp_ok_nodata)
    die("SET_SCANOUT");
  paint_background(drv, gpu::rect{0, 0, width, height});
  drv.present(gpu::rect{0, 0, width, height});

  // ---- frame loop ------------------------------------------------------------------------------------
  constexpr std::uint32_t box = 64;
  std::int32_t bx = 100, by = 80, vx = 4, vy = 3;
  gpu::rect prev{static_cast<std::uint32_t>(bx), static_cast<std::uint32_t>(by), box, box};
  bool running = true;
  long frame = 0;
  while (running && (max_frames < 0 || frame < max_frames)) {
    while (const auto ev = sdl3::poll_event())
      if (ev->quits())
        running = false;

    bx += vx;
    by += vy;
    if (bx < 0 || bx + static_cast<std::int32_t>(box) > static_cast<std::int32_t>(width)) {
      vx = -vx;
      bx += 2 * vx;
    }
    if (by < 0 || by + static_cast<std::int32_t>(box) > static_cast<std::int32_t>(height)) {
      vy = -vy;
      by += 2 * vy;
    }
    const gpu::rect cur{static_cast<std::uint32_t>(bx), static_cast<std::uint32_t>(by), box, box};

    // Erase the old box, draw the new one, and tell the device about the union of both: a partial update.
    paint_background(drv, prev);
    paint_box(drv, cur, static_cast<std::uint8_t>(frame * 3));
    const std::uint32_t x0 = std::min(prev.x, cur.x), y0 = std::min(prev.y, cur.y);
    const std::uint32_t x1 = std::max(prev.x + box, cur.x + box), y1 = std::max(prev.y + box, cur.y + box);
    drv.present(gpu::rect{x0, y0, x1 - x0, y1 - y0});
    prev = cur;

    sdl3::show(*renderer, *texture, screen->pixels());
    sdl3::delay_ms(16);
    ++frame;
  }

  // Self-check of what reached the host surface: a background pixel and the centre of the last box.
  const auto bg_px = screen->pixels().get_pixel(5, 5);
  const auto box_px = screen->pixels().get_pixel(std::size_t{prev.x} + box / 2, std::size_t{prev.y} + box / 2);
  const bool picture_ok =
      bg_px.has_value() && box_px.has_value() && bg_px->r == 20 && bg_px->g == 20 && bg_px->b == 60 && box_px->r == 255;

  microfmt::println("frames={} commands={} transfers={} flushes={} errors={} host_bytes={} picture={}", frame,
                    gpu.stats().commands, gpu.stats().transfers, gpu.stats().flushes, gpu.stats().errors,
                    gpu.host_bytes(), picture_ok ? "ok" : "WRONG");
  return picture_ok ? 0 : 1;
}
