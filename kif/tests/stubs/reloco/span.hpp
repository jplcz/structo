// Test stub for reloco/span.hpp (the generated header includes it when an interface uses span<T>).
#pragma once
#include <cstddef>
namespace reloco {
template <class T> struct span { T *data; std::size_t size; };
}
