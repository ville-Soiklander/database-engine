# src/buffer — Buffer Pool Manager + LRU Replacer

This module is MiniDB's second layer: management of in-memory pages on
top of the DiskManager (Module 1). This README documents the contract of
the `page.hpp`, `lru_replacer.hpp`, and `buffer_pool_manager.hpp`
interfaces for the following agents (`.cpp` implementations and tests).

## Status

- [x] `page.hpp` — public interface (**locked**)
- [x] `lru_replacer.hpp` — public interface (**locked**)
- [x] `buffer_pool_manager.hpp` — public interface (**locked**)
- [x] `lru_replacer.cpp` — implementation (10/10 tests passing)
- [x] `tests/buffer/lru_replacer_test.cpp` — tests
- [x] `buffer_pool_manager.cpp` — implementation (14/14 tests passing)
- [x] `tests/buffer/buffer_pool_manager_test.cpp` — tests

## Dependencies

- `src/common/types.hpp` (`page_id_t`, `frame_id_t`, `INVALID_PAGE_ID`)
- `src/common/config.hpp` (`PAGE_SIZE`, `DEFAULT_BUFFER_POOL_SIZE`)
- `src/common/exception.hpp` (exceptions propagate from DiskManager
  through `fetch_page`/`new_page`/`flush_*` calls)
- `src/storage/disk_manager.hpp` (`DiskManager`) — BufferPoolManager's
  only external dependency for disk I/O. `LRUReplacer` and `Page` do not
  depend on DiskManager.

## Public Interface

### `Page` (page.hpp)

```cpp
struct Page {
    char data[PAGE_SIZE];
    page_id_t page_id = INVALID_PAGE_ID;
    int pin_count = 0;
    bool is_dirty = false;
    mutable std::shared_mutex rwlatch;

    Page();

    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;
    Page(Page&&) = delete;
    Page& operator=(Page&&) = delete;
};
```

One frame in the buffer pool. `data` is zeroed in the constructor.
`rwlatch` is reserved for the future Lock Manager / concurrency control
module — this module does not actively lock it, but the member must
exist so that a later module can use it without breaking the interface.
Not copyable or movable (`std::shared_mutex`).

### `LRUReplacer` (lru_replacer.hpp)

```cpp
class LRUReplacer {
public:
    explicit LRUReplacer(size_t num_frames);
    ~LRUReplacer();

    LRUReplacer(const LRUReplacer&) = delete;
    LRUReplacer& operator=(const LRUReplacer&) = delete;

    bool evict(frame_id_t* frame_id);
    void pin(frame_id_t frame_id);
    void unpin(frame_id_t frame_id);
    size_t size() const;
};
```

Tracks which frames are "evictable" (`pin_count == 0`) and selects the
next frame to evict in LRU order.

### `BufferPoolManager` (buffer_pool_manager.hpp)

```cpp
class BufferPoolManager {
public:
    BufferPoolManager(size_t pool_size, DiskManager* disk_manager);
    ~BufferPoolManager();

    BufferPoolManager(const BufferPoolManager&) = delete;
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;

    Page* fetch_page(page_id_t page_id);
    Page* new_page();
    bool unpin_page(page_id_t page_id, bool is_dirty);
    bool flush_page(page_id_t page_id);
    void flush_all_pages();
    size_t get_pool_size() const;
};
```

Full Doxygen documentation for every method is in the corresponding
header files. These headers are a **contract** — the `.cpp`
implementations must not change the public interface without
coordinating with the other agents.

## Design Principles

### LRU eviction (LRUReplacer)

- Internal structures: `std::list<frame_id_t>` (LRU order, `front()`
  = oldest/evicted first, `back()` = most recent) +
  `std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator>`
  (O(1) lookup/removal). Full rationale in the class-level comment in
  `lru_replacer.hpp`.
- `pin`/`unpin` are idempotent: repeated calls with the same `frame_id`
  do not crash the program or create duplicates.
- The `frame_id` value range is always `[0, num_frames)`. LRUReplacer
  does not validate this itself — BufferPoolManager is the only caller
  and always uses valid values.

### Dirty-page flush and eviction

- Reusing a frame (eviction) always checks the `is_dirty` flag: if
  `true`, the page is written to disk (`disk_manager_->write_page`)
  before the frame is overwritten with a new page. Otherwise the
  changes would be permanently lost.
- The `is_dirty` flag is "sticky": `unpin_page(page_id, false)` never
  clears an existing `is_dirty == true` state. Only a successful
  `flush_page`/`flush_all_pages` clears the flag.
- `flush_page`/`flush_all_pages` do not depend on `pin_count` — even a
  pinned page can be flushed.

### Pin counting

- `fetch_page`/`new_page` always return a pinned (`pin_count >= 1`)
  page. It is the caller's responsibility to call `unpin_page` for
  every successful `fetch_page`/`new_page` call.
- `pin_count` rises from 0 to 1 ⇒ `replacer_->pin(frame_id)` (the page
  is no longer evictable).
- `pin_count` drops from 1 to 0 ⇒ `replacer_->unpin(frame_id)` (the page
  is evictable again).
- `unpin_page` returns `false` if the page is not in memory or
  `pin_count` is already 0 (cannot unpin an already-unpinned page).

### Free frame and eviction order

Both `fetch_page` (cache miss) and `new_page` acquire a frame using the
same principle:

1. `free_list_` first (cheapest — no dirty flush, no `page_table_`
   removal).
2. Otherwise `replacer_->evict(&frame_id)`. If the evicted page is
   dirty, flush it first.
3. If neither produces a frame (all frames pinned), return `nullptr`
   without touching the internal state.

`new_page` calls `disk_manager_->allocate_page()` only after a free
frame is guaranteed to be available — this way no "orphaned" allocated
page is left on disk if the buffer is full.

### Threading

- `latch_` (`std::mutex`) protects all internal state
  (`pages_`, `page_table_`, `free_list_`, `replacer_`).
- Every public `BufferPoolManager` method locks `latch_` at the start
  (`std::lock_guard`) and holds it for the entire operation.
- `LRUReplacer` has no lock of its own — it is always called while
  protected by `BufferPoolManager::latch_`, so no separate
  synchronization is needed in this module.

## TODO Checklist for Following Agents

### `lru_replacer.cpp` + `tests/buffer/lru_replacer_test.cpp`

- [ ] Implement `LRUReplacer` according to the documentation in
      `lru_replacer.hpp`, using `std::list` + `std::unordered_map` (or
      justify with a header comment if you end up with a different
      structure — the interface must not change, however).
- [ ] Constructor: `num_frames == 0` ⇒ `std::invalid_argument`.
- [ ] `evict`: empty replacer ⇒ `false`, `*frame_id` left untouched.
- [ ] `evict`: always picks from the LRU end (oldest `unpin`).
- [ ] `pin`/`unpin` idempotency: consecutive calls with the same
      `frame_id` do not crash and do not create duplicates
      (`size()` stays correct).
- [ ] `pin` on a non-evictable frame (never unpinned, or already
      pinned) is a no-op.
- [ ] `unpin` on an already-evictable frame is a no-op (the frame stays
      in its original position in the LRU order).
- [ ] `size()` returns the correct evictable count in all of the
      situations above.
- [ ] Test scenario: multiple `unpin` calls in different orders, verify
      that `evict` returns the frame_ids in the correct LRU order.

### `buffer_pool_manager.cpp` + `tests/buffer/buffer_pool_manager_test.cpp`

- [ ] Implement `BufferPoolManager` according to the header
      documentation.
- [ ] Constructor: `pool_size == 0` ⇒ `std::invalid_argument`,
      `disk_manager == nullptr` ⇒ `std::invalid_argument`.
- [ ] `free_list_` is initialized with all `[0, pool_size)` frame_ids.
- [ ] **Edge case — pool full + all pages pinned**:
      `fetch_page`/`new_page` return `nullptr` when
      `free_list_` is empty AND `replacer_->evict` returns `false`
      (i.e. every frame's `pin_count > 0`). The internal state must not
      change in this case.
- [ ] **Edge case — eviction picks a dirty page and flushes it**:
      when a frame is evicted for reuse and its `is_dirty == true`,
      `disk_manager_->write_page` is called with the evicted page's
      data BEFORE the frame is overwritten with a new page. Test that
      the content that ends up on disk matches the modified data
      (round-trip: `fetch_page` -> modify `data` ->
      `unpin_page(id, true)` -> fill the pool with other pages until
      eviction is triggered -> reopen the page -> data preserved).
- [ ] **`unpin_page` idempotency/error path**: `unpin_page` returns
      `false` if `page_id` is not in memory, or if `pin_count` is
      already 0 before the call (e.g. two consecutive `unpin_page`
      calls for the same page without an intervening
      `fetch_page`/`new_page` — the second call returns `false`).
- [ ] **`is_dirty` flag "stickiness"**: `unpin_page(id, false)` does not
      clear a previously set `is_dirty == true` state. Only
      `flush_page`/`flush_all_pages` clears it.
- [ ] `fetch_page` for a page already in memory: `pin_count` increases,
      `replacer_->pin` is called only when `pin_count` rose from 0 to 1
      (not on every call).
- [ ] `new_page`: `disk_manager_->allocate_page()` is called only after
      a free frame has been confirmed to be available — verify with a
      test that `allocate_page` is not called if the pool is full of
      pinned pages (e.g. with a mock/spy DiskManager, or by checking
      that `disk_manager_->get_num_pages()` does not increase in the
      `nullptr`-return case).
- [ ] `flush_page`/`flush_all_pages`: also work for pinned pages;
      `flush_page` for an unknown `page_id` ⇒ `false`.
- [ ] The destructor flushes all dirty pages (test e.g. by writing
      data, destroying the BufferPoolManager, and reading the same page
      directly with DiskManager afterwards).
- [ ] `get_pool_size()` returns the value given to the constructor.
- [ ] Threading tests (optional, if time permits): multiple threads
      call `fetch_page`/`unpin_page` concurrently — verify that
      `page_table_`/`free_list_` does not get corrupted (e.g. run with
      ThreadSanitizer if available).
