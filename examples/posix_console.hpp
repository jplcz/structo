// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file posix_console.hpp
 * @brief Safe wrappers over the POSIX calls the Linux demos share, as Rust's `nix`/`termion` give them: raw mode for
 * the controlling terminal (restored as the guard goes), waiting for input, stdin/stdout (or any descriptor) as a
 * polled `hw::uart_ref` backend, a monotonic clock, flags that signals raise, and owned descriptors for a serial
 * device, a TAP interface or a pseudo-terminal. Each system call is one unsafe block here; the demos stay safe code.
 */

#include <structo/hw/uart_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/c_fd.hpp>
#include <reloco/default_allocator.hpp>
#include <reloco/error.hpp>
#include <reloco/error_errno.hpp>
#include <reloco/expected.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string.hpp>
#include <reloco/string_view.hpp>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace demo {

/** @brief Raw mode for stdin's terminal (Rust termion's `RawTerminal`): the saved mode comes back as it goes. */
class RELOCO_OWNER raw_terminal {
public:
  /** @brief Switches stdin's terminal to raw mode. `error::invalid_argument` when stdin is not a terminal. */
  [[nodiscard]] static reloco::result<raw_terminal> enable() noexcept {
    raw_terminal t;
    RELOCO_UNSAFE("tcgetattr/tcsetattr only write the termios the pointers name, locals of this function") {
      if (::tcgetattr(STDIN_FILENO, &t.saved_) != 0)
        return reloco::unexpected(reloco::error::invalid_argument);
      termios raw = t.saved_;
      ::cfmakeraw(&raw);
      (void)::tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    t.active_ = true;
    return t;
  }

  raw_terminal(raw_terminal &&other) noexcept : saved_(other.saved_), active_(other.active_) { other.active_ = false; }
  raw_terminal &operator=(raw_terminal &&) = delete;
  raw_terminal(const raw_terminal &) = delete;
  raw_terminal &operator=(const raw_terminal &) = delete;
  ~raw_terminal() {
    if (!active_)
      return;
    RELOCO_UNSAFE("tcsetattr only reads the saved termios") { (void)::tcsetattr(STDIN_FILENO, TCSANOW, &saved_); }
  }

private:
  raw_terminal() noexcept = default;

  termios saved_{};
  bool active_ = false;
};

/** @brief Whether @p fd has input to read, waiting up to @p timeout_ms (0: just look; -1: wait). */
[[nodiscard]] inline bool readable(reloco::c_fd fd, int timeout_ms) noexcept {
  pollfd p{fd.as_raw(), POLLIN, 0};
  RELOCO_UNSAFE("poll reads and writes the one pollfd the pointer names, a local") {
    return ::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLIN) != 0;
  }
}

/** @brief Whether reading @p fd would not block, waiting up to @p timeout_ms: input, a hang-up or an error, which
 * the read then reports (a closed pty master reads EIO). */
[[nodiscard]] inline bool ready_to_read(reloco::c_fd fd, int timeout_ms) noexcept {
  pollfd p{fd.as_raw(), POLLIN, 0};
  RELOCO_UNSAFE("poll reads and writes the one pollfd the pointer names, a local") {
    return ::poll(&p, 1, timeout_ms) > 0 && p.revents != 0;
  }
}

/** @brief Whether @p fd can take output now, waiting up to @p timeout_ms (0: just look; -1: wait). */
[[nodiscard]] inline bool writable(reloco::c_fd fd, int timeout_ms) noexcept {
  pollfd p{fd.as_raw(), POLLOUT, 0};
  RELOCO_UNSAFE("poll reads and writes the one pollfd the pointer names, a local") {
    return ::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLOUT) != 0;
  }
}

/** @brief Puts the terminal @p fd in raw mode (Rust's `termios::cfmakeraw`); false if it is not a terminal. */
inline bool make_raw(reloco::c_fd fd) noexcept {
  termios t{};
  RELOCO_UNSAFE("tcgetattr/tcsetattr only read and write the local termios") {
    if (::tcgetattr(fd.as_raw(), &t) != 0)
      return false;
    ::cfmakeraw(&t);
    return ::tcsetattr(fd.as_raw(), TCSANOW, &t) == 0;
  }
}

/** @brief Waits up to @p timeout_ms for a key on stdin: how a polling demo sleeps instead of spinning. */
inline void wait_for_stdin(int timeout_ms) noexcept { (void)readable(reloco::c_fd::in(), timeout_ms); }

/**
 * @brief Flags that signals raise (Rust's `signal_hook::flag::register`): the handler only sets a bit, which the
 * program polls and clears. watch() replaces the signal's action, which the caller asks for by calling it.
 */
class signal_flags {
public:
  /** @brief Raises the flag of @p sig (1 to 63) whenever the signal arrives. */
  [[nodiscard]] static reloco::result<void> watch(int sig) noexcept {
    if (bit(sig) == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    struct sigaction sa{};
    RELOCO_UNSAFE("sa_handler is the union member sigaction reads without SA_SIGINFO; sigemptyset writes the local "
                  "mask; sigaction reads the local action and keeps no pointer to it") {
      sa.sa_handler = &on_signal;
      (void)::sigemptyset(&sa.sa_mask);
      if (::sigaction(sig, &sa, nullptr) != 0)
        return reloco::unexpected(reloco::from_errno(errno));
    }
    return {};
  }

  /** @brief Whether @p sig was raised since the last take(); clears its flag. */
  [[nodiscard]] static bool take(int sig) noexcept {
    return (bits_.fetch_and(~bit(sig), std::memory_order_acq_rel) & bit(sig)) != 0;
  }
  /** @brief Whether @p sig was raised; leaves its flag set. */
  [[nodiscard]] static bool raised(int sig) noexcept { return (bits_.load(std::memory_order_acquire) & bit(sig)) != 0; }

private:
  static constexpr std::uint64_t bit(int sig) noexcept {
    return sig > 0 && sig < 64 ? std::uint64_t{1} << static_cast<unsigned>(sig) : 0;
  }
  // A lock-free atomic: what a handler may touch (async-signal-safe).
  static void on_signal(int sig) noexcept { bits_.fetch_or(bit(sig), std::memory_order_release); }

  static inline std::atomic<std::uint64_t> bits_{0};
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "signal flags need a lock-free atomic");
};

/** @brief This process's id (Rust's `std::process::id`). */
[[nodiscard]] inline unsigned process_id() noexcept { return static_cast<unsigned>(::getpid()); }

/** @brief Milliseconds of a monotonic clock (Rust's `Instant`), as the drivers' clock callbacks want them. */
[[nodiscard]] inline std::uint64_t now_ms(void * = nullptr) noexcept {
  const auto t = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t).count());
}

/** @brief The TAP interface @p name (made if missing), non-blocking, without packet info: one read or write is one
 * Ethernet frame (Rust's `tun-tap` `Iface::without_packet_info`). Needs CAP_NET_ADMIN. */
[[nodiscard]] inline reloco::result<reloco::owned_c_fd> open_tap(reloco::string_view name) noexcept {
  if (name.empty() || name.size() >= IFNAMSIZ)
    return reloco::unexpected(reloco::error::invalid_argument);
  RELOCO_UNSAFE("open returns a new descriptor that only the owned_c_fd closes; TUNSETIFF reads and writes the local "
                "ifreq, whose name is a NUL-terminated copy that fits (checked above)") {
    const int fd = ::open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
      return reloco::unexpected(reloco::from_errno(errno));
    reloco::owned_c_fd owned = reloco::owned_c_fd::from_raw(fd);
    ifreq req{};
    req.ifr_flags = IFF_TAP | IFF_NO_PI;
    std::memcpy(req.ifr_name, name.data(), name.size());
    if (::ioctl(fd, TUNSETIFF, &req) < 0)
      return reloco::unexpected(reloco::from_errno(errno));
    return owned;
  }
}

/** @brief The serial device at @p path, non-blocking, in raw mode, not as the controlling terminal (Rust's
 * `serialport::new(path).open()`). */
[[nodiscard]] inline reloco::result<reloco::owned_c_fd> open_serial(reloco::string_view path) noexcept {
  auto name = reloco::string::try_allocate(reloco::default_allocator(), path);
  if (!name)
    return reloco::unexpected(name.error());
  RELOCO_UNSAFE("the name is NUL-terminated and outlives the call; open returns a new descriptor that only the "
                "owned_c_fd closes") {
    const int fd = ::open(name->unsafe_c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
      return reloco::unexpected(reloco::from_errno(errno));
    reloco::owned_c_fd owned = reloco::owned_c_fd::from_raw(fd);
    (void)make_raw(owned.borrow()); // a plain file or a socket stays as it is
    return owned;
  }
}

/** @brief The master side of a new pseudo-terminal in raw mode, non-blocking, with the path of its slave (Rust's
 * `nix::pty::openpty`): another program opens the slave as a serial port. */
class RELOCO_OWNER pty_master {
public:
  [[nodiscard]] static reloco::result<pty_master> open() noexcept {
    RELOCO_UNSAFE("posix_openpt returns a new descriptor that only the owned_c_fd closes; ptsname_r writes at most the "
                  "array's size into it, NUL included") {
      const int fd = ::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
      if (fd < 0)
        return reloco::unexpected(reloco::from_errno(errno));
      pty_master p(reloco::owned_c_fd::from_raw(fd));
      if (::grantpt(fd) != 0 || ::unlockpt(fd) != 0)
        return reloco::unexpected(reloco::from_errno(errno));
      if (const int e = ::ptsname_r(fd, p.slave_.data(), p.slave_.size()); e != 0)
        return reloco::unexpected(reloco::from_errno(e));
      p.slave_len_ = std::strlen(p.slave_.data());
      (void)make_raw(p.fd());
      return p;
    }
  }

  /** @brief The master descriptor: what the program reads and writes. */
  [[nodiscard]] reloco::c_fd fd() const & noexcept RELOCO_LIFETIMEBOUND { return fd_.borrow(); }
  /** @brief The slave's path, for the program at the other end (`screen`, `pppd`). */
  [[nodiscard]] reloco::string_view slave() const & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::string_view(slave_.as_span().first(slave_len_));
  }

private:
  explicit pty_master(reloco::owned_c_fd fd) noexcept : fd_(std::move(fd)) {}

  reloco::owned_c_fd fd_;
  reloco::array<char, 128> slave_{};
  std::size_t slave_len_ = 0;
};

/**
 * @brief A shell running on a new pseudo-terminal (forkpty): `$SHELL` (or /bin/sh) with TERM set to `$STRUCTO_TERM`
 * (or "xterm") and COLUMNS/LINES to the size. Dropping it hangs up the master (the shell gets SIGHUP) and reaps
 * the child.
 */
class RELOCO_OWNER pty_shell {
public:
  [[nodiscard]] static reloco::result<pty_shell> spawn(std::uint16_t columns, std::uint16_t lines) noexcept {
    reloco::array<char, 8> cols_text{};
    reloco::array<char, 8> lines_text{};
    decimal(columns, cols_text);
    decimal(lines, lines_text);
    winsize ws{};
    ws.ws_col = columns;
    ws.ws_row = lines;
    RELOCO_UNSAFE("forkpty fills the one local int and copies the local winsize; the master it returns is new and only "
                  "the owned_c_fd closes it. The child only reads NUL-terminated strings made before the fork, then "
                  "execs or exits") {
      int master = -1;
      const pid_t child = ::forkpty(&master, nullptr, nullptr, &ws);
      if (child < 0)
        return reloco::unexpected(reloco::from_errno(errno));
      if (child == 0) {
        const char *shell = std::getenv("SHELL");
        if (shell == nullptr || *shell == '\0')
          shell = "/bin/sh";
        const char *term = std::getenv("STRUCTO_TERM");
        ::setenv("TERM", term != nullptr ? term : "xterm", 1);
        ::setenv("COLUMNS", cols_text.data(), 1);
        ::setenv("LINES", lines_text.data(), 1);
        ::execlp(shell, shell, static_cast<char *>(nullptr));
        ::_exit(127);
      }
      pty_shell p(reloco::owned_c_fd::from_raw(master), child);
      (void)::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
      return p;
    }
  }

  pty_shell(pty_shell &&other) noexcept : master_(std::move(other.master_)), child_(std::exchange(other.child_, -1)) {}
  pty_shell &operator=(pty_shell &&) = delete;
  pty_shell(const pty_shell &) = delete;
  pty_shell &operator=(const pty_shell &) = delete;
  ~pty_shell() {
    (void)master_.close(); // the shell gets SIGHUP
    if (child_ > 0) {
      int status = 0;
      RELOCO_UNSAFE("waitpid writes the one local status") { (void)::waitpid(child_, &status, 0); }
    }
  }

  /** @brief The master side, non-blocking: the shell's output to read, its input to write. */
  [[nodiscard]] reloco::c_fd fd() const & noexcept RELOCO_LIFETIMEBOUND { return master_.borrow(); }

private:
  pty_shell(reloco::owned_c_fd master, pid_t child) noexcept : master_(std::move(master)), child_(child) {}

  // @p v in decimal, NUL-terminated (setenv wants a C string; nothing may allocate after the fork).
  static void decimal(std::uint16_t v, reloco::array<char, 8> &out) noexcept {
    reloco::array<char, 8> digits{};
    std::size_t n = 0;
    do {
      digits[n++] = static_cast<char>('0' + v % 10);
      v = static_cast<std::uint16_t>(v / 10);
    } while (v != 0);
    for (std::size_t i = 0; i < n; ++i)
      out[i] = digits[n - 1 - i];
    out[n] = '\0';
  }

  reloco::owned_c_fd master_;
  pid_t child_;
};

/** @brief stdin/stdout as a polled UART; `rx_ready` has to read ahead, so one byte waits here. */
struct tty_uart {
  reloco::optional<std::uint8_t> pending;
};

/** @brief A descriptor (a serial line, a pty master) as a polled UART; as with tty_uart, one byte read ahead waits
 * here. A write that fails with EIO (a pty nobody has open yet) is dropped, as an unplugged line drops it. */
struct fd_uart {
  explicit fd_uart(reloco::c_fd line RELOCO_LIFETIMEBOUND) noexcept : fd(line) {}

  reloco::c_fd fd;
  reloco::optional<std::uint8_t> pending;
};

} // namespace demo

template <> struct structo::hw::uart_traits<demo::tty_uart> {
  static reloco::result<void> configure(demo::tty_uart &, const uart_config &) noexcept { return {}; }
  static reloco::result<bool> tx_ready(demo::tty_uart &) noexcept { return true; }
  static reloco::result<bool> rx_ready(demo::tty_uart &u) noexcept {
    if (u.pending)
      return true;
    if (demo::readable(reloco::c_fd::in(), 0)) {
      std::uint8_t b = 0;
      if (auto n = reloco::c_fd::in().read(reloco::bytes_of_mut(b)); n && *n == 1)
        u.pending = b;
    }
    return u.pending.has_value();
  }
  static reloco::result<void> try_put_byte(demo::tty_uart &, std::uint8_t v) noexcept {
    return reloco::c_fd::out().write_all(reloco::from_ref(v).as_bytes());
  }
  static reloco::result<std::uint8_t> try_get_byte(demo::tty_uart &u) noexcept {
    if (!u.pending)
      return reloco::unexpected(reloco::error::try_again);
    const std::uint8_t b = *u.pending;
    u.pending.reset();
    return b;
  }
};

template <> struct structo::hw::uart_traits<demo::fd_uart> {
  static reloco::result<void> configure(demo::fd_uart &, const uart_config &) noexcept { return {}; }
  static reloco::result<bool> tx_ready(demo::fd_uart &) noexcept { return true; }
  static reloco::result<bool> rx_ready(demo::fd_uart &u) noexcept {
    if (!u.pending) {
      std::uint8_t b = 0;
      if (auto n = u.fd.read(reloco::bytes_of_mut(b)); n && *n == 1)
        u.pending = b;
    }
    return u.pending.has_value();
  }
  static reloco::result<void> try_put_byte(demo::fd_uart &u, std::uint8_t v) noexcept {
    for (;;) {
      const auto n = u.fd.write(reloco::from_ref(v).as_bytes());
      if (n && *n == 1)
        return {};
      if (!n && n.error() == reloco::error::interrupted)
        continue;
      if (!n && n.error() == reloco::error::try_again) {
        (void)demo::writable(u.fd, 10);
        continue;
      }
      if (!n && n.error() == reloco::from_errno(EIO))
        return {}; // nobody has the pty slave open yet
      return reloco::unexpected(reloco::error::invalid_state);
    }
  }
  static reloco::result<std::uint8_t> try_get_byte(demo::fd_uart &u) noexcept {
    if (!u.pending)
      return reloco::unexpected(reloco::error::try_again);
    const std::uint8_t b = *u.pending;
    u.pending.reset();
    return b;
  }
};
