// span<T>, result<T>, ref<I>, cstr and fn(...) in a kif interface (dma_if.kif), implemented and called from C++.
#include <cstdint>
#include <cstdio>
#include <structo/kobj/kobj.hpp>

#include "dma_if.hpp"  // kifc --cpp: includes <reloco/span.hpp> and <reloco/error.hpp> because the interface uses them

using namespace structo::kobj;

// Any class implementing `buffer` can be passed where the interface says ref<buffer>.
struct ring_buffer {
  std::size_t size() const noexcept { return 16; }
  inline static const auto klass = make_class<ring_buffer>(method<demo::buffer_if::size, &ring_buffer::size>);
};

class engine {
 public:
  // span<u8> parameter: the caller's bytes. Written in place; not kept after returning.
  void fill(reloco::span<std::uint8_t> dst, std::uint8_t value) noexcept
  {
    for (std::size_t i = 0; i < dst.size(); ++i)
      dst.data()[i] = value;
  }

  // result<u64>: return a value, or a reloco::unexpected(error) on failure.
  reloco::result<std::uint64_t> alloc(std::size_t bytes) noexcept
  {
    if (bytes == 0 || bytes > 4096)
      return reloco::unexpected(reloco::error::invalid_argument);
    next_ += bytes;
    return next_ - bytes;
  }

  // ref<buffer> parameter: a handle to another object; call its methods through the interface it was bound with.
  int attach(handle<demo::buffer_if> buf) noexcept
  {
    attached_ = buf.call<demo::buffer_if::size>();
    return 0;
  }

  const char *name() const noexcept { return "engine0"; }

  // fn(u32) -> void: a plain noexcept function pointer, remembered and invoked later.
  int on_done(void (*cb)(std::uint32_t) noexcept) noexcept
  {
    cb(static_cast<std::uint32_t>(attached_));
    return 0;
  }

  inline static const auto klass = make_class<engine>(
      method<demo::dma_if::fill, &engine::fill>, method<demo::dma_if::alloc, &engine::alloc>,
      method<demo::dma_if::attach, &engine::attach>, method<demo::dma_if::name, &engine::name>,
      method<demo::dma_if::on_done, &engine::on_done>);

 private:
  std::uint64_t next_ = 0x1000;
  std::size_t attached_ = 0;
};

static void done(std::uint32_t n) noexcept { std::printf("done callback: attached buffer size %u\n", n); }

int main()
{
  engine e;
  auto dma = bind_handle<demo::dma_if>(e);

  std::uint8_t bytes[8] = {};
  dma.call<demo::dma_if::fill>(reloco::span<std::uint8_t>(bytes, 8), std::uint8_t{0xab});  // span from pointer + length
  std::printf("fill: bytes[0]=0x%02x bytes[7]=0x%02x\n", bytes[0], bytes[7]);

  auto a = dma.call<demo::dma_if::alloc>(std::size_t{256});
  std::printf("alloc(256): %s 0x%llx\n", a.has_value() ? "ok" : "error", a.has_value() ? (unsigned long long)a.value() : 0ull);
  auto bad = dma.call<demo::dma_if::alloc>(std::size_t{0});
  std::printf("alloc(0): %s\n", bad.has_value() ? "ok" : "error");

  ring_buffer rb;
  dma.call<demo::dma_if::attach>(bind_handle<demo::buffer_if>(rb));  // ref<buffer>: a handle to the buffer object
  std::printf("name: %s\n", dma.call<demo::dma_if::name>());
  dma.call<demo::dma_if::on_done>(&done);
  return 0;
}
