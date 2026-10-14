// Test stub: the runtime names the kif C++ backend refers to. reloco::span/result come from stubs/reloco/.
#pragma once
#include <cstddef>
#include <cstdint>
namespace structo::kobj {
struct kobj_ref {};
template <class... T> struct tag_list {};
template <class I> struct handle {};
template <auto *Driver> struct foreign_class {};
} // namespace structo::kobj
