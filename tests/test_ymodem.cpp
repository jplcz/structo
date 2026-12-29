// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/random.hpp>
#include <structo/bootldr/ymodem.hpp>

#include <string>
#include <vector>

using namespace structo;
using namespace structo::bootldr;

namespace {

using bytes = std::vector<std::uint8_t>;

struct stored_file {
  std::string name{};
  bytes data{};
  std::uint64_t modified = 0;
  bool sized = false;
  bool closed = false;
};

bytes make_image(std::size_t n, unsigned seed) {
  bytes v(n);
  reloco::splitmix64 random(seed);
  for (auto &b : v)
    b = static_cast<std::uint8_t>(random() & 0xFFU);
  return v;
}

ymodem_source source(string_view name RELOCO_LIFETIMEBOUND, const bytes &data RELOCO_LIFETIMEBOUND,
                     std::uint64_t modified = 0) {
  return {name, span<const std::uint8_t>(data.data(), data.size()), modified};
}
void append(bytes &to, span<const std::uint8_t> what) {
  for (const std::uint8_t b : what)
    to.push_back(b);
}
std::string copy_of(string_view s) {
  std::string t;
  for (const char c : s)
    t += c;
  return t;
}

/** Bytes on their way. It damages and loses a byte in `one_in`, or none if that is 0. */
class line {
public:
  explicit line(unsigned one_in = 0, std::uint64_t seed = 0) : random_(seed), one_in_(one_in) {}
  void push(span<const std::uint8_t> all) {
    for (const std::uint8_t b : all) {
      const std::uint64_t fate = one_in_ == 0 ? 2 : reloco::uniform_below(random_, one_in_);
      if (fate != 0)
        bytes_.push_back(fate == 1 ? static_cast<std::uint8_t>(b ^ 0x40U) : b);
    }
  }
  [[nodiscard]] bool empty() const { return at_ == bytes_.size(); }
  /** Not if `empty()`. */
  std::uint8_t take() { return bytes_.at(at_++); }
  void clear() { at_ = bytes_.size(); }

private:
  bytes bytes_{};
  std::size_t at_ = 0;
  reloco::splitmix64 random_;
  unsigned one_in_;
};

/** Keeps what it gets; refuses more than `room` bytes of one file. */
struct store {
  std::vector<stored_file> files{};
  std::size_t room = 1U << 20U;
  bool begin(const ymodem_file &f) noexcept {
    files.push_back({copy_of(f.name), {}, f.modified, f.size.has_value(), false});
    return !f.size || *f.size <= room;
  }
  bool data(span<const std::uint8_t> d) noexcept {
    append(files.at(files.size() - 1).data, d);
    return files.at(files.size() - 1).data.size() <= room;
  }
  bool end() noexcept {
    files.at(files.size() - 1).closed = true;
    return true;
  }
};

struct ends {
  xmodem_event sender = xmodem_event::none;
  ymodem_event receiver = ymodem_event::none;
};

/** A sender and a receiver, and the lines between them. */
class cable {
public:
  cable(span<const ymodem_source> files RELOCO_LIFETIMEBOUND, unsigned one_in, std::uint64_t seed)
      : tx_(files, patience(one_in)), rx_(patience(one_in)), up_(one_in, seed), down_(one_in, ~seed) {}

  /** Until both have ended. A wait ends when nothing moves. */
  ends run(store &into) {
    down_.push(rx_.start());
    for (int guard = 0; guard < 10'000'000 && !done(); ++guard) {
      if (!up_.empty()) {
        const ymodem_event ev = rx_.on_byte(up_.take());
        received(ev, into);
      } else if (!down_.empty()) {
        const xmodem_event ev = tx_.on_byte(down_.take());
        sent(ev);
      } else {
        const ymodem_event ev = rx_.on_timeout();
        received(ev, into);
        if (up_.empty() && down_.empty()) {
          const xmodem_event again = tx_.on_timeout();
          sent(again);
        }
      }
    }
    return out_;
  }

private:
  static xmodem_config patience(unsigned one_in) {
    xmodem_config cfg;
    cfg.max_retries = one_in == 0 ? 10 : 200;
    return cfg;
  }
  [[nodiscard]] bool done() const { return out_.sender != xmodem_event::none && out_.receiver != ymodem_event::none; }
  void sent(xmodem_event ev) {
    if (ev == xmodem_event::transmit)
      down_.clear(); // as send_files does
    if (ev == xmodem_event::transmit || ev == xmodem_event::failed)
      up_.push(tx_.packet());
    if (ev != xmodem_event::none && ev != xmodem_event::transmit)
      out_.sender = ev;
  }
  void received(ymodem_event ev, store &into) {
    if (ev == ymodem_event::file) {
      EXPECT_TRUE(into.begin(rx_.file()));
    }
    if (ev == ymodem_event::block) {
      EXPECT_TRUE(into.data(rx_.block()));
    }
    if (ev == ymodem_event::file_end) {
      EXPECT_TRUE(into.end());
    }
    down_.push(rx_.reply());
    if (ev == ymodem_event::done || ev == ymodem_event::cancelled || ev == ymodem_event::failed)
      out_.receiver = ev;
  }

  ymodem_sender tx_;
  ymodem_receiver rx_;
  line up_;
  line down_;
  ends out_{};
};
ends run(span<const ymodem_source> files, store &into, unsigned one_in = 0, std::uint64_t seed = 0) {
  return cable(files, one_in, seed).run(into);
}

void check(const store &got, span<const ymodem_source> files) {
  ASSERT_EQ(got.files.size(), files.size());
  for (std::size_t i = 0; i < files.size(); ++i) {
    const stored_file &f = got.files.at(i);
    EXPECT_EQ(f.name, copy_of(files[i].name));
    EXPECT_EQ(f.modified, files[i].modified);
    EXPECT_TRUE(f.sized);
    EXPECT_TRUE(f.closed);
    bytes want;
    append(want, files[i].data);
    EXPECT_EQ(f.data, want);
  }
}

/** Block 0 as others send it. */
bytes header(const std::string &text) {
  bytes p{xmodem_ctl::soh, 0, 0xFF};
  for (const char c : text)
    p.push_back(static_cast<std::uint8_t>(c));
  p.resize(3 + 128);
  const std::uint16_t crc = xmodem_crc16(span<const std::uint8_t>(p.data(), p.size()).subspan(3));
  p.push_back(static_cast<std::uint8_t>(crc >> 8U));
  p.push_back(static_cast<std::uint8_t>(crc & 0xFFU));
  return p;
}
ymodem_event feed(ymodem_receiver &rx, const bytes &all) {
  ymodem_event ev = ymodem_event::none;
  for (const std::uint8_t b : all)
    ev = rx.on_byte(b);
  return ev;
}
std::string replied(const ymodem_receiver &rx) {
  std::string s;
  for (const std::uint8_t b : rx.reply())
    s += static_cast<char>(b);
  return s;
}

TEST(YmodemTest, SeveralFilesWithoutPadding) {
  const bytes a = make_image(5000, 1);
  const bytes b = make_image(1, 2);
  const bytes c;
  const bytes d = make_image(1024, 3);
  const bytes e = make_image(300 * std::size_t{1024} + 17, 4); // block numbers wrap
  const reloco::array<ymodem_source, 5> files{{source("kernel.bin", a, 0777), source("dir/b", b), source("empty", c),
                                               source("d e", d, 1790000000), source("large", e)}};
  store got;
  const ends out = run(files.as_span(), got);
  EXPECT_EQ(out.sender, xmodem_event::done);
  EXPECT_EQ(out.receiver, ymodem_event::done);
  check(got, files.as_span());
}

TEST(YmodemTest, NoFiles) {
  store got;
  const ends out = run({}, got);
  EXPECT_EQ(out.sender, xmodem_event::done);
  EXPECT_EQ(out.receiver, ymodem_event::done);
  EXPECT_TRUE(got.files.empty());
}

TEST(YmodemTest, BadLine) {
  const bytes a = make_image(3000, 1);
  const bytes b = make_image(200, 2);
  const bytes c;
  const reloco::array<ymodem_source, 3> files{{source("a", a, 5), source("b", b), source("c", c)}};
  int whole = 0;
  for (std::uint64_t seed = 0; seed < 300; ++seed) {
    SCOPED_TRACE(seed);
    store got;
    const ends out = run(files.as_span(), got, 1500, seed);
    // A line may turn bytes into a CAN; but who says that all is well is right.
    if (out.receiver == ymodem_event::done) {
      check(got, files.as_span());
      ++whole;
    }
    if (out.sender == xmodem_event::done) {
      EXPECT_EQ(got.files.size(), files.size());
    }
  }
  EXPECT_GE(whole, 270);
}

TEST(YmodemTest, HeadersOfOthers) {
  {
    ymodem_receiver rx;
    EXPECT_EQ(feed(rx, header(std::string("foo.c\0003232 5747747 100644 0 1 3232", 34))), ymodem_event::file);
    EXPECT_EQ(copy_of(rx.file().name), "foo.c");
    EXPECT_EQ(rx.file().size.value_or(0), 3232U);
    EXPECT_EQ(rx.file().modified, 05747747U);
    EXPECT_EQ(replied(rx), "\x06"
                           "C");
    // Sent again, as our answer was lost: the same answer, and not the same file twice.
    EXPECT_EQ(feed(rx, header(std::string("foo.c\0003232 5747747 100644 0 1 3232", 34))), ymodem_event::none);
    EXPECT_EQ(replied(rx), "\x06"
                           "C");
  }
  {
    ymodem_receiver rx; // a name alone: then the padding stays, and an EOT has to come twice
    EXPECT_EQ(feed(rx, header("old")), ymodem_event::file);
    EXPECT_FALSE(rx.file().size.has_value());
    EXPECT_EQ(rx.on_byte(xmodem_ctl::eot), ymodem_event::none);
    EXPECT_EQ(replied(rx), "\x15");
    EXPECT_EQ(rx.on_byte(xmodem_ctl::eot), ymodem_event::file_end);
    EXPECT_EQ(replied(rx), "\x06"
                           "C");
    EXPECT_EQ(rx.files_received(), 1U);
    EXPECT_EQ(feed(rx, header("")), ymodem_event::done);
    EXPECT_EQ(replied(rx), "\x06");
    EXPECT_EQ(rx.on_byte('x'), ymodem_event::none);
    EXPECT_EQ(rx.on_timeout(), ymodem_event::none);
  }
  {
    ymodem_receiver rx; // too large a number is none
    EXPECT_EQ(feed(rx, header(std::string("a\00018446744073709551616", 22))), ymodem_event::file);
    EXPECT_FALSE(rx.file().size.has_value());
  }
  {
    ymodem_receiver rx;
    EXPECT_EQ(feed(rx, header(std::string(128, 'n'))), ymodem_event::failed) << "a name without an end";
    EXPECT_EQ(replied(rx), "\x18\x18");
  }
}

TEST(YmodemTest, Ends) {
  {
    ymodem_receiver rx; // less than was announced
    EXPECT_EQ(feed(rx, header(std::string("a\00010", 4))), ymodem_event::file);
    EXPECT_EQ(rx.on_byte(xmodem_ctl::eot), ymodem_event::none);
    EXPECT_EQ(rx.on_byte(xmodem_ctl::eot), ymodem_event::failed);
  }
  {
    ymodem_receiver rx;
    EXPECT_EQ(rx.on_byte(xmodem_ctl::can), ymodem_event::cancelled);
  }
  {
    xmodem_config cfg;
    cfg.max_retries = 2;
    ymodem_receiver rx(cfg);
    EXPECT_EQ(rx.on_timeout(), ymodem_event::none);
    EXPECT_EQ(replied(rx), "C");
    EXPECT_EQ(rx.on_timeout(), ymodem_event::none);
    EXPECT_EQ(rx.on_timeout(), ymodem_event::failed);
  }
  const bytes data = make_image(10, 1);
  {
    const std::string name(81, 'n');
    const reloco::array<ymodem_source, 1> files{{source(string_view(name.data(), name.size()), data)}};
    ymodem_sender tx(files.as_span());
    EXPECT_EQ(tx.on_byte('C'), xmodem_event::failed) << "a name that does not fit";
  }
  const reloco::array<ymodem_source, 1> files{{source("a", data)}};
  {
    ymodem_sender tx(files.as_span());
    EXPECT_EQ(tx.on_byte('C'), xmodem_event::transmit);
    EXPECT_EQ(tx.on_byte(xmodem_ctl::can), xmodem_event::cancelled);
    EXPECT_EQ(tx.on_byte('C'), xmodem_event::none);
  }
  {
    xmodem_config cfg;
    cfg.max_retries = 1;
    ymodem_sender tx(files.as_span(), cfg);
    EXPECT_EQ(tx.on_byte('C'), xmodem_event::transmit);
    EXPECT_EQ(tx.on_byte(xmodem_ctl::nak), xmodem_event::transmit);
    EXPECT_EQ(tx.on_timeout(), xmodem_event::failed);
  }
}

struct line_end {
  line rx{};
  bytes tx{};
};

} // namespace

template <> struct structo::hw::uart_traits<line_end> {
  static reloco::result<void> configure(line_end &, const uart_config &) noexcept { return {}; }
  static reloco::result<bool> tx_ready(line_end &) noexcept { return true; }
  static reloco::result<bool> rx_ready(line_end &b) noexcept { return !b.rx.empty(); }
  static reloco::result<void> try_put_byte(line_end &b, std::uint8_t v) noexcept {
    b.tx.push_back(v);
    return {};
  }
  static reloco::result<std::uint8_t> try_get_byte(line_end &b) noexcept {
    if (b.rx.empty())
      return reloco::unexpected(reloco::error::try_again);
    return b.rx.take();
  }
};

namespace {

TEST(YmodemTest, OverUarts) {
  const bytes data = make_image(1500, 9);
  // What a sender puts on the line, one packet for each answer.
  bytes wire;
  {
    const reloco::array<ymodem_source, 1> files{{source("a.bin", data)}};
    ymodem_sender tx(files.as_span());
    for (const char c : string_view("C\x06"
                                    "C\x06\x06\x06"
                                    "C\x06"))
      if (tx.on_byte(static_cast<std::uint8_t>(c)) == xmodem_event::transmit)
        append(wire, tx.packet());
    EXPECT_EQ(tx.files_sent(), 1U);
  }
  {
    line_end dev;
    dev.rx.push(span<const std::uint8_t>(wire.data(), wire.size()));
    store got;
    const auto n = receive_files(hw::uart_ref(dev), got);
    ASSERT_TRUE(n);
    EXPECT_EQ(*n, 1U);
    ASSERT_EQ(got.files.size(), 1U);
    EXPECT_EQ(got.files.at(0).data, data);
  }
  {
    line_end dev;
    dev.rx.push(span<const std::uint8_t>(wire.data(), wire.size()));
    store got;
    got.room = 1000;
    const auto n = receive_files(hw::uart_ref(dev), got);
    ASSERT_FALSE(n);
    EXPECT_EQ(n.error(), error::capacity_exceeded);
    ASSERT_GE(dev.tx.size(), 2U);
    EXPECT_EQ(dev.tx.at(dev.tx.size() - 1), xmodem_ctl::can);
  }
  {
    line_end dev; // nobody answers
    xmodem_config cfg;
    cfg.max_retries = 1;
    const reloco::array<ymodem_source, 1> files{{source("a.bin", data)}};
    const auto r = send_files(hw::uart_ref(dev), files.as_span(), cfg, 1);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error(), error::io_error);
  }
}

} // namespace
