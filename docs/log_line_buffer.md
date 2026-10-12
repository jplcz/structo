# log_line_buffer

`structo/log_line_buffer.hpp` — a fixed-size (compile-time capacity) **line buffer** in front of a
microfmt `extended_log_sink`. It is the building block for printf-like functions that emit text in
pieces: the pieces are joined and sent upstream as **one log record per line**. The newline is never
part of the record text. Requires C++20 (excluded from the C++17 header check).

The buffer has no lock and does no allocation. Give every execution context its own instance:
`thread_local`, or one per CPU used with preemption disabled.

## API

| Member | Purpose |
| --- | --- |
| `log_line_buffer<N>` | Buffer holding up to `N` text bytes of the current line. |
| `set_upstream(extended_log_sink)` | Where records go (a cheap handle, copied). |
| `set_level(level)` | Severity of following records. |
| `set_logger_name(string_view)` | Logger name of following records; the text must outlive the buffer. |
| `set_meta(log_meta)` | pid/tid/cpu/flags (`can_wait`!) of following records. |
| `set_location(source_location)` | Source location stamped on following records. |
| `write(string_view)` / `put(char)` | Append text; every completed line is emitted. |
| `print(fmt, args...)` | microfmt formatting directly into the buffer. |
| `as_sink()` | `microfmt::sink` adapter (must not outlive the buffer). |
| `flush()` | Emit a pending partial line, then flush the upstream sink. |
| `pending()` | Bytes of the line currently buffered. |

## When a record is emitted

- A `'\n'` arrives: the text before it is sent (an empty line gives an empty record).
- The buffer is full and more text of the *same* line arrives: the buffered text is sent and the rest
  starts a new record (no newline is implied). A line of exactly `N` bytes followed by `'\n'` is **not**
  split.
- `flush()` with a partial line pending (nothing pending: no empty record).
- A setting that changes the record (level, logger name, meta, upstream) is changed while a partial
  line is pending: the partial line is sent first with its old settings, so one record never mixes
  settings. Setting the same value again keeps the partial line.

The buffer is never flushed by a destructor: call `flush()` before the context goes away.

## Examples

```cpp
// One buffer per thread; 160 bytes per record before a long line is split.
thread_local structo::log_line_buffer<160> line;

// Configure once per context. 'upstream' is any extended_log_sink (e.g. fanout.as_sink()).
line.set_upstream(upstream);
line.set_logger_name("kern");                  // string literal: must outlive the buffer
line.set_level(microfmt::log::level::info);    // severity of the records that follow
microfmt::log::log_meta meta;
meta.set(microfmt::log::log_flag::can_wait);   // thread context: the upstream may block when full
line.set_meta(meta);

line.write("partial ");                        // buffered, nothing emitted
line.write("line\nsecond");                    // emits "partial line"; "second" stays buffered
line.print("{} items\n", 3);                   // emits "second3 items"
line.flush();                                  // emits any remaining partial line
```

A printf-like front end on top of it:

```cpp
// A kernel printf: the caller picks the level, the text may arrive in many calls and need not end in '\n'.
template <typename... Args>
void kprint(microfmt::log::level lvl, microfmt::string_view fmt, const Args &...args) noexcept {
  thread_local structo::log_line_buffer<160> line;  // per-thread storage; configure upstream/meta elsewhere
  line.set_level(lvl);                              // a different level flushes the pending partial line
  line.print(fmt, args...);
}
```

Per-CPU variant (e.g. in an IRQ handler, where `can_wait` is clear in the meta):

```cpp
// One buffer per CPU; index by the current CPU with preemption/IRQs disabled around the use.
structo::log_line_buffer<128> irq_lines[max_cpus];
irq_lines[cpu].write("irq: timer\n");
```
