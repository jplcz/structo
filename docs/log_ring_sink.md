# log_ring_sink

`structo/log_ring_sink.hpp` — a microfmt *extended* log sink that stores every record in an
**external reloco byte ring** as a typed frame, for a reader (log daemon, console pump, crash dump)
to drain later. Requires C++20 (microfmt's extended sinks use concepts); it is excluded from the
C++17 header check.

## Frame format

Everything is encoded directly into the `char` ring; there are no pointers to writer memory.

```
| packed header | written tag "WEND" | logger name | file name | message |
|<-- header bytes + 4 + name_len + file_len + message_len ------------->|
```

- Packed header: `log_ring_header_codec` encodes sequence number, level, `time`, `log_meta`
  (pid/tid/cpu/flags), source line (the column field is kept in the format but is always 0, since microfmt no longer records columns) and the three text lengths as LEB128 varints (about 20
  bytes for a typical record, versus ~80 for a fixed struct). The frame size is *not* stored: it is
  derived from the lengths. The codec plugs into reloco's packed-frame ring API
  (`try_write_packed_frame_evicting`, `try_consume_packed_frame`, see `reloco/docs/ring-buffer.md`).
  Readers receive the decoded `log_ring_header`.
- Written tag: 4 bytes stored after the header; a frame without it is counted as corrupt.
- Text: the three strings back to back. The ring may wrap, so readers get a `log_ring_text` with
  two spans; `copy_to()` copies from a logical offset across the wrap.

Text that cannot fit the ring is truncated (name, then file, then message) and counted.

## Full-ring policy

| Record | Ring full |
| --- | --- |
| no-wait (`can_wait` clear: IRQ, early boot) | oldest *whole* frames are evicted; counted in `overwritten_messages` / `overwritten_bytes`; `seq` shows the gap to the reader |
| can-wait (thread) | the fan-out already waited using `full()`; if space raced away the new record is dropped (`dropped`) |

`space_needed(msg)` returns the exact frame bytes for the next record (0 if it can never fit; rings smaller than the worst-case frame overhead of 68 bytes store nothing) and `full_impl(msg)` is
true while free space is smaller than that.

## Sync hook

`set_sync(log_ring_sync(ctx, fn))` installs a single callback that runs **once after every stored
record** (not for dropped ones), with the sink's lock held. It receives a `log_ring_sync_info`: the
ring, the frame's `seq` and size, `was_empty` (the empty -> non-empty edge), and how many frames and
bytes the write evicted. Use it to mirror the ring to the outside, for example publish the byte count
in shared memory and send an IPI to a VM when the log became non-empty. Keep it short and non-blocking,
do not log from it, and do not take the sink's lock inside it.

```cpp
// ctx: whatever the hook needs (here, the shared-memory fill counter and the VM to wake).
struct vm_log_link { volatile std::uint32_t *shm_used; std::uint32_t vm_id; };

sink.set_sync(structo::log_ring_sync(&link, [](void *ctx, const structo::log_ring_sync_info &info) noexcept {
  auto &l = *static_cast<vm_log_link *>(ctx);
  *l.shm_used = static_cast<std::uint32_t>(info.ring.size());  // publish the current ring fill level
  if (info.was_empty) send_ipi_to_vm(l.vm_id);                  // wake the reader only on empty -> non-empty
}));
```

## Example

```cpp
// External storage for the ring: a static (or reserved-memory) byte array owned by the platform.
static char log_storage[16 * 1024];
// Ring view over that storage; any ring derived from reloco::detail::unowned_ring_base<char> works.
reloco::outline_ring_buffer<char> ring(reloco::span<char>(log_storage));

// The sink. Arg 1: the external ring (must outlive the sink). Template arg: the lock protecting the
// ring and the sink's counters (must be usable from IRQ context if no-wait records come from IRQs).
structo::log_ring_sink<reloco::spin_lock> sink(ring);

// Attach it to a logger/fan-out. The tag selects the traits specialization; the last argument is the
// minimum level this sink stores.
microfmt::log::extended_log_sink s(structo::log_ring_sink_tag<reloco::spin_lock>{}, sink,
                                   microfmt::log::level::info);

// Optional: let a fan-out wake can-wait writers when the reader frees space.
sink.set_space_notifier(fanout.notifier());

// Reader (log daemon). The ring and the counters are reached only through the guard sink.lock() returns
// (Rust's MutexGuard): copy out what you need under it, and do the slow work (UART, disk) after it is gone.
for (;;) {
  reloco::array<char, 160> line{};
  std::size_t n = 0;
  bool got = false;

  // A temporary guard: the lock is released at the end of the statement.
  auto r = sink.lock()->read_one([&](const structo::log_ring_header &h, structo::log_ring_text text) {
    // Message part starts after the name and file parts of the concatenated text.
    n = text.copy_to(h.name_len + h.file_len, reloco::span<char>(line));
    got = true;
  });

  if (!r || !*r) break;          // error (ring was cleared to resync) or ring empty
  if (got) uart_write(line, n);  // no lock held
  sink.notify_space();           // call WITHOUT the lock: the fan-out takes its channel lock before
                                 // calling full()/log(), which take the sink lock
}
```

`read_one` consumes one frame, passing it to the callback only if the written tag is intact; a
corrupt frame is skipped and counted in `stats().corrupt`. Both live on `log_ring_state`, the value the
sink's `reloco::guarded_mutex` guards (Rust's `Mutex<L, State>`): `sink.lock()->stats()`.
