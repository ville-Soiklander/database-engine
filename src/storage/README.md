# src/storage — Disk Manager

This module is the lowest layer of MiniDB: page-based disk I/O. This
README documents the contract of the `disk_manager.hpp` interface for
the following agents (`.cpp` implementation and tests).

## Status

- [x] `disk_manager.hpp` - public interface (this phase, **locked**)
- [ ] `disk_manager.cpp` - implementation (next phase)
- [ ] `tests/storage/disk_manager_test.cpp` - tests (next phase)

## Dependencies

- `src/common/types.hpp` (`page_id_t`)
- `src/common/config.hpp` (`PAGE_SIZE`) — used in the `.cpp` implementation
- `src/common/exception.hpp` (`IOException`, `InvalidPageException`)
- Does not depend on any other MiniDB module (lowest layer, see
  tietokantamoottori-suunnitelma.md, Module 1).

## Public interface

```cpp
class DiskManager {
public:
    explicit DiskManager(const std::string& db_file);
    ~DiskManager();
    DiskManager(const DiskManager&) = delete;
    DiskManager& operator=(const DiskManager&) = delete;

    void read_page(page_id_t page_id, char* page_data);
    void write_page(page_id_t page_id, const char* page_data);
    page_id_t allocate_page();
    void deallocate_page(page_id_t page_id);

    void write_log(const char* data, size_t len);
    void read_log(char* data, size_t len, size_t offset);

    page_id_t get_num_pages() const;
};
```

Full Doxygen documentation for every method is in `disk_manager.hpp`.
This header is a **contract** — the `.cpp` implementation must not
change the public interface without coordinating with other agents.

## File format

The main database file (`db_file`) consists of consecutive
`PAGE_SIZE` (4096 byte) blocks:

```
+-----------------+-----------------+-----------------+-----
|  Page 0 (meta)  |  Page 1 (data)  |  Page 2 (data)  | ...
+-----------------+-----------------+-----------------+-----
```

### Page 0 — meta page

Contains no user data. Contains at least:

| Field | Description |
|---|---|
| Magic number | Identifies the file as a MiniDB database |
| Version number | File format version (for future changes) |
| `next_page_id_` / page count | Total number of pages in the file |
| Free page list/count | Used by `allocate_page()`/`deallocate_page()` |

The meta page is written to disk whenever the allocation state
changes (`allocate_page`, `deallocate_page`), so that the state
survives a process restart.

### Pages 1..N — data/index pages

Each is exactly `PAGE_SIZE` bytes. Their internal interpretation
(slotted page, B+Tree node, etc.) is the responsibility of
higher-level modules (Buffer Pool, Table Heap, B+Tree) — DiskManager
treats them as an opaque byte buffer.

**WHY page 0 is reserved for the meta page:** without a fixed,
known-location meta page, the engine could not determine the file
size, format version, or free page list at startup without reading
the entire file. This is why valid `page_id` values for
data/index pages always start at 1.

### Write-Ahead Log (`<db_file>.wal`)

A separate file, on which `write_log`/`read_log` operate as a raw
byte stream (append-only writes, offset-based reads). The internal
format of log records (LogRecord serialization, LSNs) is the
responsibility of the Log Manager (Module 10, a later phase) —
DiskManager does not interpret the content.

## Page allocation

- `allocate_page()`:
  1. If the free page list (deallocated pages) has pages
     available, return one of them for reuse.
  2. Otherwise increment the `next_page_id_` counter and return a
     new page at the end of the file.
- `deallocate_page(page_id)`: adds `page_id` to the free page list.
  The physical contents of the page do not need to be zeroed —
  the next `allocate_page` + `write_page` will overwrite it.

## Validation (page_id)

`read_page` and `write_page` validate `page_id` using the same
principle that CLAUDE.md requires for user-entered real-world
values: type alone (`int32_t`) is not sufficient — the value must
also be within a sensible range.

- `page_id < 0` → `InvalidPageException` (both methods, and also
  `deallocate_page`).
- `read_page`: `page_id >= get_num_pages()` → `InvalidPageException`
  (the page cannot exist).
- `deallocate_page`: additionally, `page_id == 0` (meta page) is
  invalid.
- I/O-level errors (file open, seek, read/write failures)
  → `IOException`.

## Constraints / TODOs for the next phase (`.cpp` implementation)

- Choose the concrete binary layout of the meta page (e.g. magic
  number in the first 4 bytes, version in the next 4 bytes, etc.)
  and document it as a comment at the top of the `.cpp` file.
- The free page list can be implemented e.g. as a linked list on
  the meta page/separate free pages, or as a simple vector inside
  the meta page if there are few free pages. The choice is up to
  the implementing agent, as long as the public interface remains
  unchanged.
- A `DiskManager` instance is currently assumed to have a single
  user per file in a single thread. If the Buffer Pool Manager
  (Module 2) requires concurrent access from multiple threads,
  synchronization (e.g. `std::mutex`) will be added to the `.cpp`
  implementation without changing the public interface.
- Tests: `tests/storage/disk_manager_test.cpp` — cover at least:
  - creating a new database file and initializing the meta page
  - `write_page`/`read_page` round-trip
  - `allocate_page` increases the page count, `deallocate_page` +
    `allocate_page` reuses the freed page
  - `read_page`/`write_page`/`deallocate_page` with invalid
    `page_id` values (negative, too large, meta page) →
    `InvalidPageException`
  - `write_log`/`read_log` round-trip at various offsets
  - state persistence: close `DiskManager` and open the same file
    with a new instance — `get_num_pages()` and the contents of
    allocated pages are preserved
