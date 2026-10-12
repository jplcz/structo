<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Physical memory segment maps: which one, and how to use it

Headers: `structo/memory_segment_map.hpp`, `structo/linear_memory_segment_map.hpp`.

A *segment map* answers "which page descriptor (`struct page`) describes this physical address / PFN?"
for memory that comes and goes (boot RAM ranges, hot-plug blocks, ballooning). Both maps share one model
and one API, so everything built on top (`memory_hotplug`, `memory_segment_lookup`,
`memory_segment_os_traits`, `memory_window`) accepts either.

## The shared model

- **Segment** = `{first PFN, page_count, tag, span<Page> pages}`. The descriptor array lives in *your*
  storage; the map only points at it, so a `page &` stays valid across any number of map updates while its
  segment exists.
- **Snapshot** = an immutable map value. A change builds a new snapshot (copy-on-write); readers of the old
  one are never disturbed. Publish snapshots with `memory_hotplug` / `snapshot_domain`.
- **Two-phase mutation**: `check_insert(seg)` / `check_remove(first_pfn)` validate and return a `change`;
  `commit(change)` builds the new snapshot. A `change` remembers the generation it was checked against;
  committing it on another generation fails with `try_again`.
- **Lookup result** = `hit{segment_index, page_index}`; then `page_at(hit)`, `tag_at(hit)`,
  `segment_at(hit)`, `pfn_of(hit)`. `find_page(const Page &)` is the reverse lookup.
- Accessors of the owning `fixed_*` types are `&`-qualified with deleted `&&` overloads: calling them on a
  temporary map does not compile. Keep the map in a named variable.

## Choosing a map

| | `memory_segment_map` | `linear_memory_segment_map` |
|---|---|---|
| Lookup | O(1): section table, then a range check | O(segments): scan with early exit |
| Extra storage | one table entry per `2^SectionShift` pages between the lowest and highest segment | none |
| Segment alignment | each section belongs to at most one segment | any; may touch; down to one page |
| Best for | many large, well-separated segments; hot lookup path | up to ~16-32 segments, odd layouts, fine (1 MiB or smaller) hot-plug blocks |
| Fixed variant | `fixed_memory_segment_map<Page, Tag, MaxSegments, MaxSections, ..., SectionShift>` | `fixed_linear_memory_segment_map<Page, Tag, MaxSegments, ...>` |

### The 1 MiB granularity question

With `memory_segment_map`, granularity is `SectionShift`: at 4 KiB pages `SectionShift = 8` is 1 MiB.
The table then needs `(address span) / 1 MiB` entries (1 TiB of span = 1 Mi entries), and two blocks may never
share a section. Choose:

1. **Few blocks, odd alignment**: `linear_memory_segment_map`. No table; 1 MiB blocks may even be adjacent.
   Lookup cost grows with the live segment count.
2. **Many blocks or hot lookups**: `memory_segment_map` with a coarse `SectionShift` (for example 15 =
   128 MiB) and whole-section segments. `fixed_` fails `check_insert` with `capacity_exceeded` rather than
   growing the table.

Rule of thumb: if "at most N live segments" holds with N below about 32, use the linear map.

## Example: linear map with 1 MiB blocks

```cpp
#include <structo/linear_memory_segment_map.hpp>

#include <reloco/array.hpp>

using namespace structo;

struct page { std::uint16_t order; bool is_free; };   // your descriptor
struct numa_tag { std::uint8_t node; };               // data carried by every segment

// Up to 8 live segments. No section count to pick: nothing but the segments is stored.
using segments = fixed_linear_memory_segment_map<page, numa_tag, 8>;

reloco::array<page, 256> block0;   // descriptors for one 1 MiB block (256 x 4 KiB pages)
reloco::array<page, 256> block1;   // the next 1 MiB block, directly adjacent

segments map;   // empty snapshot, generation 0

// first PFN 0x100 (= physical 1 MiB), 256 pages, NUMA node 0, and the descriptor array as a span.
segments::segment s0{segments::pfn_type{0x100}, 256, numa_tag{0}, block0.as_span()};
segments::segment s1{segments::pfn_type{0x200}, 256, numa_tag{1}, block1.as_span()};

// Phase 1: validate against the current snapshot (overlap, count, descriptor array size).
auto c0 = map.check_insert(s0);
if (!c0) { return c0.error(); }   // already_exists = overlap, capacity_exceeded = full
// Phase 2: build the next snapshot. 'map' is unchanged and stays valid for its readers.
auto m1 = map.commit(*c0);
auto c1 = m1->check_insert(s1);
auto m2 = m1->commit(*c1);

// Lookup (hot path): physical address -> descriptor, tag and PFN.
if (auto hit = m2->find(segments::phys_type{0x20'4000})) {   // PFN 0x204 is inside block1
  page &p = m2->page_at(*hit);                // descriptor of that page
  const numa_tag &t = m2->tag_at(*hit);       // node 1
  const auto pfn = m2->pfn_of(*hit);          // 0x204
}

// Removal: the argument is the first PFN of an existing segment (not_found otherwise).
auto rc = m2->check_remove(segments::pfn_type{0x100});
auto m3 = m2->commit(*rc);   // block0 is gone from m3; readers of m2 still see it
```

## Example: switching maps is a one-line change

```cpp
// Few oddly aligned segments: linear. Many large ones with hot lookups: sectioned.
// using segments = fixed_memory_segment_map<page, numa_tag, 8, 64>;
using segments = fixed_linear_memory_segment_map<page, numa_tag, 8>;

// Hotplug, lookup and os_traits only use find/page_at/check_*/commit, so nothing else changes.
memory_hotplug<segments, traits> hotplug;
```

## Use cases

- **Firmware RAM layout at boot**: one segment per memory-map range, however aligned (linear).
- **Balloon / fine-grained hot-plug**: add and remove 1 MiB blocks without sizing a table for the physical
  span (linear). `is_same_zone` is per segment, so buddy merging never crosses a block even when two blocks
  are adjacent; keep memory that must merge in one segment.
- **Server DIMM hot-plug**: a few 128 MiB-1 GiB units spread over TiBs (sectioned, O(1) lookup).
- **Hypervisor guest memory**: a handful of regions with holes (linear).
- **Tests and tools**: linear, nothing to tune.

## Integration

See [memory_hotplug.md](memory_hotplug.md) for publishing, reading and removing segments with either map.
Both maps work as the `Map` of `memory_hotplug`, in `memory_segment_lookup`, and as the `Provider::map()`
result of `memory_segment_os_traits`; `tests/test_linear_segment_integration.cpp` exercises all three with
adjacent 1 MiB blocks.

## Things to keep in mind

- Linear lookup is O(segments): keep `MaxSegments` small on hot paths, or use the sectioned map.
- `fixed_linear_memory_segment_map::commit` returns `capacity_exceeded` past `MaxSegments`. The non-fixed
  `linear_memory_segment_map::commit` needs `storage.segments.size() >= change.segment_count()` and storage
  that does not alias the current snapshot.
- Segments never overlap; only the linear map allows them to touch within a section.
- Initialize descriptors *before* `add`; free them only in `remove`'s `on_quiesced` callback.
