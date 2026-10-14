// cresult<>, errno styles, enum/struct, str and version (status_if.kif), from C++ and across the C ABI.
#include <cstdint>
#include <cstdio>
#include <structo/kobj/kobj.hpp>

#include "status_if.hpp"

using namespace structo::kobj;

// A class has one `klass`, so each interface gets its own implementation class here.
class probe_chip {
 public:
  // cresult<int> in C++ is reloco::result<int>: a value, or reloco::unexpected(error).
  reloco::result<int> probe() noexcept { return -20; }  // like BUS_PROBE_DEFAULT: a valid (negative) result

  // cresult<void> is reloco::result<void>: `return {};` is success.
  reloco::result<void> attach(demo::mode m, const demo::limits *l) noexcept
  {
    if (m == demo::mode::off || l == nullptr || l->low > l->high)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }

  inline static const auto klass = make_class<probe_chip>(
      method<demo::probe_dev_if::probe, &probe_chip::probe>, method<demo::probe_dev_if::attach, &probe_chip::attach>);
};

class rx_chip {
 public:
  reloco::result<int> read(std::uint32_t max) noexcept
  {
    if (max > 64)
      return reloco::unexpected(reloco::error::out_of_range);
    return static_cast<int>(max);
  }

  inline static const auto klass = make_class<rx_chip>(method<demo::rx_dev_if::read, &rx_chip::read>);
};

class tag_holder {
 public:
  reloco::string_view label() noexcept { return label_; }
  void set_label(reloco::string_view s) noexcept { label_ = s; }
  inline static const auto klass = make_class<tag_holder>(
      method<demo::describe_if::label, &tag_holder::label>, method<demo::describe_if::set_label, &tag_holder::set_label>);

 private:
  reloco::string_view label_{};
};

int main()
{
  probe_chip pc;
  rx_chip rc;
  demo::limits ok{0, 10}, bad{10, 0};

  // Plain C++: handles return reloco::result, whatever the C encoding is.
  auto probe = bind_handle<demo::probe_dev_if>(pc);
  std::printf("probe=%d attach(run)=%d attach(off)=%d\n", probe.call<demo::probe_dev_if::probe>().value(),
              static_cast<int>(probe.call<demo::probe_dev_if::attach>(demo::mode::run, &ok).has_value()),
              static_cast<int>(probe.call<demo::probe_dev_if::attach>(demo::mode::off, &ok).has_value()));
  std::printf("version: probe_dev=%u\n", demo::probe_dev_if::version);

  // What a C caller sees: c_thunk gives the C-callable function (returning int); c_invoke decodes it back.
  auto c_probe = c_thunk<probe_chip, demo::probe_dev_if::probe, &probe_chip::probe>();
  auto c_attach = c_thunk<probe_chip, demo::probe_dev_if::attach, &probe_chip::attach>();
  auto c_read = c_thunk<rx_chip, demo::rx_dev_if::read, &rx_chip::read>();
  std::printf("C probe rc=%d (negative stays a value under errno positive)\n", c_probe(&pc));
  std::printf("C attach(bad) rc=%d (positive errno)\n", c_attach(&pc, demo::mode::run, &bad));
  std::printf("C read(8) rc=%d, read(100) rc=%d (-errno under errno negative)\n", c_read(&rc, 8), c_read(&rc, 100));
  auto back = c_invoke<demo::rx_dev_if::read>(c_read, &rc, 100u);
  std::printf("decoded back: has_value=%d\n", static_cast<int>(back.has_value()));

  // str is reloco::string_view: a borrowed pointer+length, so the text must outlive the holder.
  tag_holder t;
  auto d = bind_handle<demo::describe_if>(t);
  d.call<demo::describe_if::set_label>(reloco::string_view("chip0"));
  auto label = d.call<demo::describe_if::label>();
  std::printf("label=%.*s (%zu bytes)\n", static_cast<int>(label.size()), label.data(), label.size());
  return 0;
}
