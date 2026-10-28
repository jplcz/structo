// Test stub for reloco/error.hpp (the generated header includes it when an interface uses result<T> or cresult<T>).
#pragma once
namespace reloco {
template <class T> struct result { T value; };
template <> struct result<void> {};
}
