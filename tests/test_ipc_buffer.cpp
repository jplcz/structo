#if !defined(_MSC_VER)
#include "test_cell.hpp"
#include <cerrno>
#include <cstring>
#include <gtest/gtest.h>
#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <structo/reloco_ipc_ring.hpp>

namespace {

// =========================================================================
// TEST HELPERS
// =========================================================================

void format_shared_page(void *memory, uint32_t capacity_bytes) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    auto *page = static_cast<reloco_ipc_spsc_page *>(memory);
    page->magic = RELOCO_IPC_MAGIC;
    page->version = RELOCO_IPC_VERSION;
    page->flags = 0;
    page->untrusted_capacity = capacity_bytes;
    page->write_idx = 0;
    page->read_idx = 0;
  }
}

struct SharedMemorySim {
  alignas(RELOCO_IPC_CACHE_LINE) reloco::array<uint8_t, 4096> memory{};
  void *data() RELOCO_LIFETIMEBOUND { return memory.data(); }
  reloco_ipc_spsc_page *get_page() RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("format_shared_page() made the page at the start of the memory") {
      return std::launder(static_cast<reloco_ipc_spsc_page *>(data()));
    }
  }
};

} // namespace

// =========================================================================
// TEST CASES
// =========================================================================

TEST(IpcRingBufferCppTest, FallibleMountValidation) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 1024);

    // 1. Success case
    auto halves = reloco::ipc_split(sim->memory, 1024);
    EXPECT_TRUE(halves.has_value());

    // 2. Graceful Failure: Expected capacity does not match
    auto bad_cap_res = reloco::ipc_producer::create(sim->memory, 2048);
    EXPECT_FALSE(bad_cap_res.has_value());

    // 3. Graceful Failure: Flags field was tampered with
    auto *page = static_cast<reloco_ipc_spsc_page *>(sim->data());
    page->flags = 1; // Tamper with ABI flags

    auto tampered_res = reloco::ipc_consumer::create(sim->memory, 1024);
    EXPECT_FALSE(tampered_res.has_value());
  }
}

TEST(IpcRingBufferCppTest, BasicByteStreamWriteAndRead) {
  const test_cell<SharedMemorySim> sim{};
  format_shared_page(sim->data(), 32);
  auto [p, c] = reloco::ipc_split(sim->memory, 32).value();

  reloco::array<uint8_t, 4> in_data = {0xDE, 0xAD, 0xBE, 0xEF};

  // Write 4 bytes
  EXPECT_EQ(4, p.try_write(reloco::span<const uint8_t>(in_data.data(), in_data.size())).value());

  reloco::array<uint8_t, 6> out_data = {0};

  // try_read is strictly all-or-nothing: requesting 6 bytes when only 4
  // are available is a benign "not enough data yet" (Ok(0)), not a
  // partial read.
  EXPECT_EQ(0, c.try_read(reloco::span<uint8_t>(out_data.data(), out_data.size())).value());

  // Requesting exactly the 4 available bytes succeeds in full.
  EXPECT_EQ(4, c.try_read(reloco::span<uint8_t>(out_data.data(), 4)).value());

  EXPECT_EQ(0xDE, out_data[0]);
  EXPECT_EQ(0xAD, out_data[1]);
  EXPECT_EQ(0xBE, out_data[2]);
  EXPECT_EQ(0xEF, out_data[3]);
  EXPECT_EQ(0x00, out_data[4]); // Untouched
}

TEST(IpcRingBufferCppTest, ZeroCopyTransactions_Linear) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 16);
    auto [p, c] = reloco::ipc_split(sim->memory, 16).value();

    // ---- PRODUCER ----
    {
      auto tx_res = p.begin_write(5);
      ASSERT_TRUE(tx_res.has_value());
      auto tx = std::move(tx_res).value();
      ASSERT_TRUE(static_cast<bool>(tx));

      EXPECT_EQ(16, tx.chunk1().size()); // 16 contiguous bytes available
      EXPECT_EQ(0, tx.chunk2().size());

      // Write a 5-byte sequence
      reloco::array<uint8_t, 5> seq = {'H', 'E', 'L', 'L', 'O'};

      auto chunk1 = tx.chunk1();
      std::memcpy(chunk1.data(), seq.data(), 5);

      std::move(tx).commit(5);
    }

    // ---- CONSUMER ----
    {
      auto tx_res = c.begin_read(3);
      ASSERT_TRUE(tx_res.has_value());
      auto tx = std::move(tx_res).value();
      ASSERT_TRUE(static_cast<bool>(tx));
      auto chunk1 = tx.chunk1();

      EXPECT_EQ(5, chunk1.size());

      EXPECT_EQ('H', chunk1[0]);
      EXPECT_EQ('E', chunk1[1]);

      std::move(tx).consume(2); // Consume only 'H' and 'E'
    }
  }
}

TEST(IpcRingBufferCppTest, ZeroCopyTransactions_WrapAroundSplit) {
  const test_cell<SharedMemorySim> sim{};
  format_shared_page(sim->data(), 8); // Tiny 8-byte capacity to force wrap
  auto [p, c] = reloco::ipc_split(sim->memory, 8).value();

  // Step 1: Advance indices near the end. write_idx = 6, read_idx = 6.
  reloco::array<uint8_t, 6> dummy = {0};
  std::ignore = p.try_write(reloco::span<const uint8_t>(dummy));
  std::ignore = c.try_read(reloco::span<uint8_t>(dummy));

  // Step 2: The producer requests 4 bytes.
  // Physical index is 6, capacity is 8. It must split (2 bytes at end, 2 at start).
  {
    auto tx_res = p.begin_write(4);
    ASSERT_TRUE(tx_res.has_value());
    auto tx = std::move(tx_res).value();
    ASSERT_TRUE(static_cast<bool>(tx));

    auto chunk1 = tx.chunk1();
    auto chunk2 = tx.chunk2();

    ASSERT_EQ(2, chunk1.size());
    ASSERT_EQ(6, chunk2.size()); // 6 bytes remaining at the wrap

    chunk1[0] = 0x11;
    chunk1[1] = 0x22;
    chunk2[0] = 0x33;
    chunk2[1] = 0x44;

    std::move(tx).commit(4);
  }

  // Step 3: The consumer reads the 4 bytes.
  {
    auto tx_res = c.begin_read(4);
    ASSERT_TRUE(tx_res.has_value());
    auto tx = std::move(tx_res).value();
    ASSERT_TRUE(static_cast<bool>(tx));

    auto chunk1 = tx.chunk1();
    auto chunk2 = tx.chunk2();

    ASSERT_EQ(2, chunk1.size());
    ASSERT_EQ(2, chunk2.size()); // Only 2 bytes available in chunk2

    EXPECT_EQ(0x11, chunk1[0]);
    EXPECT_EQ(0x22, chunk1[1]);
    EXPECT_EQ(0x33, chunk2[0]);
    EXPECT_EQ(0x44, chunk2[1]);

    std::move(tx).consume(4);
  }
}

TEST(IpcRingBufferCppTest, TransactionMoveSemantics) {
  const test_cell<SharedMemorySim> sim{};
  format_shared_page(sim->data(), 8);
  auto p = reloco::ipc_producer::create(sim->memory, 8).value();

  auto tx1_res = p.begin_write(2);
  ASSERT_TRUE(tx1_res.has_value());
  auto tx1 = std::move(tx1_res).value();
  ASSERT_TRUE(static_cast<bool>(tx1));

  auto tx2 = std::move(tx1);

  ASSERT_TRUE(static_cast<bool>(tx2)); // Takes ownership

  auto chunk1 = tx2.chunk1();

  chunk1[0] = 0xFF;
  std::move(tx2).commit(1);
}

TEST(IpcRingBufferCApiTest, ValidationAndMounting) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 1024);
    auto *page = sim->get_page();

    // 1. Success case
    EXPECT_EQ(0, reloco_ipc_validate_mount(page, 1024));

    // 2. Capacity Mismatch
    EXPECT_NE(0, reloco_ipc_validate_mount(page, 512));

    // 3. Tampered Magic
    page->magic = 0xDEADBEEF;
    EXPECT_NE(0, reloco_ipc_validate_mount(page, 1024));
    page->magic = RELOCO_IPC_MAGIC; // Restore

    // 4. Invalid Capacity (Not power of 2)
    page->untrusted_capacity = 1000;
    EXPECT_NE(0, reloco_ipc_validate_mount(page, 1000));
  }
}

TEST(IpcRingBufferCApiTest, BasicWriteAndRead) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 32);

    reloco_ipc_producer p{};
    reloco_ipc_consumer c{};
    ASSERT_EQ(0, reloco_ipc_producer_init(&p, sim->get_page(), 32));
    ASSERT_EQ(0, reloco_ipc_consumer_init(&c, sim->get_page(), 32));

    reloco::array<uint8_t, 3> in_data = {0xAA, 0xBB, 0xCC};

    // Write 3 bytes
    EXPECT_EQ(3, reloco_ipc_try_write(&p, in_data.data(), 3));

    // Read 3 bytes
    reloco::array<uint8_t, 3> out_data = {0};
    EXPECT_EQ(3, reloco_ipc_try_read(&c, out_data.data(), 3));

    EXPECT_EQ(0xAA, out_data[0]);
    EXPECT_EQ(0xBB, out_data[1]);
    EXPECT_EQ(0xCC, out_data[2]);
  }
}

TEST(IpcRingBufferCApiTest, MemoryWrapAround) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 8); // Tiny 8-byte capacity

    reloco_ipc_producer p{};
    reloco_ipc_consumer c{};
    ASSERT_EQ(0, reloco_ipc_producer_init(&p, sim->get_page(), 8));
    ASSERT_EQ(0, reloco_ipc_consumer_init(&c, sim->get_page(), 8));

    reloco::array<uint8_t, 7> stream_in = {10, 20, 30, 40, 50, 60, 70};
    reloco::array<uint8_t, 7> stream_out = {0};

    // 1. Advance the ring buffer physical index to 6.
    EXPECT_EQ(6, reloco_ipc_try_write(&p, stream_in.data(), 6));
    EXPECT_EQ(6, reloco_ipc_try_read(&c, stream_out.data(), 6));

    // 2. Write 4 bytes. This WRAPS the physical buffer (index 6, 7, 0, 1)
    reloco::array<uint8_t, 4> wrap_in = {0x11, 0x22, 0x33, 0x44};
    EXPECT_EQ(4, reloco_ipc_try_write(&p, wrap_in.data(), 4));

    // 3. Read 4 bytes (wrapping read).
    reloco::array<uint8_t, 4> wrap_out = {0};
    EXPECT_EQ(4, reloco_ipc_try_read(&c, wrap_out.data(), 4));

    EXPECT_EQ(0x11, wrap_out[0]);
    EXPECT_EQ(0x22, wrap_out[1]);
    EXPECT_EQ(0x33, wrap_out[2]);
    EXPECT_EQ(0x44, wrap_out[3]);
  }
}

TEST(IpcRingBufferCApiTest, SecurityIndexSpoofing) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 16);
    auto *page = sim->get_page();

    reloco_ipc_producer p{};
    reloco_ipc_consumer c{};
    ASSERT_EQ(0, reloco_ipc_producer_init(&p, page, 16));
    ASSERT_EQ(0, reloco_ipc_consumer_init(&c, page, 16));

    uint8_t dummy = 0xFF;
    EXPECT_EQ(1, reloco_ipc_try_write(&p, &dummy, 1));

    // ATTACK 1: Consumer maliciously advances read_idx past write_idx
    page->read_idx = 500;

    // Exhaust local cache first so it reads the malicious shared memory value
    reloco::array<uint8_t, 15> fill = {0};
    EXPECT_EQ(15, reloco_ipc_try_write(&p, fill.data(), 15));

    // The trap snaps shut - returns -EFAULT (corruption detected), not a
    // benign 0, and the caller must stop using the ring altogether.
    EXPECT_EQ(-EFAULT, reloco_ipc_try_write(&p, &dummy, 1));

    // Reset page for Attack 2
    format_shared_page(sim->data(), 16);
    reloco_ipc_producer_init(&p, page, 16);
    reloco_ipc_consumer_init(&c, page, 16);

    // ATTACK 2: Producer maliciously advances write_idx > capacity
    page->write_idx = 64;

    // Consumer trap snaps shut
    EXPECT_EQ(-EFAULT, reloco_ipc_try_read(&c, &dummy, 1));
  }
}

// =========================================================================
// INTEROP TESTS (C Kernel API <-> C++ User-Space API)
// =========================================================================

TEST(IpcRingBufferInteropTest, CProducer_To_CppConsumer) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 32);

    // Mount C Producer (e.g., The Kernel)
    reloco_ipc_producer p_c{};
    ASSERT_EQ(0, reloco_ipc_producer_init(&p_c, sim->get_page(), 32));

    // Mount C++ Consumer (e.g., The Host App)
    auto c_cpp = reloco::ipc_consumer::create(sim->memory, 32).value();

    // Kernel writes data via C API
    reloco::array<uint8_t, 4> payload_in = {0xAA, 0xBB, 0xCC, 0xDD};
    EXPECT_EQ(4, reloco_ipc_try_write(&p_c, payload_in.data(), 4));

    // Host reads data via C++ Zero-Copy API
    auto tx_res = c_cpp.begin_read(4);
    ASSERT_TRUE(tx_res.has_value());
    auto tx = std::move(tx_res).value();
    ASSERT_TRUE(static_cast<bool>(tx));

    auto chunk1 = tx.chunk1();
    ASSERT_EQ(4, chunk1.size());
    EXPECT_EQ(0xAA, chunk1[0]);
    EXPECT_EQ(0xDD, chunk1[3]);

    std::move(tx).consume(4);
  }
}

TEST(IpcRingBufferInteropTest, CppProducer_To_CConsumer_WithWrap) {
  RELOCO_UNSAFE("the page holds a ring header and its data, and only this thread uses it") {
    const test_cell<SharedMemorySim> sim{};
    format_shared_page(sim->data(), 8); // Tiny 8-byte capacity to force wrap

    // Mount C++ Producer (e.g., The Host App)
    auto p_cpp = reloco::ipc_producer::create(sim->memory, 8).value();

    // Mount C Consumer (e.g., The Kernel)
    reloco_ipc_consumer c_c{};
    ASSERT_EQ(0, reloco_ipc_consumer_init(&c_c, sim->get_page(), 8));

    // Shift indices near the end to force a wrap. write_idx = 6.
    reloco::array<uint8_t, 6> dummy = {0};
    std::ignore = p_cpp.try_write(reloco::span<const uint8_t>(dummy));
    reloco_ipc_try_read(&c_c, dummy.data(), 6);

    // Host writes data via C++ Zero-Copy API (Spanning across the wrap)
    {
      auto tx_res = p_cpp.begin_write(4);
      ASSERT_TRUE(tx_res.has_value());
      auto tx = std::move(tx_res).value();
      ASSERT_TRUE(static_cast<bool>(tx));

      auto chunk1 = tx.chunk1();
      ASSERT_EQ(2, chunk1.size());
      chunk1[0] = 0x11;
      chunk1[1] = 0x22;

      auto chunk2 = tx.chunk2();
      ASSERT_EQ(6, chunk2.size()); // 6 bytes theoretically available after wrap
      chunk2[0] = 0x33;
      chunk2[1] = 0x44;

      std::move(tx).commit(4);
    }

    // Kernel reads data via C API
    // The C API does the math internally and issues two memcpy calls to stitch it.
    reloco::array<uint8_t, 4> payload_out = {0};
    EXPECT_EQ(4, reloco_ipc_try_read(&c_c, payload_out.data(), 4));

    EXPECT_EQ(0x11, payload_out[0]);
    EXPECT_EQ(0x22, payload_out[1]);
    EXPECT_EQ(0x33, payload_out[2]);
    EXPECT_EQ(0x44, payload_out[3]);
  }
}

#endif