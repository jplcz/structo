// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file nvme.hpp
 * @brief `structo::hw::nvme_controller<Env>` and `nvme_namespace<Env>`: an NVM Express driver small enough for a boot
 * loader, and a `block_device_traits` backend for each namespace.
 *
 * One admin and one I/O queue, one command at a time: `try_read_blocks` returns when the data is there. Transfers of
 * any size are split to what the controller takes and bounce through one DMA buffer, so the caller's memory need not
 * be DMA-capable. All memory comes from one `dma_region` of `dma_bytes()`.
 *
 * ### Env
 * @code
 * struct my_env {
 *   std::uint64_t now_ms() const noexcept; // any monotonic millisecond clock
 *   // Between memory the controller also uses and its registers, both ways (Arm: dsb sy; x86: mfence).
 *   void barrier() const noexcept;
 *   void relax() const noexcept; // while polling: a pause, or wait for the controller's interrupt
 * };
 * @endcode
 *
 * @code
 * structo::hw::nvme_controller<my_env> nvme(bar0, dma, env); // BAR 0, bus mastering on
 * RELOCO_RETURN_IF_ERROR(nvme.start());
 * auto disk = nvme.open_namespace(1);
 * structo::hw::block_device_ref ref(*disk);
 * @endcode
 *
 * The controller and all its namespaces share one queue and buffer without a lock: use them from one thread at a time.
 *
 * After `error::timed_out`, or a controller that reports a fatal error, every call fails with
 * `error::not_initialized` until `start()` resets the controller.
 */

#include "block_device_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/dma_region.hpp>
#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

/** @brief NVMe registers, opcodes and status (NVM Express base specification). */
namespace nvme {
inline constexpr std::uint64_t cap = 0x00;
inline constexpr std::uint64_t vs = 0x08;
inline constexpr std::uint64_t cc = 0x14;
inline constexpr std::uint64_t csts = 0x1C;
inline constexpr std::uint64_t aqa = 0x24;
inline constexpr std::uint64_t asq = 0x28;
inline constexpr std::uint64_t acq = 0x30;
inline constexpr std::uint64_t doorbells = 0x1000;

inline constexpr std::uint32_t csts_ready = 1u << 0;
inline constexpr std::uint32_t csts_fatal = 1u << 1;
inline constexpr std::uint32_t csts_shutdown_mask = 3u << 2;
inline constexpr std::uint32_t csts_shutdown_done = 2u << 2;
inline constexpr std::uint32_t cc_enable = 1u << 0;
inline constexpr std::uint32_t cc_shutdown_normal = 1u << 14;

inline constexpr std::uint8_t admin_create_sq = 0x01;
inline constexpr std::uint8_t admin_create_cq = 0x05;
inline constexpr std::uint8_t admin_identify = 0x06;
inline constexpr std::uint8_t io_flush = 0x00;
inline constexpr std::uint8_t io_write = 0x01;
inline constexpr std::uint8_t io_read = 0x02;

inline constexpr std::uint32_t identify_namespace = 0;
inline constexpr std::uint32_t identify_controller = 1;
inline constexpr std::uint32_t identify_active_namespaces = 2;

/** @brief A submission queue entry, as the words software fills in. */
struct command {
  std::uint8_t opcode = 0;
  std::uint32_t namespace_id = 0;
  std::uint64_t prp1 = 0;
  std::uint64_t prp2 = 0;
  reloco::array<std::uint32_t, 6> dw10{}; ///< Command dwords 10 to 15.
};

/** @brief What the controller says about itself. */
struct controller_info {
  std::uint16_t vendor_id = 0;
  reloco::array<char, 20> serial{}; ///< Padded with spaces, not terminated.
  reloco::array<char, 40> model{};  ///< Padded with spaces, not terminated.
  std::uint32_t namespaces = 0;     ///< The highest namespace ID.
  bool write_cache = false;         ///< Has a volatile write cache, so writes need a flush to be durable.
};
} // namespace nvme

struct nvme_options {
  std::uint32_t command_timeout_ms = 30'000;
  /// Interrupt vector for I/O completions, or -1 to poll; `Env::relax()` can then wait for it. The admin queue always
  /// uses vector 0.
  int io_vector = -1;
};

template <typename Env, typename Space> class nvme_namespace;

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER nvme_controller {
public:
  static constexpr std::size_t page_size = 4096;
  static constexpr std::size_t queue_entries = 16;
  static constexpr std::size_t transfer_pages = 32;
  /** @brief The most one command moves; larger requests take several. */
  static constexpr std::size_t max_transfer = transfer_pages * page_size;

  /** @brief DMA memory needed, whatever its alignment: four queues, a PRP list and the bounce buffer. */
  [[nodiscard]] static constexpr std::size_t dma_bytes() noexcept { return (5 + transfer_pages + 1) * page_size; }

  /** @param regs BAR 0. @param dma At least `dma_bytes()`, the controller's until `stop()`. */
  nvme_controller(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, dma_region dma RELOCO_LIFETIMEBOUND,
                  const Env &env RELOCO_LIFETIMEBOUND, const nvme_options &opts = {}) noexcept
      : regs_(regs), dma_(dma), env_(env), opts_(opts) {}

  nvme_controller(const nvme_controller &) = delete;
  nvme_controller &operator=(const nvme_controller &) = delete;

  /**
   * @brief Resets the controller, creates the queues and identifies it. Also restarts one that failed.
   * `error::unsupported_operation` if it cannot use 4 KiB pages or the NVM command set, `error::timed_out` if it does
   * not get ready in the time it gives itself.
   */
  [[nodiscard]] reloco::result<void> start() noexcept {
    started_ = false;
    failed_.set(false);
    RELOCO_RETURN_IF_ERROR(carve());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t cap_low, get(nvme::cap));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t cap_high, get(nvme::cap + 4));
    if ((cap_low & 0xFFFF) + 1 < queue_entries || ((cap_high >> 16) & 0xF) != 0 || ((cap_high >> 5) & 1) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    doorbell_stride_ = std::uint32_t{4} << (cap_high & 0xF);
    const std::uint32_t ready_ms = ((cap_low >> 24) + 1) * 500;

    RELOCO_RETURN_IF_ERROR(put(nvme::cc, 0));
    RELOCO_RETURN_IF_ERROR(wait_status(nvme::csts_ready, 0, ready_ms, false));
    RELOCO_RETURN_IF_ERROR(
        put(nvme::aqa, static_cast<std::uint32_t>(((queue_entries - 1) << 16) | (queue_entries - 1))));
    RELOCO_RETURN_IF_ERROR(put64(nvme::asq, admin_.submissions.bus()));
    RELOCO_RETURN_IF_ERROR(put64(nvme::acq, admin_.completions.bus()));
    env_.barrier();
    // 64-byte submission and 16-byte completion entries, 4 KiB pages, round robin, NVM command set.
    RELOCO_RETURN_IF_ERROR(put(nvme::cc, (4u << 20) | (6u << 16) | nvme::cc_enable));
    RELOCO_RETURN_IF_ERROR(wait_status(nvme::csts_ready, nvme::csts_ready, ready_ms, true));

    RELOCO_RETURN_IF_ERROR(identify(nvme::identify_controller, 0));
    read_info();

    nvme::command make_cq;
    make_cq.opcode = nvme::admin_create_cq;
    make_cq.prp1 = io_.completions.bus();
    make_cq.dw10[0] = ((queue_entries - 1) << 16) | 1;
    make_cq.dw10[1] = 1u | (opts_.io_vector >= 0 ? (static_cast<std::uint32_t>(opts_.io_vector) << 16) | 2u : 0u);
    RELOCO_RETURN_IF_ERROR(execute(admin_, 0, make_cq));
    nvme::command make_sq;
    make_sq.opcode = nvme::admin_create_sq;
    make_sq.prp1 = io_.submissions.bus();
    make_sq.dw10[0] = ((queue_entries - 1) << 16) | 1;
    make_sq.dw10[1] = (1u << 16) | 1; // completes to queue 1
    RELOCO_RETURN_IF_ERROR(execute(admin_, 0, make_sq));
    started_ = true;
    return {};
  }

  /** @brief Shuts the controller down in order, so it saves its caches, and gives the DMA memory back. */
  [[nodiscard]] reloco::result<void> stop() noexcept {
    started_ = false;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(nvme::cc));
    RELOCO_RETURN_IF_ERROR(put(nvme::cc, (v & ~(3u << 14)) | nvme::cc_shutdown_normal));
    const auto down = wait_status(nvme::csts_shutdown_mask, nvme::csts_shutdown_done, opts_.command_timeout_ms, false);
    RELOCO_RETURN_IF_ERROR(put(nvme::cc, 0));
    RELOCO_RETURN_IF_ERROR(wait_status(nvme::csts_ready, 0, opts_.command_timeout_ms, false));
    return down;
  }

  /** @brief What the controller said about itself; valid after `start()`. */
  [[nodiscard]] const nvme::controller_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  [[nodiscard]] const nvme::controller_info &info() const && = delete;

  /**
   * @brief Opens namespace @p id (they usually start at 1; see `next_namespace()`). `error::not_found` if it is not
   * there, `error::unsupported_operation` if its blocks carry metadata or are larger than a page.
   */
  [[nodiscard]] reloco::result<nvme_namespace<Env, Space>>
  open_namespace(std::uint32_t id) const noexcept RELOCO_LIFETIMEBOUND;

  /** @brief The lowest active namespace ID above @p after, or `error::not_found`. Start with 0. */
  [[nodiscard]] reloco::result<std::uint32_t> next_namespace(std::uint32_t after) const noexcept {
    if (!usable())
      return reloco::unexpected(reloco::error::not_initialized);
    RELOCO_RETURN_IF_ERROR(identify(nvme::identify_active_namespaces, after));
    const std::uint32_t id = buffer_.load_le<std::uint32_t>(0);
    if (id == 0)
      return reloco::unexpected(reloco::error::not_found);
    return id;
  }

private:
  friend class nvme_namespace<Env, Space>;

  struct position {
    std::uint16_t tail = 0;
    std::uint16_t head = 0;
    std::uint16_t phase = 1;
  };
  struct RELOCO_POINTER queue {
    dma_region submissions{};
    dma_region completions{};
    reloco::cell<position> at{};
  };

  [[nodiscard]] reloco::result<void> carve() noexcept {
    dma_region left = dma_;
    admin_.at.set({});
    io_.at.set({});
    RELOCO_ASSIGN_OR_RETURN(admin_.submissions, left.take_front(page_size, page_size));
    RELOCO_ASSIGN_OR_RETURN(admin_.completions, left.take_front(page_size, page_size));
    RELOCO_ASSIGN_OR_RETURN(io_.submissions, left.take_front(page_size, page_size));
    RELOCO_ASSIGN_OR_RETURN(io_.completions, left.take_front(page_size, page_size));
    RELOCO_ASSIGN_OR_RETURN(prp_list_, left.take_front(page_size, page_size));
    RELOCO_ASSIGN_OR_RETURN(buffer_, left.take_front(max_transfer, page_size));
    // The buffer never moves, so its list of pages after the first is written once.
    for (std::size_t i = 1; i < transfer_pages; ++i)
      prp_list_.store_le((i - 1) * 8, std::uint64_t{buffer_.bus_at(i * page_size)});
    return {};
  }

  [[nodiscard]] bool usable() const noexcept { return started_ && !failed_.get(); }

  void read_info() noexcept {
    info_ = {};
    info_.vendor_id = buffer_.load_le<std::uint16_t>(0);
    for (std::size_t i = 0; i < info_.serial.size(); ++i)
      info_.serial[i] = static_cast<char>(buffer_.load<std::uint8_t>(4 + i));
    for (std::size_t i = 0; i < info_.model.size(); ++i)
      info_.model[i] = static_cast<char>(buffer_.load<std::uint8_t>(24 + i));
    const std::uint8_t mdts = buffer_.load<std::uint8_t>(77); // in powers of two of the smallest page, 0: no limit
    limit_ = mdts != 0 && mdts < 5 ? page_size << mdts : max_transfer;
    info_.namespaces = buffer_.load_le<std::uint32_t>(516);
    info_.write_cache = (buffer_.load<std::uint8_t>(525) & 1) != 0;
  }

  [[nodiscard]] reloco::result<void> identify(std::uint32_t what, std::uint32_t id) const noexcept {
    nvme::command c;
    c.opcode = nvme::admin_identify;
    c.namespace_id = id;
    c.prp1 = buffer_.bus();
    c.dw10[0] = what;
    return execute(admin_, 0, c);
  }

  /** Runs one command on @p q (number @p index) and waits for it. */
  [[nodiscard]] reloco::result<void> execute(const queue &q, std::uint32_t index,
                                             const nvme::command &c) const noexcept {
    const std::uint16_t id = next_id_.get();
    next_id_.set(static_cast<std::uint16_t>(id + 1));
    position now = q.at.get();
    const std::size_t at = std::size_t{now.tail} * 64;
    const dma_region &sq = q.submissions;
    const auto word = [&sq, at](std::size_t n, std::uint32_t v) { sq.store_le(at + n * 4, v); };
    word(0, c.opcode | (std::uint32_t{id} << 16));
    word(1, c.namespace_id);
    for (std::size_t n = 2; n < 6; ++n)
      word(n, 0); // No metadata.
    word(6, static_cast<std::uint32_t>(c.prp1));
    word(7, static_cast<std::uint32_t>(c.prp1 >> 32));
    word(8, static_cast<std::uint32_t>(c.prp2));
    word(9, static_cast<std::uint32_t>(c.prp2 >> 32));
    for (std::size_t n = 0; n < c.dw10.size(); ++n)
      word(10 + n, c.dw10[n]);
    now.tail = static_cast<std::uint16_t>((now.tail + 1) % queue_entries);
    q.at.set(now);
    env_.barrier();
    RELOCO_RETURN_IF_ERROR(put(nvme::doorbells + std::uint64_t{2 * index} * doorbell_stride_, now.tail));

    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const std::size_t entry = std::size_t{now.head} * 16;
      const std::uint32_t last = q.completions.template load_le<std::uint32_t>(entry + 12);
      if (((last >> 16) & 1) == now.phase) {
        now.head = static_cast<std::uint16_t>(now.head + 1);
        if (now.head == queue_entries) {
          now.head = 0;
          now.phase ^= 1;
        }
        q.at.set(now);
        RELOCO_RETURN_IF_ERROR(put(nvme::doorbells + std::uint64_t{2 * index + 1} * doorbell_stride_, now.head));
        // The data was written before the completion; do not read it before.
        env_.barrier();
        if ((last & 0xFFFF) != id)
          continue; // Left over from a command that timed out.
        return status_of(last >> 17);
      }
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t status, get(nvme::csts));
      if (status == 0xFFFF'FFFFu || (status & nvme::csts_fatal) != 0) {
        failed_.set(true);
        return reloco::unexpected(reloco::error::io_error);
      }
      if (env_.now_ms() - start > opts_.command_timeout_ms) {
        // The controller may still write to the buffer: only a reset takes that back.
        failed_.set(true);
        return reloco::unexpected(reloco::error::timed_out);
      }
      env_.relax();
    }
  }

  [[nodiscard]] static reloco::result<void> status_of(std::uint32_t status) noexcept {
    const std::uint32_t code = status & 0xFF, type = (status >> 8) & 7;
    if (code == 0 && type == 0)
      return {};
    if (type == 0) {
      switch (code) {
      case 0x0B: // Invalid namespace.
        return reloco::unexpected(reloco::error::not_found);
      case 0x20: // Namespace is write protected.
        return reloco::unexpected(reloco::error::permission_denied);
      case 0x80: // LBA out of range.
        return reloco::unexpected(reloco::error::out_of_range);
      case 0x82: // Namespace not ready.
        return reloco::unexpected(reloco::error::try_again);
      default:
        break;
      }
    }
    if (type == 1 && code == 0x82) // Attempted write to a read-only range.
      return reloco::unexpected(reloco::error::permission_denied);
    return reloco::unexpected(reloco::error::io_error);
  }

  /** Moves @p bytes (at most `limit_`) between the bounce buffer and @p lba on. */
  [[nodiscard]] reloco::result<void> transfer(std::uint8_t opcode, std::uint32_t id, std::uint64_t lba,
                                              std::uint32_t blocks, std::size_t bytes) const noexcept {
    if (!usable())
      return reloco::unexpected(reloco::error::not_initialized);
    nvme::command c;
    c.opcode = opcode;
    c.namespace_id = id;
    if (bytes != 0) {
      c.prp1 = buffer_.bus();
      c.prp2 = bytes <= page_size ? 0 : bytes <= 2 * page_size ? buffer_.bus_at(page_size) : prp_list_.bus();
      c.dw10[0] = static_cast<std::uint32_t>(lba);
      c.dw10[1] = static_cast<std::uint32_t>(lba >> 32);
      c.dw10[2] = blocks - 1;
    }
    return execute(io_, 1, c);
  }

  [[nodiscard]] reloco::result<void> wait_status(std::uint32_t mask, std::uint32_t want, std::uint32_t ms,
                                                 bool fail_on_fatal) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(nvme::csts));
      if (v == 0xFFFF'FFFFu || (fail_on_fatal && (v & nvme::csts_fatal) != 0))
        return reloco::unexpected(reloco::error::io_error);
      if ((v & mask) == want)
        return {};
      if (env_.now_ms() - start > ms)
        return reloco::unexpected(reloco::error::timed_out);
    }
  }

  // The registers are read in 32-bit halves: not every host takes 64-bit accesses.
  [[nodiscard]] reloco::result<std::uint32_t> get(std::uint64_t reg) const noexcept {
    return regs_.read(io_address<std::uint32_t, Space>{reg});
  }
  [[nodiscard]] reloco::result<void> put(std::uint64_t reg, std::uint32_t v) const noexcept {
    return regs_.write(io_address<std::uint32_t, Space>{reg}, v);
  }
  [[nodiscard]] reloco::result<void> put64(std::uint64_t reg, std::uint64_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(reg, static_cast<std::uint32_t>(v)));
    return put(reg + 4, static_cast<std::uint32_t>(v >> 32));
  }

  io_space_ref<Space> regs_;
  dma_region dma_;
  const Env &env_;
  nvme_options opts_;
  queue admin_{};
  queue io_{};
  dma_region prp_list_{};
  dma_region buffer_{};
  reloco::cell<std::uint16_t> next_id_{0};
  std::uint32_t doorbell_stride_ = 4;
  std::size_t limit_ = max_transfer;
  nvme::controller_info info_{};
  bool started_ = false;
  reloco::cell<bool> failed_{false};
};

/** @brief One namespace of an `nvme_controller`: a disk, usable through `block_device_ref`. */
template <typename Env, typename Space = device_io_space> class RELOCO_POINTER nvme_namespace {
public:
  using controller = nvme_controller<Env, Space>;

  [[nodiscard]] std::uint32_t id() const noexcept { return id_; }
  [[nodiscard]] std::size_t block_size() const noexcept { return std::size_t{1} << block_shift_; }
  [[nodiscard]] std::uint64_t block_count() const noexcept { return blocks_; }
  [[nodiscard]] bool is_read_only() const noexcept { return read_only_; }

  [[nodiscard]] reloco::result<void> try_read_blocks(std::uint64_t lba, reloco::span<std::byte> dst) const noexcept {
    const std::size_t step = drive_.limit_ & ~(block_size() - 1);
    for (std::size_t done = 0; done < dst.size();) {
      const std::size_t n = dst.size() - done < step ? dst.size() - done : step;
      RELOCO_RETURN_IF_ERROR(drive_.transfer(nvme::io_read, id_, lba + (done >> block_shift_),
                                             static_cast<std::uint32_t>(n >> block_shift_), n));
      dst.subspan(done, n).copy_from(reloco::span<const std::byte>(drive_.buffer_.bytes(0, n).as_bytes()));
      done += n;
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> try_write_blocks(std::uint64_t lba,
                                                      reloco::span<const std::byte> src) const noexcept {
    const std::size_t step = drive_.limit_ & ~(block_size() - 1);
    for (std::size_t done = 0; done < src.size();) {
      const std::size_t n = src.size() - done < step ? src.size() - done : step;
      drive_.buffer_.bytes(0, n).as_writable_bytes().copy_from(src.subspan(done, n));
      RELOCO_RETURN_IF_ERROR(drive_.transfer(nvme::io_write, id_, lba + (done >> block_shift_),
                                             static_cast<std::uint32_t>(n >> block_shift_), n));
      done += n;
    }
    return {};
  }
  /** @brief Makes every completed write durable. */
  [[nodiscard]] reloco::result<void> try_flush() const noexcept {
    return drive_.info_.write_cache ? drive_.transfer(nvme::io_flush, id_, 0, 0, 0) : reloco::result<void>{};
  }

private:
  friend controller;

  nvme_namespace(const controller &drive RELOCO_LIFETIMEBOUND, std::uint32_t id, unsigned block_shift,
                 std::uint64_t blocks, bool read_only) noexcept
      : drive_(drive), id_(id), block_shift_(block_shift), blocks_(blocks), read_only_(read_only) {}

  const controller &drive_;
  std::uint32_t id_;
  unsigned block_shift_;
  std::uint64_t blocks_;
  bool read_only_;
};

template <typename Env, typename Space>
reloco::result<nvme_namespace<Env, Space>>
nvme_controller<Env, Space>::open_namespace(std::uint32_t id) const noexcept {
  if (!usable())
    return reloco::unexpected(reloco::error::not_initialized);
  if (id == 0 || id > info_.namespaces)
    return reloco::unexpected(reloco::error::not_found);
  RELOCO_RETURN_IF_ERROR(identify(nvme::identify_namespace, id));
  const std::uint64_t blocks = buffer_.load_le<std::uint64_t>(0);
  if (blocks == 0)
    return reloco::unexpected(reloco::error::not_found); // Inactive.
  const std::uint8_t flbas = buffer_.load<std::uint8_t>(26);
  const std::size_t format = (flbas & 0xF) | ((flbas >> 1) & 0x30);
  const std::uint32_t lbaf = buffer_.load_le<std::uint32_t>(128 + format * 4);
  const unsigned shift = (lbaf >> 16) & 0xFF;
  if ((lbaf & 0xFFFF) != 0 || shift < 9 || shift > 12)
    return reloco::unexpected(reloco::error::unsupported_operation);
  const bool read_only = (buffer_.load<std::uint8_t>(99) & 1) != 0;
  return nvme_namespace<Env, Space>(*this, id, shift, blocks, read_only);
}

template <typename Env, typename Space> struct block_device_traits<nvme_namespace<Env, Space>> {
  using backend = nvme_namespace<Env, Space>;
  static std::size_t block_size(backend &b) noexcept { return b.block_size(); }
  static std::uint64_t block_count(backend &b) noexcept { return b.block_count(); }
  static bool is_read_only(backend &b) noexcept { return b.is_read_only(); }
  static reloco::result<void> try_read_blocks(backend &b, std::uint64_t lba, reloco::span<std::byte> dst) noexcept {
    return b.try_read_blocks(lba, dst);
  }
  static reloco::result<void> try_write_blocks(backend &b, std::uint64_t lba,
                                               reloco::span<const std::byte> src) noexcept {
    return b.try_write_blocks(lba, src);
  }
  static reloco::result<void> try_flush(backend &b) noexcept { return b.try_flush(); }
};

} // namespace structo::hw
