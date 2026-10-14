// Test stub: the runtime names the kif C++ backend refers to (the real kobj runtime is not written yet).
#pragma once
#include <cstddef>
#include <cstdint>
namespace reloco {
template <class T> struct span { T *data; std::size_t size; };
template <class T> struct result { T value; };
} // namespace reloco
namespace structo::kobj {
struct kobj_ref {};
template <class... T> struct tag_list {};
template <class I> struct handle {};
template <auto *Driver> struct foreign_class {};
} // namespace structo::kobj
