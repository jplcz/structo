// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file shell.hpp
 * @brief `structo::bootldr::shell`: an interactive command line for the bootloader, running as a
 * task on the boot loader's reactor, with command registration. C++20 only.
 *
 * The shell reads a line from a `hw::uart_ref` (polling, so other tasks such as the
 * netstack keep running between keystrokes), echoes it with basic editing, splits it with
 * `split_command_line` and runs the registered command with that name. Commands are coroutines:
 * a command can `co_await` a TFTP download or a timer while the rest of the bootloader keeps going.
 *
 * Commands are owned by the client and plug into the shell like `udp_socket`s plug into the
 * netstack: `shell_command` is an intrusive list node, so registering needs no allocation.
 * A built-in `help` command lists everything registered.
 *
 * Evaluation context (`shell_context`, `shell_base::context()`): every line is expanded before it is split.
 *  - Variables: `set NAME VALUE`, `set -g NAME VALUE` (global), `unset NAME`. `$NAME` / `${NAME}` are replaced,
 *    except inside `'...'` or after a backslash; an unknown variable expands to nothing, and a substituted value is
 *    always exactly one argument (blanks and quotes in it are not interpreted).
 *  - Expressions: `$((expr))` is the decimal value of an integer expression (`+ - * / % << >> & | ^ ~`, parentheses,
 *    numbers like `0x1000`, variable names, calls such as `align_up(x, 0x1000)` or `min(a, b)`), e.g.
 *    `md $((base + 0x40)) 16`. See `evaluate_expression`; native functions are added with `context().add_function`.
 *  - Functions: `function NAME 'cmd1 $1; cmd2 $2'` defines a named sequence of statements (`;` separated; use single
 *    quotes so `$1` is not expanded while defining) that is run like a command: `NAME a b`. Each call has its own
 *    dynamic scope: `$0` is the name, `$1`.. the arguments, `$#` their count; variables it `set`s are local to the
 *    call (they shadow, never overwrite, the caller's and vanish on return), while `$name` still sees the caller's
 *    variables. `set -g` writes the global scope. Calls nest up to 16 deep; a failing statement ends the function.
 *
 * Scripts: a line may hold several statements separated by `;` (outside quotes). `shell::execute_script(sh, text)`
 * and `shell_base::run_script(text)` run a multi-line buffer (one line per `'\n'`), stopping at the first failure.
 *
 * Line editing: Backspace/DEL erase one character, Ctrl-U erases the line, Ctrl-C abandons it.
 *
 * ```cpp
 * // A command handler: a coroutine, noexcept, taking the command_call.
 * // `call.arg(0)` is the command name, `call.arg(1..)` its arguments, `call.ctx()` the pointer given at registration.
 * static reloco::local_task<void> cmd_peek(structo::bootldr::command_call &call) noexcept {
 *   if (call.argc() != 2)
 *     co_await reloco::unexpected(reloco::error::invalid_argument); // fail: the shell prints "error: N"
 *   auto addr = structo::bootldr::parse_number(call.arg(1));        // "0x1000", "4096", "0b101", ...
 *   if (!addr)
 *     co_await reloco::unexpected(addr.error());
 *   // print() formats with microfmt ("{}" fields, "{:x}" hex); \n is sent as \r\n.
 *   (void)call.print("{:#x}: {:#010x}\n", *addr, *reinterpret_cast<volatile std::uint32_t *>(*addr));
 * }
 *
 * structo::bootldr::shell sh{r, uart};                 // up to 256-char lines; arguments are heap-backed
 * structo::bootldr::shell_command peek{"peek", "peek <addr>: read a 32-bit word", cmd_peek};
 * (void)sh.add(peek);                                 // name, help text and handler; must outlive its registration
 * (void)sh.start();                                   // spawns the shell task; run the reactor as usual
 * ```
 */

#include <structo/bootldr/cmdline.hpp>
#include <structo/bootldr/reactor.hpp>
#include <structo/bootldr/shell_context.hpp>
#include <structo/hw/uart_ref.hpp>

#include <reloco/coroutine.hpp>
#include <reloco/error.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/pin_list.hpp>
#include <reloco/span.hpp>
#include <reloco/sso_string.hpp>
#include <reloco/sso_vector.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ptr.hpp>

#include <microfmt/formatters/reloco.hpp> // formats reloco::error by name
#include <microfmt/microfmt.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

#if RELOCO_HAS_COROUTINES

namespace structo::bootldr {

class shell_base;
class shell;
class command_call;

/**
 * @brief A registrable command; owned by the client. Registering links it into the shell (no
 * allocation); destroying it or the shell unlinks it (a pinned node, `reloco::pin_list`). `name` and `help` are not
 * copied and must outlive it.
 */
class RELOCO_POINTER shell_command {
public:
  /** @brief Handler coroutine. Fail with `co_await reloco::unexpected(err)` to make the shell print the error. */
  using handler_fn = reloco::local_task<void> (*)(command_call &) noexcept;

  /** @param name single word without spaces. @param help one-line usage text for `help`. @param ctx returned by
   * `command_call::ctx()`. */
  shell_command(reloco::string_view name RELOCO_LIFETIMEBOUND, reloco::string_view help RELOCO_LIFETIMEBOUND,
                handler_fn handler, void *ctx RELOCO_LIFETIMEBOUND = nullptr) noexcept
      : name_(name), help_(help), handler_(handler), ctx_(ctx) {}
  shell_command(const shell_command &) = delete;
  shell_command &operator=(const shell_command &) = delete;
  ~shell_command() = default; // the hook unlinks it

  /**
   * @brief A command whose handler gets @p target back typed: `Handler` is
   * `reloco::local_task<void> (*)(T &, command_call &) noexcept`. The command borrows @p target (as
   * `reloco::sink::to` does); `call.ctx()` is its address.
   */
  template <auto Handler, typename T>
  [[nodiscard]] static shell_command bind(reloco::string_view name RELOCO_LIFETIMEBOUND,
                                          reloco::string_view help RELOCO_LIFETIMEBOUND,
                                          T &target RELOCO_LIFETIMEBOUND) noexcept {
    static_assert(!std::is_const_v<T>, "shell_command::bind: the handler gets the target mutably");
    return shell_command(name, help, &trampoline<Handler, T>, std::addressof(target));
  }

  [[nodiscard]] reloco::string_view name() const & noexcept RELOCO_LIFETIMEBOUND { return name_; }

  [[nodiscard]] reloco::string_view name() const && = delete;
  [[nodiscard]] reloco::string_view help() const & noexcept RELOCO_LIFETIMEBOUND { return help_; }

  [[nodiscard]] reloco::string_view help() const && = delete;
  [[nodiscard]] bool registered() const noexcept { return hook_.linked(); }

private:
  friend class shell_base;
  friend class shell;

  template <auto Handler, typename T>
  RELOCO_CORO_WRAPPER static reloco::local_task<void> trampoline(command_call &call RELOCO_LIFETIMEBOUND) noexcept;

  reloco::pin_list_hook hook_;
  reloco::string_view name_;
  reloco::string_view help_;
  handler_fn handler_{};
  void *ctx_{};
};

/** @brief The non-template part of the shell: the command table, the evaluation context and console output. */
class RELOCO_OWNER shell_base {
public:
  /** @param alloc Heap of the variables, functions, expanded lines and word lists. */
  shell_base(const reactor &r RELOCO_LIFETIMEBOUND, hw::uart_ref uart RELOCO_LIFETIMEBOUND,
             reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND = reloco::default_allocator()) noexcept
      : io_(&r), alloc_(alloc), uart_(uart), ctx_(alloc),
        help_(shell_command::bind<&help_handler>("help", "help [command]: list the commands or show one", *this)),
        set_(shell_command::bind<&set_handler>(
            "set", "set [-g] [name [value]]: list variables, show or assign one (-g: global); $name, $((expr)) expand",
            *this)),
        unset_(shell_command::bind<&unset_handler>("unset", "unset <name>: remove a variable of the current scope",
                                                   *this)),
        function_(shell_command::bind<&function_handler>(
            "function", "function [name [body]]: list, show or define a function; body: 'cmd $1; cmd2'", *this)),
        unfunction_(
            shell_command::bind<&unfunction_handler>("unfunction", "unfunction <name>: remove a function", *this)) {
    (void)add(help_);
    (void)add(set_);
    (void)add(unset_);
    (void)add(function_);
    (void)add(unfunction_);
  }
  shell_base(const shell_base &) = delete;
  shell_base &operator=(const shell_base &) = delete;
  ~shell_base() = default; // the list unlinks the commands still on it

  /** @brief The reactor the shell and its commands run on. */
  [[nodiscard]] const reactor &io() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("io_ was bound from the reactor the constructor borrows (RELOCO_LIFETIMEBOUND)") { return *io_; }
  }

  [[nodiscard]] const reactor &io() const && = delete;
  /** @brief The heap the shell allocates from (also for commands). */
  [[nodiscard]] reloco::allocator_ref allocator() const & noexcept RELOCO_LIFETIMEBOUND { return alloc_; }

  [[nodiscard]] reloco::allocator_ref allocator() const && = delete;

  /** @brief Variables, shell-defined functions and expression functions the lines are evaluated against. */
  [[nodiscard]] shell_context &context() & noexcept RELOCO_LIFETIMEBOUND { return ctx_; }
  [[nodiscard]] const shell_context &context() const & noexcept RELOCO_LIFETIMEBOUND { return ctx_; }

  [[nodiscard]] const shell_context &context() const && = delete;

  /**
   * @brief Registers `cmd`. `error::invalid_state` if it is already registered (here or elsewhere),
   * `error::invalid_argument` for an empty name or one containing blanks, `error::already_exists` for a duplicate name.
   */
  [[nodiscard]] reloco::result<void> add(const shell_command &cmd) const noexcept {
    if (cmd.registered())
      return reloco::unexpected(reloco::error::invalid_state);
    const reloco::string_view n = cmd.name_;
    if (n.empty())
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::size_t i = 0; i < n.size(); ++i)
      if (n[i] == ' ' || n[i] == '\t')
        return reloco::unexpected(reloco::error::invalid_argument);
    if (find(n))
      return reloco::unexpected(reloco::error::already_exists);
    commands_.push_back(cmd); // no borrow: the command unlinks itself as it goes
    return {};
  }

  /** @brief Unregisters `cmd` (no-op if it is not registered here). */
  void remove(const shell_command &cmd) const noexcept {
    if (commands_.contains(cmd))
      commands_.remove(cmd);
  }

  /** @brief The command called `name`, if one is registered. */
  [[nodiscard]] reloco::optional<shell_command &> find(reloco::string_view name) const noexcept {
    for (reloco::optional<shell_command &> c = commands_.front(); c; c = commands_.next(*c))
      if (c->name_ == name)
        return c;
    return reloco::nullopt;
  }

  /** @brief Writes text to the console (`'\n'` becomes `"\r\n"`). */
  [[nodiscard]] reloco::result<void> write(reloco::string_view text) const noexcept { return uart_.write_string(text); }

  /**
   * @brief Formats with microfmt straight into the UART (`'\n'` becomes `"\r\n"`): no intermediate buffer, so
   * output length is unlimited. Returns the first UART error, if any.
   */
  template <typename... Args>
  [[nodiscard]] reloco::result<void> print(microfmt::string_view fmt, const Args &...args) const noexcept {
    struct RELOCO_POINTER uart_out {
      const hw::uart_ref &uart;
      reloco::result<void> status;
      void write(reloco::string_view sv) noexcept {
        if (status)
          status = uart.write_string(sv);
      }
    } out{uart_, {}};
    microfmt::format_to(reloco::sink::to<&uart_out::write>(out), fmt, args...);
    return out.status;
  }

  /**
   * @brief Runs a script: one line per `'\n'` (a trailing `'\r'` is ignored), each line holding `;`-separated
   * statements. Runs in the current variable scope. Stops at the first failing statement and returns its error.
   * `script` must stay valid until the task finishes. Calls (functions, nested scripts) nest up to 16 deep, else
   * `error::out_of_range`.
   */
  [[nodiscard]] reloco::local_task<void> run_script(reloco::string_view script) noexcept {
    if (depth_ >= max_call_depth)
      co_await reloco::unexpected(reloco::error::out_of_range);
    depth_guard guard{*this}; // the way to the shell meanwhile
    std::size_t start = 0;
    for (std::size_t i = 0; i <= script.size(); ++i) {
      if (i != script.size() && script[i] != '\n')
        continue;
      std::size_t end = i;
      if (end > start && script[end - 1] == '\r')
        --end;
      co_await co_await guard.sh.run_statements(script.substr(start, end - start));
      start = i + 1;
    }
  }

protected:
  static constexpr int max_call_depth = 16;

  /**
   * @brief Runs one statement: expands it with the context, splits it into words and runs the command or shell
   * function named by the first one. Reports syntax errors and unknown commands on the console (`reported_`).
   * The expanded line and its words live in the statement's own frame: a command that runs a nested statement
   * leaves them untouched.
   */
  [[nodiscard]] reloco::local_task<void> run_statement(reloco::string_view text) noexcept;

  /**
   * @brief Runs `text` as statements separated by `;` outside quotes and backslash escapes; the first failure
   * ends it. `text` must stay valid while it runs.
   */
  [[nodiscard]] reloco::local_task<void> run_statements(reloco::string_view text) noexcept {
    std::size_t start = 0;
    char quote = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
      const bool end = i == text.size();
      const char c = end ? '\0' : text[i];
      if (!end && c == '\\' && quote != '\'') {
        ++i;
      } else if (!end && quote == 0 && (c == '"' || c == '\'')) {
        quote = c;
      } else if (!end && quote == c) {
        quote = 0;
      } else if (end || (c == ';' && quote == 0)) {
        co_await co_await run_statement(text.substr(start, i - start));
        start = i + 1;
      }
    }
  }

  reloco::value_ptr<const reactor> io_;
  reloco::allocator_ref alloc_;
  hw::uart_ref uart_;
  shell_context ctx_;
  bool reported_ = false; // the failure of the current line is already on the console

private:
  // Runs the function named by the first word, with the words as $0..: in its own dynamic scope, so its
  // variables and positional parameters vanish when it returns and cannot overwrite the caller's.
  [[nodiscard]] reloco::local_task<void> call_function(reloco::string_view line,
                                                       reloco::span<const command_word> words) noexcept {
    if (depth_ >= max_call_depth)
      co_await reloco::unexpected(reloco::error::out_of_range);
    auto found = ctx_.function_body(words[0].in(line));
    if (!found)
      co_await reloco::unexpected(found.error());
    // Copy the body: the function may be redefined or removed while it runs.
    auto body = reloco::sso_string::try_allocate(alloc_, *found);
    if (!body)
      co_await reloco::unexpected(body.error());

    shell_context::scope frame{ctx_}; // the innermost scope until it goes
    if (auto r = frame.set_args(line, words); !r)
      co_await reloco::unexpected(r.error());
    depth_guard guard{*this}; // the way to the shell meanwhile

    co_await co_await guard.sh.run_statements(body->view());
  }

  // Counts one call level for its life and is the way to the shell meanwhile (Rust: a guard holding the `&mut`).
  struct RELOCO_POINTER depth_guard {
    shell_base &sh;
    explicit depth_guard(shell_base &s RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept : sh(s) {
      ++sh.depth_;
    }
    ~depth_guard() { --sh.depth_; }
    depth_guard(const depth_guard &) = delete;
    depth_guard &operator=(const depth_guard &) = delete;
    depth_guard(depth_guard &&) = delete;
    depth_guard &operator=(depth_guard &&) = delete;
  };

  static reloco::local_task<void> help_handler(shell_base &self, command_call &call) noexcept;
  static reloco::local_task<void> set_handler(shell_base &self, command_call &call) noexcept;
  static reloco::local_task<void> unset_handler(shell_base &self, command_call &call) noexcept;
  static reloco::local_task<void> function_handler(shell_base &self, command_call &call) noexcept;
  static reloco::local_task<void> unfunction_handler(shell_base &self, command_call &call) noexcept;

  int depth_ = 0;
  reloco::pin_list<shell_command, &shell_command::hook_> commands_;
  shell_command help_;
  shell_command set_;
  shell_command unset_;
  shell_command function_;
  shell_command unfunction_;
};

/** @brief What a command handler receives: its arguments, output and registration context. */
class RELOCO_POINTER command_call {
public:
  command_call(shell_base &sh RELOCO_LIFETIMEBOUND, reloco::string_view line RELOCO_LIFETIMEBOUND,
               reloco::span<const command_word> words RELOCO_LIFETIMEBOUND, void *ctx RELOCO_LIFETIMEBOUND) noexcept
      : sh_(sh), line_(line), words_(words), ctx_(ctx) {}

  [[nodiscard]] shell_base &sh() const & noexcept RELOCO_LIFETIMEBOUND { return sh_; }

  [[nodiscard]] shell_base &sh() const && = delete;
  /** @brief Number of words including the command name. */
  [[nodiscard]] std::size_t argc() const noexcept { return words_.size(); }
  /** @brief Word `i` (0 = command name); empty if out of range. */
  [[nodiscard]] reloco::string_view arg(std::size_t i) const & noexcept RELOCO_LIFETIMEBOUND {
    return i < words_.size() ? words_[i].in(line_) : reloco::string_view();
  }

  [[nodiscard]] reloco::string_view arg(std::size_t i) const && = delete;
  /** @brief The pointer given to the `shell_command` constructor. */
  [[nodiscard]] void *ctx() const & noexcept RELOCO_LIFETIMEBOUND { return ctx_; }

  [[nodiscard]] void *ctx() const && = delete;

  [[nodiscard]] reloco::result<void> write(reloco::string_view text) const noexcept { return sh_.write(text); }
  /** @brief Formats with microfmt and writes the result; see `shell_base::print`. */
  template <typename... Args>
  [[nodiscard]] reloco::result<void> print(microfmt::string_view fmt, const Args &...args) const noexcept {
    return sh_.print(fmt, args...);
  }

private:
  shell_base &sh_;
  reloco::string_view line_;
  reloco::span<const command_word> words_;
  void *ctx_{};
};

template <auto Handler, typename T>
RELOCO_CORO_WRAPPER reloco::local_task<void>
shell_command::trampoline(command_call &call RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("only bind registers this trampoline, beside the address of a T the command borrows") {
    return Handler(*static_cast<T *>(call.ctx()), call);
  }
}

inline reloco::local_task<void> shell_base::run_statement(reloco::string_view text) noexcept {
  // The statement's own buffers, in this frame: a nested statement the command runs gets its own.
  reloco::sso_string expanded(alloc_);
  if (auto r = ctx_.expand(text, expanded); !r)
    co_await reloco::unexpected(r.error());
  if (expanded.empty())
    co_return;
  // A line of N characters has at most (N + 1) / 2 words.
  reloco::sso_vector<command_word, 8> words(alloc_);
  if (auto r = words.try_resize((expanded.size() + 1) / 2); !r)
    co_await reloco::unexpected(r.error());
  auto n = split_command_line(reloco::span<char>(expanded), reloco::span<command_word>(words));
  if (!n) {
    (void)write("syntax error\n");
    reported_ = true;
    co_await reloco::unexpected(n.error());
  }
  if (*n == 0)
    co_return;
  const reloco::string_view line = expanded.view();
  const reloco::span<const command_word> argv = reloco::span<const command_word>(words).first(*n);

  const reloco::string_view name = argv[0].in(line);
  if (const reloco::optional<shell_command &> cmd = find(name)) {
    // Read before it runs: the handler may unregister or destroy its command.
    const shell_command::handler_fn handler = cmd->handler_;
    command_call call{*this, line, argv, cmd->ctx_};
    co_await co_await handler(call);
    co_return;
  }
  if (ctx_.function_body(name).has_value()) {
    co_await co_await call_function(line, argv);
    co_return;
  }
  (void)print("unknown command: {}\n", name);
  reported_ = true;
  co_await reloco::unexpected(reloco::error::not_found);
}

inline reloco::local_task<void> shell_base::help_handler(shell_base &self, command_call &call) noexcept {
  if (call.argc() == 2) { // "help <command>"
    const reloco::optional<shell_command &> c = self.find(call.arg(1));
    if (!c)
      co_await reloco::unexpected(reloco::error::not_found);
    (void)call.print("{}\n", c->help_);
    co_return;
  }
  for (reloco::optional<shell_command &> c = self.commands_.front(); c; c = self.commands_.next(*c)) {
    if (auto r = call.write(c->name_); !r)
      co_await reloco::unexpected(r.error());
    (void)call.print("  {}\n", c->help_);
  }
}

inline reloco::local_task<void> shell_base::set_handler(shell_base &self, command_call &call) noexcept {
  const bool global = call.argc() > 1 && call.arg(1) == "-g";
  const std::size_t argc = call.argc() - static_cast<std::size_t>((global ? 1 : 0)); // words without "-g"
  const std::size_t first = static_cast<std::size_t>(global ? 2 : 1);                // index of the name
  if (argc == 1) {
    self.ctx_.for_each_variable(
        [&call](reloco::string_view k, reloco::string_view v) { (void)call.print("{}={}\n", k, v); });
    co_return;
  }
  if (argc == 2 && !global) {
    auto v = self.ctx_.get(call.arg(first));
    if (!v)
      co_await reloco::unexpected(v.error());
    (void)call.print("{}\n", *v);
    co_return;
  }
  if (argc != 3)
    co_await reloco::unexpected(reloco::error::invalid_argument);
  auto r = global ? self.ctx_.set_global(call.arg(first), call.arg(first + 1))
                  : self.ctx_.set(call.arg(first), call.arg(first + 1));
  if (!r)
    co_await reloco::unexpected(r.error());
}

inline reloco::local_task<void> shell_base::unset_handler(shell_base &self, command_call &call) noexcept {
  if (call.argc() != 2)
    co_await reloco::unexpected(reloco::error::invalid_argument);
  if (auto r = self.ctx_.unset(call.arg(1)); !r)
    co_await reloco::unexpected(r.error());
}

inline reloco::local_task<void> shell_base::function_handler(shell_base &self, command_call &call) noexcept {
  if (call.argc() == 1) {
    self.ctx_.for_each_function([&call](reloco::string_view k, reloco::string_view) { (void)call.print("{}\n", k); });
    co_return;
  }
  if (call.argc() == 2) {
    auto body = self.ctx_.function_body(call.arg(1));
    if (!body)
      co_await reloco::unexpected(body.error());
    (void)call.print("{}\n", *body);
    co_return;
  }
  if (call.argc() != 3)
    co_await reloco::unexpected(reloco::error::invalid_argument);
  if (self.find(call.arg(1))) // a command of that name would hide the function
    co_await reloco::unexpected(reloco::error::already_exists);
  if (auto r = self.ctx_.define_function(call.arg(1), call.arg(2)); !r)
    co_await reloco::unexpected(r.error());
}

inline reloco::local_task<void> shell_base::unfunction_handler(shell_base &self, command_call &call) noexcept {
  if (call.argc() != 2)
    co_await reloco::unexpected(reloco::error::invalid_argument);
  if (auto r = self.ctx_.undefine_function(call.arg(1)); !r)
    co_await reloco::unexpected(r.error());
}

/**
 * @brief The interactive shell. A typed line holds at most `line_capacity` characters (inline storage); the
 * expanded line and the word list grow on the heap (the shell's allocator).
 * Owned by the client; `start()` spawns it as a task on the reactor, the destructor stops it.
 */
class shell : public shell_base {
public:
  /** @brief Longest line that can be typed or passed to `execute()` (before variable expansion). */
  static constexpr std::size_t line_capacity = 256;

  /** @param prompt printed before each line; must outlive the shell. */
  shell(const reactor &r RELOCO_LIFETIMEBOUND, hw::uart_ref uart RELOCO_LIFETIMEBOUND,
        reloco::string_view prompt RELOCO_LIFETIMEBOUND = "> ",
        reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND = reloco::default_allocator()) noexcept
      : shell_base(r, uart, alloc), prompt_(prompt), task_(r) {}
  ~shell() { stop(); }
  shell(const shell &) = delete;
  shell &operator=(const shell &) = delete;
  shell(shell &&) = delete;
  shell &operator=(shell &&) = delete;

  /** @brief Spawns the shell task. `error::invalid_state` if already running. */
  [[nodiscard]] reloco::result<void> start() noexcept {
    if (task_.running())
      return reloco::unexpected(reloco::error::invalid_state);
    // The shell is pinned (no moves) and its destructor ends the task before its other members go.
    reloco::optional<shell &> self;
    RELOCO_UNSAFE("a pinned owner of its task: the task handle ends it before the shell's other members go") {
      self = reloco::unsafe_unbound(reloco::optional<shell &>(*this));
    }
    return task_.spawn(loop(*self));
  }

  /** @brief Ends the shell task at once (a command that is currently running is destroyed with it). Not from inside
   * the shell's own commands. */
  void stop() noexcept {
    if (!task_.running())
      return;
    task_.abort_now();
    busy_ = false;
    line_.clear();
  }

  [[nodiscard]] bool running() const noexcept { return task_.running(); }

  /**
   * @brief Runs one command line without the console (boot scripts, tests). `line` is copied before the
   * first suspension, but the task is lazy: keep `line` alive until the task has been spawned/awaited.
   * Fails with `error::out_of_bounds` if it exceeds `line_capacity`, `error::busy` while a command runs or a line is
   * being typed, `error::invalid_argument` for a syntax error, `error::not_found` for an unknown command, or
   * the command's own error. Nothing is printed for those failures.
   */
  [[nodiscard]] static reloco::local_task<void> execute(shell &sh, reloco::string_view line) noexcept {
    if (sh.busy_ || !sh.line_.empty())
      co_await reloco::unexpected(reloco::error::busy);
    if (auto r = sh.line_.try_assign(line); !r)
      co_await reloco::unexpected(r.error());
    co_await co_await run_line(sh);
  }

  /**
   * @brief Runs a multi-line script without the console, like `execute()`: see `shell_base::run_script`.
   * Fails with `error::busy` while a command runs or a line is being typed. `script` must stay valid until the
   * task has finished.
   */
  [[nodiscard]] static reloco::local_task<void> execute_script(shell &sh, reloco::string_view script) noexcept {
    if (sh.busy_ || !sh.line_.empty())
      co_await reloco::unexpected(reloco::error::busy);
    busy_guard guard{sh}; // mutable: the way to the shell meanwhile
    co_await co_await guard.sh.run_script(script);
  }

private:
  // Marks the shell busy for its life and is the way to it meanwhile (Rust: a guard holding the `&mut`).
  struct RELOCO_POINTER busy_guard {
    shell &sh;
    explicit busy_guard(shell &s RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept : sh(s) {
      sh.busy_ = true;
    }
    ~busy_guard() { sh.busy_ = false; }
    busy_guard(const busy_guard &) = delete;
    busy_guard &operator=(const busy_guard &) = delete;
    busy_guard(busy_guard &&) = delete;
    busy_guard &operator=(busy_guard &&) = delete;
  };

  // Runs line_ as one statement (busy_ keeps execute() out meanwhile), then empties it.
  static reloco::local_task<void> run_line(shell &sh) noexcept {
    busy_guard guard{sh}; // mutable: the way to the shell meanwhile
    // The line is taken out first: the statements run on the shell, so they cannot also be a view of its buffer.
    const reloco::inline_string<line_capacity> line = std::exchange(guard.sh.line_, {});
    auto r = co_await guard.sh.run_statements(line.view());
    guard.sh.line_.clear();
    if (!r)
      co_await reloco::unexpected(r.error());
  }

  static reloco::local_task<void> loop(shell &sh) noexcept {
    (void)sh.write(sh.prompt_);
    bool last_cr = false;
    for (;;) {
      auto ready = sh.uart_.rx_ready();
      if (!ready)
        co_await reloco::unexpected(ready.error());
      if (!*ready) {
        co_await reloco::io::schedule(sh.io());
        continue;
      }
      auto got = sh.uart_.try_get_byte();
      if (!got) {
        if (got.error() == reloco::error::try_again)
          continue;
        co_await reloco::unexpected(got.error());
      }
      const std::uint8_t b = *got;
      const bool was_cr = last_cr;
      last_cr = b == '\r';

      if (b == '\r' || (b == '\n' && !was_cr)) {
        (void)sh.write("\n");
        sh.reported_ = false;
        auto r = co_await run_line(sh);
        if (!r && !sh.reported_) {
          (void)sh.print("error: {}\n", r.error());
        }
        (void)sh.write(sh.prompt_);
      } else if (b == 0x7f || b == 0x08) {
        if (!sh.line_.empty()) {
          (void)sh.line_.try_pop_back();
          (void)sh.write("\b \b");
        }
      } else if (b == 0x15) { // Ctrl-U
        while (!sh.line_.empty()) {
          (void)sh.line_.try_pop_back();
          (void)sh.write("\b \b");
        }
      } else if (b == 0x03) { // Ctrl-C
        sh.line_.clear();
        (void)sh.write("^C\n");
        (void)sh.write(sh.prompt_);
      } else if (b >= 0x20 && b < 0x7f) {
        if (sh.line_.try_push_back(static_cast<char>(b))) {
          (void)sh.uart_.put_byte(b);
        } else {
          (void)sh.uart_.put_byte(0x07); // bell: line full
        }
      }
      co_await reloco::io::schedule(sh.io());
    }
  }

  reloco::string_view prompt_;
  reloco::inline_string<line_capacity> line_; // the line being typed
  bool busy_ = false;
  task_handle<> task_; // last: destroyed first, so the task ends before the state it uses
};

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
