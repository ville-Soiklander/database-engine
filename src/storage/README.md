# src/storage — Storage Layer

This directory holds MiniDB's storage layer: the lowest-level disk I/O module
(Disk Manager, Phase 1) and the slotted-page row-storage layer that sits
between the Buffer Pool Manager and the SQL layer (Phase 2).

---

## Phase 1 — Disk Manager

The Disk Manager is the lowest layer of MiniDB: page-based disk I/O.

### Status (Phase 1)

| File | Status |
|---|---|
| `disk_manager.hpp` | [x] complete |
| `disk_manager.cpp` | [x] complete |

### Public interface

```cpp
class DiskManager {
public:
    explicit DiskManager(const std::string& db_file);
    ~DiskManager();
    void read_page(page_id_t page_id, char* page_data);
    void write_page(page_id_t page_id, const char* page_data);
    page_id_t allocate_page();
    void deallocate_page(page_id_t page_id);
    void write_log(const char* data, size_t len);
    void read_log(char* data, size_t len, size_t offset);
    page_id_t get_num_pages() const;
};
```

Full Doxygen documentation is in `disk_manager.hpp`.

---

## Phase 2 — Slotted-Page Row Storage

### Purpose

The Phase 2 storage module provides typed, row-level access to the database's
pages.  It sits between the Buffer Pool Manager (which provides raw PAGE_SIZE
byte frames) and the SQL layer (which works with named tables, columns, and
typed values).

The Catalog stores `first_page_id` in `TableInfo`; the Table Heap uses that
id to read and write tuples without the Catalog needing to know anything about
page layout.

### Status (Phase 2)

| File | Status |
|---|---|
| `src/common/type_id.hpp` | [ ] todo |
| `src/storage/value.hpp` | [ ] todo |
| `src/storage/value.cpp` | [ ] todo |
| `src/storage/tuple.hpp` | [ ] todo |
| `src/storage/tuple.cpp` | [ ] todo |
| `src/storage/table_page.hpp` | [ ] todo |
| `src/storage/table_page.cpp` | [ ] todo |
| `src/storage/table_heap.hpp` | [ ] todo |
| `src/storage/table_heap.cpp` | [ ] todo |

### Dependencies

```
Value       → common/type_id.hpp
Tuple       → storage/value.hpp
              + forward-declared Schema (full def: catalog/catalog.hpp)
TablePage   → storage/tuple.hpp
              + common/config.hpp
              + common/types.hpp
TableHeap   → storage/table_page.hpp
              + buffer/buffer_pool_manager.hpp
              + common/types.hpp
```

### TablePage header byte layout

A TablePage overlays exactly PAGE_SIZE (4096) bytes.  The first 20 bytes are
the fixed header; immediately after that is the slot array (growing toward
higher addresses); tuple data is packed from the end of the page inward
(growing toward lower addresses).

```
Byte offset   Field            Type       Notes
-----------   -----            ----       -----
  0 –  3      page_id          int32_t    This page's page_id_t
  4 –  7      prev_page_id     int32_t    INVALID_PAGE_ID if first page
  8 – 11      next_page_id     int32_t    INVALID_PAGE_ID if last page
 12 – 15      free_space_ptr   uint32_t   Offset of start of last-inserted
                                          tuple (init = PAGE_SIZE; decreases)
 16 – 19      tuple_count      uint32_t   Total slots (incl. deleted)
 20 – ...     slot array       —          SLOT_SIZE = 8 bytes per slot
 ...          (free space)     —
 ... – 4095   tuple data       —          Packed from end inward
```

Slot i (8 bytes at byte offset 20 + i * 8):

```
Byte offset   Field          Type       Notes
(within slot)
  0 – 3       slot_offset    uint32_t   Byte offset from page start of tuple
  4 – 7       slot_size      uint32_t   Byte length of tuple; 0 = DELETED
```

Free space remaining formula:

```
free_space_remaining = free_space_ptr - (HEADER_SIZE + tuple_count * SLOT_SIZE)
```

### Key design decisions

WHY: Schema is forward-declared in tuple.hpp rather than included —
avoids the circular dependency storage → catalog (catalog.hpp already
includes buffer_pool_manager.hpp and index/b_plus_tree.hpp, which may
reference storage headers).  The .cpp implementation files include
catalog/catalog.hpp directly to get the full Schema definition.

WHY: TablePage overlays page->GetData() via reinterpret_cast — the same
zero-copy overlay pattern as BPlusTreePage.  The page frame in the buffer
pool IS the on-disk storage; no extra copy or heap allocation is needed,
and sizeof(TablePage) == PAGE_SIZE ensures the cast is safe.

WHY: Phase 2 mark_delete() is identical to apply_delete() (both set
slot_size = 0, no compaction) — compaction is a Phase 4+ concern.  Keeping
deletion as a single code path (one flag, one place) reduces the bug surface
during initial integration.

WHY: VARCHAR columns are zero-padded on write and trailing-null-trimmed on
read — fixed-size slots allow per-column byte offsets to be computed purely
from the Schema at read time, without storing a length prefix in every slot.
This keeps the slot layout uniform across all types.

WHY: the Iterator fetches, reads, and unpins one page at a time — avoids
holding multiple pages pinned simultaneously, which would risk exhausting
the buffer pool's pin quota during a full table scan over a large heap.

WHY: update_tuple() is in-place only (same size required); size-changing
updates must be performed as delete + reinsert — avoids page compaction and
page-chain restructuring in Phase 2, keeping the implementation simple and
correct without a garbage-collection pass.
