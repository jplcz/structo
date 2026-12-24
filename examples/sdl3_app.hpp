// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file sdl3_app.hpp
 * @brief Safe owner types over the SDL3 calls the SDL demos share, as Rust's `sdl3` crate gives them: the library
 * context, a window, its renderer, a streaming texture and events read into a plain struct. Each SDL call is one
 * unsafe block here; the demos stay safe code. A window borrows the context, a renderer its window, a texture its
 * renderer, so each goes before what it was made from, the order SDL needs.
 */

#include <SDL3/SDL.h>

#include <microfmt/microfmt.hpp>
#include <microfmt/sinks/stdio.hpp>
#include <reloco/array.hpp>
#include <reloco/c_file.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <utility>

namespace sdl3 {

/** @brief Prints "@p what: <SDL's last error>" to stderr. */
inline void report(reloco::string_view what) noexcept {
  RELOCO_UNSAFE("SDL_GetError returns a NUL-terminated string that lasts until the next SDL call, after this one") {
    microfmt::println(reloco::c_file::err(), "{}: {}", what, reloco::string_view(SDL_GetError()));
  }
}

/** @brief Milliseconds since SDL started. */
[[nodiscard]] inline std::uint64_t ticks_ms() noexcept { return SDL_GetTicks(); }
/** @brief Nanoseconds since SDL started. */
[[nodiscard]] inline std::uint64_t ticks_ns() noexcept { return SDL_GetTicksNS(); }
/** @brief Sleeps for @p ms milliseconds. */
inline void delay_ms(std::uint32_t ms) noexcept { SDL_Delay(ms); }

/** @brief The initialized library (Rust's `sdl3::Sdl`): SDL_Quit runs as it goes, after everything made from it. */
class context {
public:
  [[nodiscard]] static reloco::result<context> init(SDL_InitFlags flags) noexcept {
    if (!SDL_Init(flags)) {
      report("SDL_Init failed");
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    return context();
  }

  context(context &&other) noexcept : live_(std::exchange(other.live_, false)) {}
  context &operator=(context &&) = delete;
  context(const context &) = delete;
  context &operator=(const context &) = delete;
  ~context() {
    if (live_)
      SDL_Quit();
  }

private:
  context() noexcept = default;

  bool live_ = true;
};

/** @brief A window (Rust's `sdl3::video::Window`). */
class RELOCO_OWNER window {
public:
  /** @brief A @p width x @p height window titled @p title, a literal. */
  template <std::size_t N>
  [[nodiscard]] static reloco::result<window> create(const context &sdl RELOCO_LIFETIMEBOUND, const char (&title)[N],
                                                     std::size_t width, std::size_t height) noexcept {
    SDL_Window *w = nullptr;
    RELOCO_UNSAFE("title is a NUL-terminated literal SDL copies") {
      w = SDL_CreateWindow(title, static_cast<int>(width), static_cast<int>(height), 0);
    }
    if (w == nullptr) {
      report("SDL_CreateWindow failed");
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    RELOCO_UNSAFE("w is the window just made, which nothing else owns") { return window(sdl, w); }
  }

  window(window &&other) noexcept : sdl_(other.sdl_), w_(std::exchange(other.w_, nullptr)) {}
  window &operator=(window &&) = delete;
  window(const window &) = delete;
  window &operator=(const window &) = delete;
  ~window() {
    RELOCO_UNSAFE("w_ is the window this object made, or null once moved from") {
      if (w_ != nullptr)
        SDL_DestroyWindow(w_);
    }
  }

  /** @brief Sets the title to @p title; a longer one than 255 bytes is cut. */
  void set_title(reloco::string_view title) const noexcept {
    reloco::array<char, 256> text{};
    const std::size_t n = title.size() < text.size() - 1 ? title.size() : text.size() - 1;
    (void)reloco::span<char>(text).first(n).copy_from(reloco::span<const char>(title).first(n));
    RELOCO_UNSAFE("w_ is this object's window; text is NUL-terminated (zeroed past n), and SDL copies it") {
      (void)SDL_SetWindowTitle(w_, text.data());
    }
  }

  /** @brief Flashes the window briefly, to draw attention (a terminal bell). */
  void flash() const noexcept {
    RELOCO_UNSAFE("w_ is this object's window") { (void)SDL_FlashWindow(w_, SDL_FLASH_BRIEFLY); }
  }

private:
  friend class renderer;

  RELOCO_UNSAFE("adopts w: a window nothing else destroys")
  window(const context &sdl RELOCO_LIFETIMEBOUND, SDL_Window *w) noexcept : sdl_(sdl), w_(w) {}

  const context &sdl_; // made from it: it goes first
  SDL_Window *w_;
};

class texture;

/** @brief A window's renderer (Rust's `sdl3::render::Canvas`). */
class RELOCO_OWNER renderer {
public:
  [[nodiscard]] static reloco::result<renderer> create(const window &win RELOCO_LIFETIMEBOUND) noexcept {
    SDL_Renderer *r = nullptr;
    RELOCO_UNSAFE("win.w_ is a live window; a null name picks the default driver") {
      r = SDL_CreateRenderer(win.w_, nullptr);
    }
    if (r == nullptr) {
      report("SDL_CreateRenderer failed");
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    RELOCO_UNSAFE("r is the renderer just made, which nothing else owns") { return renderer(win, r); }
  }

  renderer(renderer &&other) noexcept : win_(other.win_), r_(std::exchange(other.r_, nullptr)) {}
  renderer &operator=(renderer &&) = delete;
  renderer(const renderer &) = delete;
  renderer &operator=(const renderer &) = delete;
  ~renderer() {
    RELOCO_UNSAFE("r_ is the renderer this object made, or null once moved from") {
      if (r_ != nullptr)
        SDL_DestroyRenderer(r_);
    }
  }

  void clear() const noexcept {
    RELOCO_UNSAFE("r_ is this object's renderer") { (void)SDL_RenderClear(r_); }
  }
  /** @brief Draws all of @p t over the whole target. */
  inline void copy(const texture &t) const noexcept;
  void present() const noexcept {
    RELOCO_UNSAFE("r_ is this object's renderer") { (void)SDL_RenderPresent(r_); }
  }

private:
  friend class texture;

  RELOCO_UNSAFE("adopts r: a renderer of win nothing else destroys")
  renderer(const window &win RELOCO_LIFETIMEBOUND, SDL_Renderer *r) noexcept : win_(win), r_(r) {}

  const window &win_; // made from it: it goes first
  SDL_Renderer *r_;
};

/** @brief A streaming RGBA32 texture of a renderer (Rust's `sdl3::render::Texture`). */
class RELOCO_OWNER texture {
public:
  [[nodiscard]] static reloco::result<texture> create_streaming_rgba32(const renderer &ren RELOCO_LIFETIMEBOUND,
                                                                       std::size_t width, std::size_t height) noexcept {
    SDL_Texture *t = nullptr;
    RELOCO_UNSAFE("ren.r_ is a live renderer") {
      t = SDL_CreateTexture(ren.r_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, static_cast<int>(width),
                            static_cast<int>(height));
    }
    if (t == nullptr) {
      report("SDL_CreateTexture failed");
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    RELOCO_UNSAFE("t is the texture just made, which nothing else owns") { return texture(ren, t, height); }
  }

  texture(texture &&other) noexcept : ren_(other.ren_), t_(std::exchange(other.t_, nullptr)), height_(other.height_) {}
  texture &operator=(texture &&) = delete;
  texture(const texture &) = delete;
  texture &operator=(const texture &) = delete;
  ~texture() {
    RELOCO_UNSAFE("t_ is the texture this object made, or null once moved from") {
      if (t_ != nullptr)
        SDL_DestroyTexture(t_);
    }
  }

  /** @brief Uploads the whole texture from @p pixels, rows @p pitch bytes apart; `invalid_argument` if they are
   * fewer than `pitch * height` bytes. */
  [[nodiscard]] reloco::result<void> update(reloco::span<const std::byte> pixels, std::size_t pitch) const noexcept {
    if (pitch == 0 || pixels.size() / pitch < height_)
      return reloco::unexpected(reloco::error::invalid_argument);
    bool ok = false;
    RELOCO_UNSAFE("SDL reads height rows of pitch bytes, which pixels holds (checked above), during the call") {
      ok = SDL_UpdateTexture(t_, nullptr, pixels.data(), static_cast<int>(pitch));
    }
    if (!ok)
      return reloco::unexpected(reloco::error::invalid_state);
    return {};
  }

private:
  friend class renderer;

  RELOCO_UNSAFE("adopts t: a texture of ren nothing else destroys")
  texture(const renderer &ren RELOCO_LIFETIMEBOUND, SDL_Texture *t, std::size_t height) noexcept
      : ren_(ren), t_(t), height_(height) {}

  const renderer &ren_; // made from it: it goes first
  SDL_Texture *t_;
  std::size_t height_;
};

inline void renderer::copy(const texture &t) const noexcept {
  RELOCO_UNSAFE("r_ and t.t_ are live; null rectangles mean the whole texture and target") {
    (void)SDL_RenderTexture(r_, t.t_, nullptr, nullptr);
  }
}

/** @brief What happened (Rust's `sdl3::event::Event`, the kinds the demos handle). */
enum class event_kind : std::uint8_t {
  quit,
  key_down,
  key_up,
  mouse_motion,
  mouse_button_down,
  mouse_button_up,
  mouse_wheel,
  user, ///< one of the program's own, registered with register_event()
  other,
};

/** @brief One event, read out of SDL's union by its type: only the fields of its kind are set. */
struct event {
  event_kind kind = event_kind::other;
  std::uint32_t type = 0;   ///< SDL's own type, for `user` events
  SDL_Keycode key = 0;      ///< key_down, key_up
  SDL_Scancode scancode{};  ///< key_down, key_up
  bool repeat = false;      ///< key_down
  std::uint8_t button = 0;  ///< mouse_button_down, mouse_button_up
  float x = 0.0f, y = 0.0f; ///< the mouse: motion, buttons and the wheel
  float wheel_y = 0.0f;     ///< mouse_wheel

  /** @brief True for a quit request or the Escape key, how every demo ends. */
  [[nodiscard]] bool quits() const noexcept {
    return kind == event_kind::quit || (kind == event_kind::key_down && key == SDLK_ESCAPE);
  }
};

namespace detail {
inline event read_event(const SDL_Event &ev, std::uint32_t user_type) noexcept {
  event e;
  RELOCO_UNSAFE("each union member is read only for the event types SDL fills it for") {
    e.type = ev.type;
    switch (ev.type) {
    case SDL_EVENT_QUIT:
      e.kind = event_kind::quit;
      break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
      e.kind = ev.type == SDL_EVENT_KEY_DOWN ? event_kind::key_down : event_kind::key_up;
      e.key = ev.key.key;
      e.scancode = ev.key.scancode;
      e.repeat = ev.key.repeat;
      break;
    case SDL_EVENT_MOUSE_MOTION:
      e.kind = event_kind::mouse_motion;
      e.x = ev.motion.x;
      e.y = ev.motion.y;
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      e.kind = ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? event_kind::mouse_button_down : event_kind::mouse_button_up;
      e.button = ev.button.button;
      e.x = ev.button.x;
      e.y = ev.button.y;
      break;
    case SDL_EVENT_MOUSE_WHEEL:
      e.kind = event_kind::mouse_wheel;
      e.wheel_y = ev.wheel.y;
      e.x = ev.wheel.mouse_x;
      e.y = ev.wheel.mouse_y;
      break;
    default:
      e.kind = user_type != 0 && ev.type == user_type ? event_kind::user : event_kind::other;
      break;
    }
  }
  return e;
}
} // namespace detail

/** @brief The next event waiting, if any; @p user_type (from register_event()) reads as `event_kind::user`. */
[[nodiscard]] inline reloco::optional<event> poll_event(std::uint32_t user_type = 0) noexcept {
  SDL_Event ev{};
  bool got = false;
  RELOCO_UNSAFE("SDL_PollEvent writes the one local event") { got = SDL_PollEvent(&ev); }
  if (!got)
    return reloco::nullopt;
  return detail::read_event(ev, user_type);
}

/** @brief The next event, waiting up to @p timeout_ms for one. */
[[nodiscard]] inline reloco::optional<event> wait_event(std::int32_t timeout_ms, std::uint32_t user_type = 0) noexcept {
  SDL_Event ev{};
  bool got = false;
  RELOCO_UNSAFE("SDL_WaitEventTimeout writes the one local event") { got = SDL_WaitEventTimeout(&ev, timeout_ms); }
  if (!got)
    return reloco::nullopt;
  return detail::read_event(ev, user_type);
}

/** @brief A new event type of the program's own; 0 if SDL has none left. */
[[nodiscard]] inline std::uint32_t register_event() noexcept { return SDL_RegisterEvents(1); }

/** @brief Queues an event of @p type (from register_event()); safe from any thread, as SDL_PushEvent is. */
inline bool push_event(std::uint32_t type) noexcept {
  SDL_Event ev{};
  ev.type = type;
  RELOCO_UNSAFE("SDL_PushEvent copies the one local event") { return SDL_PushEvent(&ev); }
}

/** @brief Uploads the pixels of @p fb (a `structo::hw::framebuffer`) into @p tex and shows them through @p ren:
 * one frame. */
template <typename Framebuffer>
inline void show(const renderer &ren, const texture &tex, const Framebuffer &fb) noexcept {
  RELOCO_UNSAFE("SDL copies the pixels during the call, and nothing draws into the framebuffer until it returns") {
    (void)tex.update(fb.raw(), fb.stride_bytes());
  }
  ren.clear();
  ren.copy(tex);
  ren.present();
}

} // namespace sdl3
