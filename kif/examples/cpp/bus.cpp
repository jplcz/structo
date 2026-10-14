// A tiny memory bus holding mmio handles: address decode by window, devices implemented as plain C++ classes.
#include <cstdint>
#include <cstdio>
#include <structo/kobj/kobj.hpp>

#include "mmio_if.hpp"

using namespace structo::kobj;

class ram {
 public:
  int read(std::uint32_t off, std::uint32_t *out) noexcept {
    *out = words_[off / 4 % 4];
    return 0;
  }
  int write(std::uint32_t off, std::uint32_t value) noexcept {
    words_[off / 4 % 4] = value;
    return 0;
  }
  static std::uint32_t window() noexcept { return 16; }

  inline static const auto klass = make_class<ram>(
      method<demo::mmio_if::read, &ram::read>,
      method<demo::mmio_if::write, &ram::write>,
      method<demo::mmio_if::window, &ram::window>);

 private:
  std::uint32_t words_[4] = {};
};

// A read-only device: `write` keeps the interface default.
class chip_id {
 public:
  int read(std::uint32_t, std::uint32_t *out) noexcept {
    *out = 0xC0FFEE;
    return 0;
  }
  static std::uint32_t window() noexcept { return 4; }

  inline static const auto klass = make_class<chip_id>(
      method<demo::mmio_if::read, &chip_id::read>,
      method<demo::mmio_if::window, &chip_id::window>);
};

class bus {
 public:
  // Maps `dev` at `base`; the window size comes from the device's class, so no size argument is needed.
  template <class T>
  bool map(std::uint32_t base, T &dev)
  {
    if (n_ == 4)
      return false;
    slots_[n_++] = {base, bind_class<demo::mmio_if, T>().template call_static<demo::mmio_if::window>(),
                    bind_handle<demo::mmio_if>(dev)};
    return true;
  }

  int read(std::uint32_t addr, std::uint32_t *out) const
  {
    for (std::size_t i = 0; i < n_; ++i)
      if (addr - slots_[i].base < slots_[i].size)
        return slots_[i].dev.call<demo::mmio_if::read>(addr - slots_[i].base, out);
    return -2;  // nothing mapped
  }

  int write(std::uint32_t addr, std::uint32_t value) const
  {
    for (std::size_t i = 0; i < n_; ++i)
      if (addr - slots_[i].base < slots_[i].size)
        return slots_[i].dev.call<demo::mmio_if::write>(addr - slots_[i].base, value);
    return -2;
  }

 private:
  struct slot {
    std::uint32_t base;
    std::uint32_t size;
    handle<demo::mmio_if> dev;
  };
  slot slots_[4] = {};
  std::size_t n_ = 0;
};

int main()
{
  ram r;
  chip_id id;
  bus b;
  std::uint32_t v = 0;

  b.map(0x1000, r);
  b.map(0x2000, id);

  b.write(0x1004, 0xdeadbeef);
  b.read(0x1004, &v);
  std::printf("ram[0x1004] = 0x%x\n", v);
  b.read(0x2000, &v);
  std::printf("id[0x2000]  = 0x%x\n", v);
  std::printf("write to id: %d (default: read-only)\n", b.write(0x2000, 1));
  std::printf("read unmapped: %d\n", b.read(0x3000, &v));
  return 0;
}
