// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file shell_context.hpp
 * @brief `structo::bootldr::shell_context`: the state a shell command line is evaluated against: variables,
 * positional parameters, shell-defined functions and native expression functions. Sans-IO, heap-backed
 * (`reloco::flat_map` / `reloco::string` on the given allocator), works in C++17.
 *
 * Dynamic scoping: variables live in a chain of `scope`s. The context starts with one global scope; each
 * shell-function call enters a new `scope` (an RAII object owned by the caller), so
 *  - lookups (`$name`) search the innermost scope first, then the callers' scopes, up to the global one;
 *  - `set` creates or updates a variable in the innermost scope only, so a function cannot leak or overwrite
 *    its caller's variables (use `set_global` to write the global scope deliberately);
 *  - positional parameters (`$0` = function name, `$1`.., `$#`) belong to the innermost scope only;
 *  - leaving the scope drops everything it defined.
 *
 * Expansion (`expand`) replaces `$name`, `${name}`, `$1`, `${10}`, `$#` and `$((expression))` in a line.
 * Expressions are evaluated by `evaluate_expression`; `name(a, b)` inside them calls a native function added with
 * `add_function` (or the built-ins `min`, `max`, `align_up`, `align_down`).
 *
 * ```cpp
 * structo::bootldr::shell_context ctx{reloco::default_allocator()}; // every string/map allocates from here
 * (void)ctx.set("base", "0x80000000");                              // variable in the current (global) scope
 *
 * // A native function usable as $((crc(a, b))): receives the evaluated arguments, returns the value.
 * // `user` is the pointer given at registration.
 * (void)ctx.add_function("crc", +[](void *user, reloco::span<const std::uint64_t> args) noexcept
 *                                   -> reloco::result<std::uint64_t> { return args.size() == 2 ? args[0] ^ args[1] : 0;
 * }, nullptr);
 *
 * {
 *   structo::bootldr::shell_context::scope call{ctx}; // a function call's own variables, entered until it goes:
 *                                                     // `set` and `$name` use it first, then the outer scopes
 *   (void)ctx.set("base", "1");                       // shadows the global `base` until `call` ends
 * }
 * ```
 */

#include <structo/bootldr/cmdline.hpp>

#include <reloco/allocator.hpp>
#include <reloco/error.hpp>
#include <reloco/flat_map.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/sso_string.hpp>
#include <reloco/string.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ptr.hpp>
#include <reloco/vector.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

namespace structo::bootldr {

/** @brief Orders names; lets the maps be searched with a `string_view`. */
struct variable_less {
  static reloco::string_view sv(reloco::string_view v RELOCO_LIFETIMEBOUND) noexcept { return v; }
  static reloco::string_view sv(const reloco::string &v RELOCO_LIFETIMEBOUND) noexcept { return v.view(); }
  template <typename A, typename B> bool operator()(const A &a, const B &b) const noexcept { return sv(a) < sv(b); }
};

/** @brief See the file comment. Not copyable or movable (scopes point back to it). */
class RELOCO_OWNER shell_context {
  using string_map = reloco::flat_map<reloco::string, reloco::string, variable_less>;

public:
  /** @brief A native function callable from expressions; `user` is the pointer given to `add_function`. */
  using native_fn = reloco::result<std::uint64_t> (*)(void *user, reloco::span<const std::uint64_t> args) noexcept;

  /**
   * @brief One level of the dynamic scope chain: variables and positional parameters. Owned by the caller
   * (typically a stack object in a function call): it is the innermost scope from its construction to its
   * destruction, so scopes nest (LIFO). A pinned node: it cannot move, and it leaves the chain in its destructor, so
   * the chain never points at a dead scope; it keeps no borrow of the context, which detaches every live scope (all
   * of them are on the chain) when it goes first.
   */
  class RELOCO_PIN_LINK scope {
  public:
    explicit scope(shell_context &ctx) noexcept : scope(ctx, root_tag{}) { enter(); }
    scope(const scope &) = delete;
    scope &operator=(const scope &) = delete;
    scope(scope &&) = delete;
    scope &operator=(scope &&) = delete;
    ~scope() { leave(); }

    /** @brief Sets `$0..$n` to the given words (copied). `error::out_of_memory` on allocation failure. */
    [[nodiscard]] reloco::result<void> set_args(reloco::string_view line,
                                                reloco::span<const command_word> words) noexcept {
      args_.clear();
      if (const auto r = args_.try_reserve(words.size()); !r)
        return r;
      for (const command_word &w : words) {
        auto s = reloco::string::try_allocate(alloc_, w.in(line));
        if (!s)
          return reloco::unexpected(s.error());
        if (const auto r = args_.try_push_back(std::move(*s)); !r)
          return r;
      }
      return {};
    }

  private:
    friend class shell_context;
    struct root_tag {};

    // The global scope: the context's own, never entered (the chain starts at it).
    scope(shell_context &ctx, root_tag) noexcept : alloc_(ctx.alloc_), vars_(ctx.alloc_), args_(ctx.alloc_) {
      RELOCO_UNSAFE("a pin link: the scope leaves the chain as it goes, and the context detaches it as it goes") {
        ctx_ = &ctx;
      }
    }

    // Makes this the innermost scope.
    void enter() noexcept {
      if (active_ || ctx_.get() == nullptr)
        return;
      shell_context &c = context();
      parent_ = c.current_;
      RELOCO_UNSAFE("a scope cannot move and leaves the chain in its destructor, so the context never points at a "
                    "dead one (Pin and Drop)") {
        c.current_ = this;
      }
      active_ = true;
    }
    // Pops this scope; its caller's scope becomes the innermost again.
    void leave() noexcept {
      if (!active_)
        return;
      shell_context &c = context();
      if (c.current_.get() == this)
        c.current_ = parent_;
      active_ = false;
    }

    // Set while active_ (the context nulls both as it goes) and in enter(), which checks it.
    [[nodiscard]] shell_context &context() const noexcept {
      RELOCO_UNSAFE("ctx_ is the context, which detaches (nulls) it before it goes; callers check it is set") {
        return *ctx_;
      }
    }
    // The scope entered before this one: it leaves after this one does (LIFO), so it is alive.
    [[nodiscard]] reloco::optional<const scope &> parent() const noexcept {
      RELOCO_UNSAFE("parent_ is the scope entered before this one, which leaves after it (LIFO)") {
        return parent_.as_ref();
      }
    }

    reloco::value_ptr<shell_context> ctx_; // null once the context has gone
    reloco::value_ptr<scope> parent_;
    reloco::allocator_ref alloc_;
    bool active_ = false;
    string_map vars_;
    reloco::vector<reloco::string> args_;
  };

  explicit shell_context(reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND = reloco::default_allocator()) noexcept
      : alloc_(alloc), natives_(alloc), functions_(alloc), global_(*this, scope::root_tag{}), current_(&global_) {}
  shell_context(const shell_context &) = delete;
  shell_context &operator=(const shell_context &) = delete;
  shell_context(shell_context &&) = delete;
  shell_context &operator=(shell_context &&) = delete;
  // The scopes still entered outlive it: they are detached, so they neither reach it nor relink as they go.
  ~shell_context() {
    reloco::value_ptr<scope> s = current_;
    while (s.get() != nullptr && s.get() != &global_) {
      RELOCO_UNSAFE("an entered scope is alive: it leaves the chain before it dies") {
        scope &entered = *s;
        s = entered.parent_;
        entered.ctx_ = nullptr;
        entered.active_ = false;
      }
    }
  }

  [[nodiscard]] reloco::allocator_ref allocator() const & noexcept RELOCO_LIFETIMEBOUND { return alloc_; }

  [[nodiscard]] reloco::allocator_ref allocator() const && = delete;

  /** @brief True for `[A-Za-z_][A-Za-z0-9_]*`: the names variables and functions may have. */
  [[nodiscard]] static bool valid_name(reloco::string_view n) noexcept {
    if (n.empty())
      return false;
    for (std::size_t i = 0; i < n.size(); ++i)
      if (!is_name_char(n[i], i == 0))
        return false;
    return true;
  }

  // ---- variables ----

  /**
   * @brief Sets variable `name` in the innermost scope (copied to the heap), creating or replacing it.
   * `error::invalid_argument` for an invalid name, `error::out_of_memory` on allocation failure.
   */
  [[nodiscard]] reloco::result<void> set(reloco::string_view name, reloco::string_view value) noexcept {
    if (!valid_name(name))
      return reloco::unexpected(reloco::error::invalid_argument);
    const reloco::allocator_ref alloc = alloc_;
    return assign(alloc, current().vars_, name, value);
  }

  /** @brief Like `set`, but writes the global (outermost) scope. */
  [[nodiscard]] reloco::result<void> set_global(reloco::string_view name, reloco::string_view value) noexcept {
    if (!valid_name(name))
      return reloco::unexpected(reloco::error::invalid_argument);
    return assign(alloc_, global_.vars_, name, value);
  }

  /** @brief Removes `name` from the innermost scope only; `error::not_found` if that scope does not define it. */
  [[nodiscard]] reloco::result<void> unset(reloco::string_view name) noexcept {
    return current().vars_.try_remove(name);
  }

  /**
   * @brief The value of `name` searched from the innermost scope outwards, or `error::not_found`. A name made of
   * digits is a positional parameter of the innermost scope. Valid until the variable changes.
   */
  [[nodiscard]] reloco::result<reloco::string_view>
  get(reloco::string_view name RELOCO_LIFETIMEBOUND) const noexcept RELOCO_LIFETIMEBOUND {
    if (!name.empty() && name[0] >= '0' && name[0] <= '9')
      return positional(name);
    for (reloco::optional<const scope &> s = current(); s; s = s->parent()) {
      auto found = s->vars_.try_find(name);
      if (found)
        return found->second.view();
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /** @brief Calls `f(name, value)` for every visible variable, innermost scope first, skipping shadowed ones. */
  template <typename F> void for_each_variable(F &&f) const noexcept {
    for (reloco::optional<const scope &> s = current(); s; s = s->parent())
      for (const auto &kv : s->vars_) {
        bool shadowed = false;
        for (reloco::optional<const scope &> inner = current(); inner && inner.as_ptr() != s.as_ptr();
             inner = inner->parent())
          shadowed = shadowed || inner->vars_.contains(kv.first.view());
        if (!shadowed)
          f(kv.first.view(), kv.second.view());
      }
  }

  /** @brief Number of positional parameters of the innermost scope (`$#`), not counting `$0`. */
  [[nodiscard]] std::size_t positional_count() const noexcept {
    return current().args_.empty() ? 0 : current().args_.size() - 1;
  }

  // ---- shell-defined functions (named command sequences; run by the shell) ----

  /** @brief Defines or replaces function `name` with `body` (statements separated by `;`). */
  [[nodiscard]] reloco::result<void> define_function(reloco::string_view name, reloco::string_view body) noexcept {
    if (!valid_name(name))
      return reloco::unexpected(reloco::error::invalid_argument);
    return assign(alloc_, functions_, name, body);
  }
  /** @brief Removes function `name`; `error::not_found` if it is not defined. */
  [[nodiscard]] reloco::result<void> undefine_function(reloco::string_view name) noexcept {
    return functions_.try_remove(name);
  }
  /** @brief The body of function `name`, or `error::not_found`. Valid until the function changes. */
  [[nodiscard]] reloco::result<reloco::string_view>
  function_body(reloco::string_view name RELOCO_LIFETIMEBOUND) const noexcept {
    auto found = functions_.try_find(name);
    if (!found)
      return reloco::unexpected(found.error());
    return found->second.view();
  }
  /** @brief Calls `f(name, body)` for every defined function. */
  template <typename F> void for_each_function(F &&f) const noexcept {
    for (const auto &kv : functions_)
      f(kv.first.view(), kv.second.view());
  }

  // ---- native expression functions ----

  /** @brief Registers `fn` as `name(...)` for expressions, replacing an earlier one with the same name. */
  [[nodiscard]] reloco::result<void> add_function(reloco::string_view name, native_fn fn,
                                                  void *user RELOCO_LIFETIME_CAPTURE_BY_THIS = nullptr) noexcept {
    if (!valid_name(name))
      return reloco::unexpected(reloco::error::invalid_argument);
    if (auto existing = natives_.try_at(name)) {
      *existing = native_entry{fn, user};
      return {};
    }
    auto k = reloco::string::try_allocate(alloc_, name);
    if (!k)
      return reloco::unexpected(k.error());
    auto ins = natives_.try_insert(std::move(*k), native_entry{fn, user});
    if (!ins)
      return reloco::unexpected(ins.error());
    return {};
  }
  /**
   * @brief Registers `Fn` as `name(...)`, getting @p user back typed: `Fn` is
   * `reloco::result<std::uint64_t> (*)(T &, reloco::span<const std::uint64_t>) noexcept`. The context borrows
   * @p user until the function is replaced or removed.
   */
  template <auto Fn, typename T>
  [[nodiscard]] reloco::result<void> add_function(reloco::string_view name,
                                                  T &user RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    static_assert(!std::is_const_v<T>, "shell_context::add_function: the function gets its target mutably");
    return add_function(name, &native_trampoline<Fn, T>, std::addressof(user));
  }
  /** @brief Unregisters native function `name`; `error::not_found` if unknown. */
  [[nodiscard]] reloco::result<void> remove_function(reloco::string_view name) noexcept {
    return natives_.try_remove(name);
  }

  /**
   * @brief Calls expression function `name`: registered natives first, then the built-ins `min(a,b)`, `max(a,b)`,
   * `align_up(x,a)`, `align_down(x,a)`. `error::not_found` for an unknown name, `error::invalid_argument` for a
   * wrong argument count or a zero alignment.
   */
  [[nodiscard]] reloco::result<std::uint64_t> call(reloco::string_view name,
                                                   reloco::span<const std::uint64_t> args) const noexcept {
    if (auto found = natives_.try_find(name))
      return found->second.fn(found->second.user.get(), args);
    const bool two = args.size() == 2;
    if (name == "min" || name == "max") {
      if (!two)
        return reloco::unexpected(reloco::error::invalid_argument);
      const bool lt = args[0] < args[1];
      return (name == "min") == lt ? args[0] : args[1];
    }
    if (name == "align_up" || name == "align_down") {
      if (!two || args[1] == 0)
        return reloco::unexpected(reloco::error::invalid_argument);
      const std::uint64_t down = args[0] - args[0] % args[1];
      return name == "align_down" || down == args[0] ? down : down + args[1];
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  // ---- evaluation ----

  /** @brief Evaluates an integer expression with this context's variables and functions (see `evaluate_expression`). */
  [[nodiscard]] reloco::result<std::uint64_t> evaluate(reloco::string_view text) const noexcept {
    return evaluate_expression(
        text, [this](reloco::string_view n) noexcept { return get(n); },
        [this](reloco::string_view n, reloco::span<const std::uint64_t> a) noexcept { return call(n, a); });
  }

  /**
   * @brief Copies `in` to `out` (replacing its contents) with `$name`, `${name}`, `$N`, `${N}`, `$#` and
   * `$((expression))` substituted. Nothing is substituted inside `'...'` or after a backslash. Variable values are
   * backslash-escaped so `split_command_line` sees each as one word; an unknown variable expands to nothing.
   * `error::invalid_argument` for an unterminated or invalid expression, `error::out_of_memory` on allocation failure.
   */
  [[nodiscard]] reloco::result<void> expand(reloco::string_view in, reloco::sso_string &out) const noexcept {
    out.clear();
    char quote = 0;
    std::size_t i = 0;
    while (i < in.size()) {
      const char c = in[i];
      if (c == '\\' && quote != '\'') {
        if (const auto r = out.try_append(in.substr(i, 2)); !r)
          return r;
        i += 2;
        continue;
      }
      if (quote == 0 && (c == '"' || c == '\'')) {
        quote = c;
      } else if (quote == c) {
        quote = 0;
      } else if (c == '$' && quote != '\'') {
        std::size_t used = 0;
        const auto r = expand_dollar(in.substr(i), quote, out, used);
        if (!r)
          return r;
        if (used != 0) {
          i += used;
          continue;
        }
      }
      if (const auto r = out.try_push_back(c); !r)
        return r;
      ++i;
    }
    return {};
  }

private:
  template <auto Fn, typename T>
  static reloco::result<std::uint64_t> native_trampoline(void *user, reloco::span<const std::uint64_t> args) noexcept {
    RELOCO_UNSAFE("only the typed add_function registers this trampoline, beside the address of a T it borrows") {
      return Fn(*static_cast<T *>(user), args);
    }
  }

  struct RELOCO_POINTER native_entry {
    native_fn fn{};
    reloco::value_ptr<void> user;
  };

  static bool is_name_char(char c, bool first) noexcept {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (!first && c >= '0' && c <= '9');
  }
  static bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

  // Static: the map is a field of this context, so only the allocator (a copy) comes beside it.
  template <typename Map>
  [[nodiscard]] static reloco::result<void> assign(reloco::allocator_ref alloc RELOCO_LIFETIME_CAPTURE_BY(map),
                                                   Map &map, reloco::string_view name,
                                                   reloco::string_view value) noexcept {
    if (auto existing = map.try_at(name)) {
      reloco::string &slot = *existing;
      return slot.try_assign(value);
    }
    auto k = reloco::string::try_allocate(alloc, name);
    if (!k)
      return reloco::unexpected(k.error());
    auto v = reloco::string::try_allocate(alloc, value);
    if (!v)
      return reloco::unexpected(v.error());
    auto ins = map.try_insert(std::move(*k), std::move(*v));
    if (!ins)
      return reloco::unexpected(ins.error());
    return {};
  }

  [[nodiscard]] reloco::result<reloco::string_view>
  positional(reloco::string_view digits) const noexcept RELOCO_LIFETIMEBOUND {
    std::size_t n = 0;
    for (std::size_t i = 0; i < digits.size(); ++i) {
      if (!is_digit(digits[i]) || n > 100000)
        return reloco::unexpected(reloco::error::not_found);
      n = n * 10 + static_cast<std::size_t>(digits[i] - '0');
    }
    if (n >= current().args_.size())
      return reloco::unexpected(reloco::error::not_found);
    return current().args_[n].view();
  }

  [[nodiscard]] static reloco::result<void> append_number(std::uint64_t v, reloco::sso_string &out) noexcept {
    reloco::array<char, 20> digits = {};
    std::size_t d = digits.size();
    do {
      digits[--d] = static_cast<char>('0' + v % 10);
      v /= 10;
    } while (v != 0);
    const auto all_digits = digits.as_span();
    const auto sub_digits = all_digits.subspan(d);
    RELOCO_ASSERT(!sub_digits.empty(), "Digits are empty");
    return out.try_append(reloco::string_view(sub_digits.data(), sub_digits.size()));
  }

  [[nodiscard]] reloco::result<void> append_value(reloco::string_view name, char quote,
                                                  reloco::sso_string &out) const noexcept {
    auto v = get(name);
    if (!v || v->empty()) // an empty value outside quotes must still be one (empty) word
      return quote == 0 && v ? out.try_append("\"\"") : reloco::result<void>{};
    // The runs between characters that need a backslash go in whole.
    reloco::string_view rest = *v;
    for (;;) {
      const std::size_t at = rest.find_first_of(" \t\"'\\#");
      if (const auto r = out.try_append(rest.substr(0, at)); !r)
        return r;
      if (at == reloco::string_view::npos)
        return {};
      if (const auto r = out.try_push_back('\\'); !r)
        return r;
      if (const auto r = out.try_push_back(rest[at]); !r)
        return r;
      rest = rest.substr(at + 1);
    }
  }

  // `text` starts with '$'. Appends the substitution and sets `used` to the characters consumed, or leaves
  // `used` 0 when the '$' is literal.
  [[nodiscard]] reloco::result<void> expand_dollar(reloco::string_view text, char quote, reloco::sso_string &out,
                                                   std::size_t &used) const noexcept {
    if (text.starts_with("$((")) {
      // The expression ends at the "))" that closes the opening "((".
      std::size_t e = 3;
      int depth = 0;
      while (e < text.size() && !(text[e] == ')' && depth == 0)) {
        depth += text[e] == '(' ? 1 : text[e] == ')' ? -1 : 0;
        ++e;
      }
      if (e + 1 >= text.size() || text[e + 1] != ')')
        return reloco::unexpected(reloco::error::invalid_argument);
      auto value = evaluate(text.substr(3, e - 3));
      if (!value)
        return reloco::unexpected(value.error());
      used = e + 2;
      return append_number(*value, out);
    }
    std::size_t b = 1;
    const bool braced = b < text.size() && text[b] == '{';
    if (braced)
      ++b;
    if (!braced && b < text.size() && text[b] == '#') {
      used = b + 1;
      return append_number(positional_count(), out);
    }
    std::size_t e = b;
    if (e < text.size() && is_digit(text[e])) {
      ++e; // "$1" is one digit; "${10}" takes them all
      while (braced && e < text.size() && is_digit(text[e]))
        ++e;
    } else {
      while (e < text.size() && is_name_char(text[e], e == b))
        ++e;
    }
    const bool closed = braced && e < text.size() && text[e] == '}';
    if (e == b || (braced && !closed))
      return {};
    used = closed ? e + 1 : e;
    return append_value(text.substr(b, e - b), quote, out);
  }

  reloco::allocator_ref alloc_;
  reloco::flat_map<reloco::string, native_entry, variable_less> natives_;
  string_map functions_;
  // The innermost scope: global_ or an entered scope, which resets it as it leaves.
  [[nodiscard]] const scope &current() const noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("current_ is global_ or an entered scope, which leaves (resetting it) before it dies") {
      return *current_;
    }
  }
  [[nodiscard]] scope &current() noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("current_ is global_ or an entered scope, which leaves (resetting it) before it dies") {
      return *current_;
    }
  }

  scope global_;
  reloco::value_ptr<scope> current_;
};

} // namespace structo::bootldr
