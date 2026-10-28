// Implements kif interfaces in plain C++ and calls them through handles.
// Generated: sensor_if.hpp (struct demo::sensor_if with tags read/set_rate/channels, demo::resettable_if::reset).
#include <cstdint>
#include <cstdio>
#include <structo/kobj/kobj.hpp>

#include "sensor_if.hpp"

using namespace structo::kobj;

// A class implements an interface by having methods with the tag's signature (`sig`); it does not inherit from it.
class thermometer {
 public:
  int read(std::uint32_t channel, std::int32_t *out) noexcept {
    if (channel >= 2)
      return -1;
    *out = channel == 0 ? temp_ : temp_ * 9 / 5 + 32;  // channel 0: Celsius, 1: Fahrenheit
    return 0;
  }
  int set_rate(std::uint32_t hz) noexcept {
    rate_ = hz;
    return 0;
  }
  void reset() noexcept { temp_ = 20; }
  static std::uint32_t channels() noexcept { return 2; }  // static: no object

  // The method table: which method implements which tag. The class implements two interfaces here.
  inline static const auto klass = make_class<thermometer>(
      method<demo::sensor_if::read, &thermometer::read>,
      method<demo::sensor_if::set_rate, &thermometer::set_rate>,
      method<demo::sensor_if::channels, &thermometer::channels>,
      method<demo::resettable_if::reset, &thermometer::reset>);

  void heat(int by) { temp_ += by; }
  std::uint32_t rate() const { return rate_; }

 private:
  std::int32_t temp_ = 20;
  std::uint32_t rate_ = 1;
};

// Implements only `read` and `channels`: set_rate comes from the interface default, and it is not resettable.
class fixed_sensor {
 public:
  int read(std::uint32_t, std::int32_t *out) noexcept {
    *out = 42;
    return 0;
  }
  static std::uint32_t channels() noexcept { return 1; }

  inline static const auto klass = make_class<fixed_sensor>(
      method<demo::sensor_if::read, &fixed_sensor::read>,
      method<demo::sensor_if::channels, &fixed_sensor::channels>);
};

// Works with any class implementing `sensor`.
static void dump(const char *name, handle<demo::sensor_if> s)
{
  std::int32_t v = 0;
  std::printf("%s: channels=%u", name, s.call_static<demo::sensor_if::channels>());
  for (std::uint32_t ch = 0; ch < s.call_static<demo::sensor_if::channels>(); ++ch) {
    s.call<demo::sensor_if::read>(ch, &v);
    std::printf(" ch%u=%d", ch, v);
  }
  std::printf(" set_rate(10)=%d\n", s.call<demo::sensor_if::set_rate>(10u));
}

int main()
{
  thermometer t;
  fixed_sensor f;

  // A handle is {object, class}: it must not outlive the object.
  handle<demo::sensor_if> sensors[] = {bind_handle<demo::sensor_if>(t), bind_handle<demo::sensor_if>(f)};
  dump("thermometer", sensors[0]);
  dump("fixed", sensors[1]);

  // Static methods need no object, only the class.
  auto cls = bind_class<demo::sensor_if, thermometer>();
  std::printf("thermometer channels without an object: %u\n", cls.call_static<demo::sensor_if::channels>());

  // The same object through its other interface; the no-op default works for a class that lacks the method.
  t.heat(10);
  std::printf("before reset: rate=%u\n", t.rate());
  bind_handle<demo::resettable_if>(t).call<demo::resettable_if::reset>();
  dump("thermometer after reset", sensors[0]);
  return 0;
}
