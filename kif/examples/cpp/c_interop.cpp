// C++ and C through the same kif interface (counter_if.kif generated with BOTH backends):
//  - a C++ class is registered in a FreeBSD-style C class, so C code (MMIO_READ) can call it;
//  - a C++ caller invokes a method of a C class through the typed interface tag.
#include <cstdint>
#include <cstdio>
#include <structo/kobj/kobj.hpp>

#include <sys/bus.h>  // kobj.h guards itself for C++ (it also declares the C++ allocator API)
extern "C" {
#include "counter_if.h"  // generated C: COUNTER_READ(), counter_read_desc, ...
}
#include "counter_if.hpp"  // generated C++: demo::counter_if tags

using namespace structo::kobj;

// A C++ class; its object starts with `struct device` so the C wrappers can find the class through it.
struct counter {
  struct device dev;
  std::uint32_t value = 7;

  int read(std::uint32_t off, std::uint32_t *out) noexcept {
    *out = value + off;
    return 0;
  }
};

// c_thunk<T, Tag, Fn>() is the C-callable function for kobj_method_t.
static kobj_method_t counter_methods[] = {
    KOBJMETHOD(counter_read, (c_thunk<counter, demo::counter_if::read, &counter::read>())),
    KOBJMETHOD_END};
static struct kobj_class counter_class = {"counter", counter_methods, sizeof(counter), nullptr, 0, nullptr};

int main()
{
  counter c;
  kobj_init(&c.dev.kobj, &counter_class);  // compiles the class and binds the object (it is not heap-allocated)

  // C side calling a C++ method: COUNTER_READ.
  std::uint32_t v = 0;
  COUNTER_READ(reinterpret_cast<device_t>(&c), 3, &v);
  std::printf("C wrapper -> C++ method: %u\n", v);

  // C++ side calling through the C class table: type-checked against the interface tag.
  kobjop_t m = kobj_lookup_method(&counter_class, nullptr, &counter_read_desc);
  c_invoke<demo::counter_if::read>(m, &c, 5u, &v);
  std::printf("C++ c_invoke -> same method: %u\n", v);
  return 0;
}
