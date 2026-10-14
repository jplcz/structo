// Test stub: the runtime names the kif C++ backend refers to. reloco::span/result come from stubs/reloco/.
#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
#define RELOCO_BEGIN_UNSAFE_CODE
#define RELOCO_END_UNSAFE_CODE
namespace structo::kobj {
struct kobj_ref { void *obj; };
struct errno_positive {};
struct errno_negative {};
template <class Style, class T> int decode(int) { return 0; }
template <class... T> struct tag_list {};
template <class I> struct handle {};
template <auto *Driver> struct foreign_class {};
} // namespace structo::kobj
