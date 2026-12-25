# log_stream_sink

`structo/log_stream_sink.hpp` — a microfmt *extended* log sink that appends text produced by an
**owner-supplied formatter** to an **external reloco byte ring**. The ring is a plain byte stream:
no frames, no header, no metadata unless your formatter writes it. Requires C++20 (microfmt's
extended sinks use concepts); the header is excluded from the C++17 header check.

Compare with [log_ring_sink](log_ring_sink.md), which stores typed records. Use `log_stream_sink`
when the reader wants ready-made text.

## API

| Symbol | Purpose |
| --- | --- |
| `log_stream_sink<Lock, Format>` | The sink: a `reloco::guarded_mutex<log_stream_state, Lock>` (Rust's `Mutex<L, State>`), the policy and the hooks. |
| `log_stream_state` | What the lock guards: the borrowed ring and the counters. `ring()`, `stats()`, `read(span<char>)`. |
| `log_stream_sink_tag<Lock, Format>` | Tag for `microfmt::log::extended_log_sink` / `fanout_log_sink`. |
| `log_stream_writer` | What `Format::format` writes into: `append(string_view)`, `append_bytes(span)`, `put(char)`, `as_sink()`, `written()`, `remaining()`. |
| `log_stream_stats` | `written`, `written_bytes`, `overwritten_bytes`, `dropped`. |
| `sink.lock()` | The guard (Rust's `MutexGuard`): `sink.lock()->read(buf)`, `->stats()`, `->ring()`. |
| `sink.set_sync(log_ring_sync)` | Per-record sync hook (same type as in `log_ring_sink`). |
| `sink.set_space_notifier(n)` / `sink.notify_space()` | Wake can-wait writers after reading; call without the lock. |

### Format policy

```cpp
struct my_format {
  // Upper bound (or exact count) of bytes format() will append for 'msg'. The sink reserves this
  // many bytes BEFORE formatting, so format() never faces a full ring. For "name: text\n" it is
  // trivially name + 2 + text + 1.
  std::size_t size(const microfmt::log::extended_log_msg &msg) const noexcept {
    return msg.logger_name.size() + 2 + msg.payload.size() + 1;
  }

  // Appends the text for 'msg' to 'out' (the ring). Bytes beyond size() are silently cut off.
  void format(const microfmt::log::extended_log_msg &msg, structo::log_stream_writer &out) const noexcept {
    out.append(msg.logger_name);
    out.append(": ");
    out.append(msg.payload);
    out.put('\n');
  }
};
```

`format` can also use microfmt directly through the writer's `as_sink()`:

```cpp
void format(const microfmt::log::extended_log_msg &msg, structo::log_stream_writer &out) const noexcept {
  // as_sink() adapts the writer to a microfmt::sink; it must not outlive 'out'.
  const auto s = out.as_sink();
  microfmt::format_to(s, "[{}] {}: {}\n", msg.meta.cpu, msg.logger_name, msg.payload);
}
```

## Full-ring policy

| Record | Ring too full for `size(msg)` |
| --- | --- |
| no-wait (`can_wait` clear: IRQ, early boot) | oldest *bytes* are evicted (`overwritten_bytes`); a partial line may remain at the head |
| can-wait (thread) | the fan-out already waited using `full()`; if space raced away the record is dropped (`dropped`) |
| `size(msg)` larger than the ring | dropped |

## Setup and reading

```cpp
// External storage: any reloco ring works; the sink only keeps a reference.
reloco::inline_ring_buffer<char, 4096> storage;

// Lock type protects ring + counters; it is exposed so readers can take it.
structo::log_stream_sink<reloco::spin_lock, my_format> sink(storage);

// Plug into the extended logging chain at 'info' and above.
microfmt::log::extended_log_sink out(structo::log_stream_sink_tag<reloco::spin_lock, my_format>{}, sink,
                                     microfmt::log::level::info);

// Reader: drain bytes through a temporary guard (released at the end of the statement), then wake
// blocked writers.
reloco::array<char, 128> buf{};
const std::size_t n = sink.lock()->read(reloco::span<char>(buf));
sink.notify_space(); // must be called WITHOUT a guard alive (lock order, see log_ring_sink.md)
```

## Sync hook

Same mechanism as `log_ring_sink`: `set_sync(log_ring_sync(ctx, fn))` calls `fn` once after each stored
record, under the sink lock; it must be short, must not log and must not take the sink lock. Here
`info.seq` is the running record count (wrapping), `info.frame_bytes` the bytes the record appended,
`info.was_empty` the empty-to-non-empty edge, and `info.evicted_bytes` the bytes evicted for it
(`evicted_messages` is always 0 for a stream).

```cpp
// Publishes the new byte count and signals the consumer on the empty -> non-empty edge.
void publish(void *ctx, const structo::log_ring_sync_info &i) noexcept {
  auto &shared = *static_cast<shared_counters *>(ctx);
  shared.bytes = i.ring.size();
  if (i.was_empty) {
    signal_consumer(shared);
  }
}
sink.set_sync(structo::log_ring_sync(&shared, publish));
```
