<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# `structo::trace_buffer`

`include/structo/trace_buffer.hpp`

An event tracer cheap enough for interrupt handlers, the scheduler and other
hot paths. Logging formats text when something happens. Tracing stores a
48-byte binary record instead (timestamp, event id, CPU, up to four integers)
in a per-CPU ring, and formats it only when someone reads the trace: on
another CPU, from a panic handler, or offline from an exported file.

## Setup

```cpp
#include <structo/trace_buffer.hpp>

struct kernel_trace_traits {
  static constexpr std::size_t max_cpus = 8;
  // The CPU running the caller; records for CPUs >= max_cpus are dropped and counted.
  static std::uint32_t current_cpu() noexcept { return arch_current_cpu(); }
  // Any monotonic counter, cheap to read (CNTVCT_EL0, rdtsc, RISC-V time).
  static std::uint64_t timestamp() noexcept { return arch_read_cycle_counter(); }
};

// 8 CPUs x 4096 records x 64 bytes = 2 MiB; constant-initialized.
structo::trace_buffer<kernel_trace_traits, 4096> ktrace;

// An event's id indexes the description table; its category (0-63) can be
// switched on and off at run time.
inline constexpr structo::trace_event ev_irq_entry{0, 0};
inline constexpr structo::trace_event ev_sched_switch{1, 1};
inline constexpr structo::trace_event_desc ktrace_events[] = {
    {"irq_entry", "irq={}"},
    {"sched_switch", "prev={} next={} prio={}",
     {structo::trace_arg_kind::unsigned_int, structo::trace_arg_kind::unsigned_int,
      structo::trace_arg_kind::signed_int}},
};

void on_irq(unsigned irq) { ktrace.emit(ev_irq_entry, irq); }
```

Arguments may be integers (signed ones sign-extended), enums, `bool` or
pointers (stored as addresses).

## Cost and guarantees

`emit` does one relaxed load to test the category, then claims the next index
with a `fetch_add`, takes the slot with a compare-and-swap, does eight stores
and publishes with a second compare-and-swap. It never blocks and never fails.

- **Interrupts and multiple writers:** an interrupt that traces on the same CPU
  in the middle of an event takes the next index. Writers on different CPUs
  may share a ring, e.g. if `current_cpu()` can change under them.
- **Overwrite:** when a ring is full, the oldest records are replaced (a
  flight recorder). A writer stalled for a whole lap of its ring loses its
  record instead of corrupting the newer one that took its slot.
- **Readers** run concurrently with writers, on any CPU. Each 64-byte slot has
  a sequence number that only moves forward and a check word over the record
  and its position. A reader never returns a torn or mixed record; records
  overwritten before or during a read are skipped and counted in the
  cursor's `lost`.
- **Platform:** needs lock-free 64-bit atomics (checked at compile time):
  64-bit targets, 32-bit Arm v7+ and x86 have them, 32-bit RISC-V does not.

## Reading

| API | Use |
|---|---|
| `trace_ring<N>::read(cursor, record, skip_pending)` | One CPU's records in order; `cursor.lost` counts skipped ones |
| `trace_ring<N>::oldest()` / `newest()` | Start at the oldest record still held, or at "now" |
| `trace_merge_reader reader(buffer, from_now)` | All CPUs merged by timestamp; `reader.lost()` |
| `trace_read::pending` | The next record is being written; retry, or pass `skip_pending` (panic handlers) |

`lost` counts what was overwritten after the reader started. Merging by
timestamp assumes the per-CPU counters are synchronized.

```cpp
structo::trace_merge_reader reader(ktrace);
structo::trace_record r;
while (reader.next(r) == structo::trace_read::record) {
  microfmt::format_to(console, "{}\n", structo::trace_text{r, ktrace_events, counter_hz});
}
```

```text
[001] 12.000345: sched_switch: prev=12 next=7 prio=-5
```

`trace_text` (or `write_trace_record`) prints the CPU, the time (seconds and
microseconds given the counter frequency, else raw ticks), the event name and
its microfmt format string applied to the arguments. Format specs work
(`{:#x}`). Ids outside the table print as `event <id>:` with hex arguments.

## Exporting

`write_trace_file(sink, reader, clock_hz, cpu_count)` drains a reader into a
self-describing little-endian file: a 32-byte header (`STRCTRC1`, version,
record size, counter frequency, CPU count) followed by 48-byte records. It
skips records still being written, so it is safe in a panic handler, e.g.
writing to a reserved memory region or a serial line. `trace_file::parse`
reopens such bytes (ignoring a torn final record), and the same event table
decodes them on the host.

| Item | Purpose |
|---|---|
| `enable` / `disable` / `set_enabled_categories` | Category mask; 0 freezes the rings before a dump |
| `dropped()` | Events from an out-of-range CPU number |
| `write_trace_file_header`, `write_trace_file_record` | Build a file piece by piece |
| `trace_file::size()`, `at(i)`, `clock_hz()`, `cpu_count()` | Read an exported file |
