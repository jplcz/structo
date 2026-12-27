<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# page_queue_scan

`structo::page_queue_scan<Ops, Lockable>` (`<structo/page_queue_scan.hpp>`) walks an intrusive page queue
for a **page daemon** while the queue lock is dropped during the loop body. It is a
`reloco::iterator_adaptor` (range-for, `.take()`, `.map()`, ...).

A pass cannot hold the queue lock across the work: the body needs the cache lock, may sleep, and other CPUs
keep adding, removing and re-queueing pages. A normal iterator would end up on a page that was freed or moved.
The scan stores its position in a **marker**, a dummy descriptor linked *into the queue* right after the page
last returned. The marker, not a page, is the cursor, so any page may leave the queue while the lock is dropped.

Each step takes the lock, moves the marker past the next real page and releases the lock before returning the
page handle. The returned page is only a hint: re-take the lock with `locked()` and verify the page is still on
this queue before acting. Leaving the loop in any way (break, return, exception) removes the marker.

## Usage

```cpp
// Ops adapts YOUR intrusive queue. All four functions are called with the queue lock held.
struct active_queue_ops {
  using handle_type = page_handle;                          // copyable page handle (pointer-like or index)
  // Head of the queue skipping marker descriptors (of any scan); nullopt when empty.
  reloco::optional<handle_type> first() noexcept;
  // Page after 'pos' skipping markers; 'pos' can be the scan's own marker. nullopt at the tail.
  reloco::optional<handle_type> next_after(handle_type pos) noexcept;
  // Link / unlink the marker descriptor. Your queue code must treat marker descriptors as "not a page".
  void insert_after(handle_type pos, handle_type marker) noexcept;
  void remove(handle_type marker) noexcept;
};

active_queue_ops ops;                                       // wraps the active queue
queue_lock_t queue_lock;                                    // BasicLockable: lock() / unlock()
page_handle marker = daemon_marker_descriptor();            // allocated once per daemon and queue, never freed

// 4th argument: max pages to visit in this pass (0 = to the tail). Use it to bound passes: a page that is
// re-queued at the tail while being scanned would otherwise be visited again.
std::size_t budget = structo::decay_scan_count(/* ... */);
structo::page_queue_scan scan(ops, queue_lock, marker, budget);

while (const auto next = scan.next()) {                     // queue lock is NOT held in the body
  const auto page = *next;
  if (!try_lock_cache_of(page)) continue;                   // other locks are taken here, in lock order
  scan.locked([&] {                                         // queue lock again, to validate and to move
    if (!still_on_active_queue(page)) return;               // freed / isolated / moved meanwhile: skip
    age_or_demote(page);                                    // e.g. page_decay<>::step, then queue_move
  });
  unlock_cache_of(page);
}
// 'scan' going out of scope unlinks the marker; scan.finish() does it earlier. A body that does not use 'scan'
// itself can be a range-for (`for (auto page : scan)`); one that does calls next(), as a range-for borrows 'scan'.
```

## Early skip and chunked passes

```cpp
// 5th argument: skip predicate. It runs WITH the queue lock held, on each candidate page, so busy pages are
// stepped over inside the same locked step: no unlock/relock, no body call. Skipped pages don't count towards
// max_visits. Keep it cheap and non-blocking (read a flag, never take another lock).
structo::page_queue_scan scan(ops, queue_lock, marker, /*max_visits=*/0,
                              [&](page_handle p) { return page_is_busy(p); });
```

### Chunked iterator (`page_queue_chunked_scan`)

A separate, *retained* iterator: keep the object alive across runs; its marker is the cursor, so each run
continues where the previous one stopped.

```cpp
// Constructed once per daemon. 'marker' is the in-queue cursor descriptor; 4 = cover the whole queue in about
// 4 runs; the optional last argument is the same skip predicate as above (runs under the queue lock).
structo::page_queue_chunked_scan chunked(ops, queue_lock, marker, 4, [&](page_handle p) { return page_is_busy(p); });

// One call per daemon wake-up. 'queue_len' is the CURRENT page count (it changes between runs); the run visits
// up to ceil(queue_len / 4) pages. The queue lock is not held in the body.
for (auto page : chunked.chunk(queue_len)) { process(page); }

if (chunked.done()) chunked.restart();   // tail reached (marker already unlinked): start a new pass next run
```

### Requeueing iterator (`page_queue_requeue_scan`)

For bodies that lock the page's cache, re-check its state and, if the page cannot be handled now (busy,
wired, ...), move it within the queue. Requeued pages and skipped pages are not charged against `max_visits`.

```cpp
// 'queue': the scanned page_queue (handed to requeue callbacks); 32: stop after 32 pages that were NOT
// requeued; 256: hard cap on pages examined including requeued ones. The cap matters because requeueing to
// the back of the same queue makes the scan meet the page again at the tail (0 = no cap).
structo::page_queue_requeue_scan scan(ops, queue, queue_lock, marker, 32, 256);
while (const auto next = scan.next()) {                     // queue lock NOT held
  const auto page = *next;
  lock_cache_of(page);                                      // lock order: cache lock, then queue lock
  if (is_busy(page) || is_wired(page)) {
    scan.requeue([&](auto &q) { q.move_to_back(page); });   // queue lock held; refunds the visit
  } else {
    reclaim(page);                                          // counted
  }
  unlock_cache_of(page);
}
```

`scan.locked(fn)` also passes the queue but keeps the visit charged; `scan.queue()` / `scan.queue_lock()`
expose both for custom operations.

## Markers are probe-only

A marker is not a page. The only valid operation on it is the `is_marker()` probe (`page_view::is_marker()`,
backed by `os_traits::is_marker()`, default `false`; hide it in your traits to recognise your marker
descriptors). Everything else (`pfn()`, `phys()`, `try_add`/`try_sub`/`try_get_buddy`, buddy metadata)
fails a fatal `RELOCO_ASSERT` (a kernel panic under `RELOCO_KERNEL`) because using a marker as a page is
always a kernel bug. Your queue code must probe and skip markers *before* touching a descriptor as a page:
`Ops::first`/`next_after` do exactly that, so the scan never hands one out.

## Several scans on one queue

Any number of scans may be in progress on the same queue at once (for example the active-queue aging daemon
and a reclaim pass, or one scan per CPU/NUMA node worker). Rules:

- **One marker per scan.** Never share a marker descriptor between scans; allocate one per scan object
  (a small per-daemon array is typical).
- **Steps are atomic.** Each step runs fully under the queue lock, so interleaved scans never observe a
  half-moved marker. The scan object itself is single-threaded: do not call one scan from two threads.
- **Scans are invisible to each other.** `Ops::first`/`next_after` skip every marker, so each scan still
  sees every real page. Two scans can have their markers on the same page, and a scan can finish, `break`
  or be destroyed while others continue.
- **Removals are shared.** A page unlinked by one scan's body (or by anyone else) simply disappears for all
  of them; no scan holds a page reference, only its marker.

## Integration

- **Page decay** ([page_decay.md](page_decay.md), [hotplug_decay_integration.md](hotplug_decay_integration.md)):
  pass `decay_scan_count()` as the budget and run `page_decay::step()` per page. Keep the documented lock
  order (cache lock, then queue lock); `locked()` takes only the queue lock.
- **Hotplug / offline** ([memory_hotplug.md](memory_hotplug.md)): the disconnector removes isolated pages from
  queues under the queue lock, which the scan tolerates by design. Re-check the isolation flag in
  `still_on_active_queue`. Marker descriptors must not live in a segment that can be offlined (allocate them
  statically).
- **Several daemons or queues:** see "Several scans on one queue" above; the queue's other users (reclaim,
  isolation, free paths) must also skip marker descriptors.
- **Lock type:** any object with `lock()`/`unlock()`; a try-lock based daemon can pass a wrapper whose
  `lock()` spins or sleeps as your kernel requires.

See also: [page_queue.md](page_queue.md) for the container that provides `scan_ops()`.
