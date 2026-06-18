# src/index — B+Tree Index (Module 3)

This module is MiniDB's third layer: an ordered, on-disk index mapping
`KeyType -> ValueType` (for table indexes, `ValueType = RID`, see
`src/common/types.hpp`). It supports point lookups (`get_value`), range
scans (`Iterator`), `insert`, and `remove`. This README documents the
contract of the header files below for the following agents (`.cpp`
implementations and tests, "Step 2").

## Status

- [x] `b_plus_tree_page.hpp` — public interface (**locked**)
- [x] `b_plus_tree_internal_page.hpp` — public interface (**locked**)
- [x] `b_plus_tree_leaf_page.hpp` — public interface (**locked**)
- [x] `b_plus_tree.hpp` — public interface (**locked**)
- [x] `b_plus_tree_internal_page.cpp` + `tests/index/b_plus_tree_internal_page_test.cpp` (Step 2, done)
- [x] `b_plus_tree_leaf_page.cpp` + `tests/index/b_plus_tree_leaf_page_test.cpp` (Step 2, done)
- [x] `b_plus_tree.cpp` (insert / search / iterator) (Step 2, done)
- [x] `b_plus_tree_remove.cpp` (remove / coalesce / redistribute) (Step 2, done)
- [ ] `tests/index/b_plus_tree_test.cpp` (Step 2, integration test, pending)

## Naming note

`tietokantamoottori-suunnitelma.md` (Module 3) sketches a single
`src/index/bptree.hpp`. This implementation instead follows the
BusTub/CMU-15-445-style split into four files
(`b_plus_tree_page.hpp` + `b_plus_tree_internal_page.hpp` +
`b_plus_tree_leaf_page.hpp` + `b_plus_tree.hpp`). This is a deliberate,
documented deviation from the plan's file layout, not a change to its
*responsibilities* (ordered index, key -> RID, insert/delete/point
query/range scan, depends only on the Buffer Pool Manager) - splitting the
page-overlay types from the tree-orchestration type keeps each file
focused and matches the page-header design described below.

## Dependencies

- `src/common/types.hpp` (`page_id_t`, `RID`, `INVALID_PAGE_ID`)
- `src/common/config.hpp` (`PAGE_SIZE`, used for page-layout sizing
  constants in the `.cpp` implementations)
- `src/buffer/buffer_pool_manager.hpp` (`BufferPoolManager`,
  `fetch_page`/`new_page`/`unpin_page`) — this module's only external
  dependency, per the plan ("Riippuvuudet: Buffer Pool Manager").
- `src/buffer/page.hpp` (`Page`, specifically `Page::data`, the
  `PAGE_SIZE`-byte buffer that the page-overlay types `reinterpret_cast`
  onto)

## Public interface

### `BPlusTreePage` (b_plus_tree_page.hpp)

```cpp
enum class IndexPageType : int8_t {
    INVALID_INDEX_PAGE = 0,
    LEAF_PAGE,
    INTERNAL_PAGE,
};

class BPlusTreePage {
public:
    bool is_leaf_page() const;
    bool is_root_page() const;

    IndexPageType get_page_type() const;
    void set_page_type(IndexPageType page_type);

    int get_size() const;
    void set_size(int size);
    void increase_size(int delta);

    int get_max_size() const;
    void set_max_size(int max_size);

    page_id_t get_parent_page_id() const;
    void set_parent_page_id(page_id_t parent_page_id);

    page_id_t get_page_id() const;
    void set_page_id(page_id_t page_id);
};
```

Common, non-template header shared by every B+Tree node page. All
accessors are trivial one-line getters/setters and are defined inline in
the header (no `.cpp` for this class - see the class-level Doxygen for
why this is fine even though `.cpp` would be technically possible for a
non-template class).

### `BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>` (b_plus_tree_internal_page.hpp)

```cpp
template <typename KeyType, typename ValueType, typename KeyComparator>
class BPlusTreeInternalPage : public BPlusTreePage {
public:
    void init(page_id_t page_id, page_id_t parent_id, int max_size);

    KeyType key_at(int index) const;
    void set_key_at(int index, const KeyType& key);
    ValueType value_at(int index) const;
    void set_value_at(int index, const ValueType& value);

    int value_index(const ValueType& value) const;
    ValueType lookup(const KeyType& key, const KeyComparator& comparator) const;

    void populate_new_root(const ValueType& old_value, const KeyType& new_key,
                            const ValueType& new_value);
    int insert_node_after(const ValueType& old_value, const KeyType& new_key,
                           const ValueType& new_value);
    void remove(int index);
    void move_half_to(BPlusTreeInternalPage* recipient, BufferPoolManager* bpm);
};
```

`ValueType = page_id_t` for this module (child page identifiers).

### `BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>` (b_plus_tree_leaf_page.hpp)

```cpp
template <typename KeyType, typename ValueType, typename KeyComparator>
class BPlusTreeLeafPage : public BPlusTreePage {
public:
    void init(page_id_t page_id, page_id_t parent_id, int max_size);

    page_id_t get_next_page_id() const;
    void set_next_page_id(page_id_t next_page_id);

    KeyType key_at(int index) const;
    const ValueType& value_at(int index) const;
    const std::pair<KeyType, ValueType>& get_item(int index) const;

    int key_index(const KeyType& key, const KeyComparator& comparator) const;
    bool lookup(const KeyType& key, ValueType* result, const KeyComparator& comparator) const;
    int insert(const KeyType& key, const ValueType& value, const KeyComparator& comparator);
    bool remove(const KeyType& key, const KeyComparator& comparator);
    void move_half_to(BPlusTreeLeafPage* recipient);
};
```

`ValueType = RID` for this module.

### `BPlusTree<KeyType, ValueType, KeyComparator = std::less<KeyType>>` (b_plus_tree.hpp)

```cpp
template <typename KeyType, typename ValueType, typename KeyComparator = std::less<KeyType>>
class BPlusTree {
public:
    BPlusTree(const std::string& name, BufferPoolManager* bpm, KeyComparator cmp,
              int leaf_max_size, int internal_max_size);

    bool insert(const KeyType& key, const ValueType& value);
    bool remove(const KeyType& key);
    bool get_value(const KeyType& key, std::vector<ValueType>* result);

    class Iterator {
    public:
        bool is_end() const;
        const std::pair<KeyType, ValueType>& operator*();
        Iterator& operator++();
    };

    Iterator begin();
    Iterator begin(const KeyType& key);
    Iterator end();
};
```

For table indexes: `KeyType = int64_t`, `KeyComparator = std::less<int64_t>`
(the default), `ValueType = RID`.

Full Doxygen documentation for every method is in the corresponding header
files. These headers are a **contract** — the `.cpp` implementations must
not change the public interface without coordinating with the other
agents.

## Page layout design

```
+--------------------------------------------------------------------+
| BPlusTreePage header (page_type_, size_, max_size_,                |
|                        parent_page_id_, page_id_)                   |
+--------------------------------------------------------------------+
| BPlusTreeInternalPage:                  | BPlusTreeLeafPage:        |
|   key_array_[INTERNAL_PAGE_SLOT_CNT]    |   next_page_id_           |
|   value_array_[INTERNAL_PAGE_SLOT_CNT]  |   array_[LEAF_PAGE_SLOT_CNT]
|   (value = page_id_t, child pointer)    |   (key, RID) pairs        |
+--------------------------------------------------------------------+
```

- `BPlusTreePage` is the common, non-template header. Both
  `BPlusTreeInternalPage<...>` and `BPlusTreeLeafPage<...>` inherit from it
  and overlay the rest of a `Page::data` (`char[PAGE_SIZE]`) buffer via
  `reinterpret_cast`. Because `BPlusTreePage` has no virtual methods/vtable,
  this cast is layout-safe.
- This lets `BPlusTree` do
  `reinterpret_cast<BPlusTreePage*>(page->data)->is_leaf_page()` to decide
  which concrete overlay type to cast to next, without yet knowing
  `KeyType`/`ValueType` at that point in the code (it always does, since
  the tree is itself templated on them - but the pattern keeps the
  type-dispatch logic simple and centralized).
- **Internal page index-0-key convention**: an internal page with `N`
  children stores `N` child `page_id_t` values at indices `[0, N)` but
  only `N - 1` *meaningful* separator keys at indices `[1, N)`. `key_at(0)`
  is an unused sentinel (there is no child to its left). See the
  class-level Doxygen in `b_plus_tree_internal_page.hpp` for the full
  routing rule.
- **Leaf `next_page_id` linked list**: every leaf stores the `page_id_t` of
  the next leaf in key order (or `INVALID_PAGE_ID` for the right-most
  leaf), threading all leaves into a singly-linked list independent of the
  internal-node tree structure. `BPlusTree::Iterator` follows this list to
  move from one leaf to the next during a range scan.
- Sizing constants (`INTERNAL_PAGE_SLOT_CNT`, `LEAF_PAGE_SLOT_CNT`) are
  derived from `PAGE_SIZE - sizeof(BPlusTreePage)` divided by the
  per-entry size (`sizeof(KeyType) + sizeof(ValueType)`, roughly). Step 2
  decides the exact `constexpr` expressions and field layout; this header
  only fixes method *semantics* (indices, return values, side effects).

## WHY `KeyType = int64_t`

For Phase 1, `KeyType = int64_t`: a simple, fixed-size POD key (8 bytes,
trivially copyable, trivially comparable with `std::less<int64_t>`). This
keeps the page-layout math
(`(PAGE_SIZE - sizeof(BPlusTreePage)) / (sizeof(KeyType) + sizeof(ValueType))`)
simple and avoids any variable-length encoding in the index pages.

This can later be swapped for something like a fixed-size `GenericKey<N>`
(a `std::array<char, N>`-style POD wrapper used to encode multi-column
index keys) **without changing the B+Tree algorithm** - `BPlusTree`,
`BPlusTreeInternalPage`, and `BPlusTreeLeafPage` only require `KeyType` to
be a fixed-size, trivially-copyable type with a `KeyComparator` providing a
strict weak ordering. As long as the replacement `KeyType` satisfies that
(any `GenericKey<N>` does), it is a drop-in replacement via template
instantiation.

A variable-length key type (e.g. `std::string` directly) is **NOT** a
drop-in replacement: the flexible-array-of-fixed-size-slots layout assumed
by `move_half_to`, `key_index`/binary search, and the
`INTERNAL_PAGE_SLOT_CNT`/`LEAF_PAGE_SLOT_CNT` sizing constants all assume
every key occupies the same number of bytes. Supporting variable-length
keys would require a different, slotted-page-style layout (like the table
heap's row storage) with per-entry offsets/lengths, which is out of scope
for this module.

## Pin/unpin and single-threaded assumptions

- Every `buffer_pool_manager_->fetch_page(...)` / `->new_page()` call must
  be matched by exactly one `->unpin_page(page_id, is_dirty)` call. Helper
  methods that fetch pages as part of their internal traversal (e.g.
  `find_leaf_page` walking down through internal pages) are expected to
  unpin every *intermediate* page themselves - only the page(s) the
  helper's contract says it "returns" stay pinned for the caller.
- `BPlusTree::Iterator` holds a pinned leaf page for its entire lifetime
  (so `operator*` can return a stable reference into the page buffer), and
  unpins it on `operator++` (when moving to the next leaf) or in its
  destructor.
- **This module assumes single-threaded use.** No latch crabbing or other
  concurrency control is implemented - `Page::rwlatch` exists for a
  *future* concurrency module to use without an interface change, but is
  not touched here. This is a deliberate, documented scope limitation, not
  an oversight. Callers must serialize access to a given `BPlusTree`
  instance if used from multiple threads.

Full details (including the underflow thresholds used by
`coalesce_or_redistribute`, and the exact "left vs. right sibling"
preference) are in the Doxygen comments in `b_plus_tree.hpp` - Step 2
implementers should read the class-level comment there in full before
starting.

## Step 2 decisions (page implementations)

- **`move_half_to` split formula resolved**: both
  `b_plus_tree_internal_page.cpp` and `b_plus_tree_leaf_page.cpp` implement
  the literal `[get_size() / 2, get_size())` range (integer division,
  rounds down) as `split_point = old_size / 2`,
  `move_count = old_size - split_point`. For an odd `old_size == N`, `this`
  (left) keeps `floor(N / 2)` entries and `recipient` (right) receives
  `ceil(N / 2)` entries - i.e. **the recipient gets the (possibly) larger
  half for odd sizes**. Both page headers' `move_half_to` Doxygen were
  updated to state this explicitly (previously ambiguous "left/this page
  keeps the larger or equal half" wording removed).
- **Doxygen bug fix**: `b_plus_tree_internal_page.hpp`'s `move_half_to`
  comment originally contained `/*is_dirty=*/true` inside a `/** ... */`
  block, whose embedded `*/` prematurely terminated the comment and broke
  compilation. Fixed by rewording to "via `BufferPoolManager::fetch_page` +
  `set_parent_page_id` + `unpin_page` with the dirty flag set" (same
  meaning, no embedded `*/`).

## Step 2 decisions (B+Tree orchestration — b_plus_tree.cpp + b_plus_tree_remove.cpp)

- **Iterator private fields**: The header's `Iterator` class had an empty
  `private:` section. B3 (b_plus_tree.cpp) added three fields
  (`bpm_`, `leaf_page_`, `index_`), a private 3-arg constructor, and a
  `friend class BPlusTree<KeyType, ValueType, KeyComparator>` declaration.
  `leaf_page_ == nullptr` encodes `is_end()` (avoids a separate boolean field).
- **Split pin-ownership protocol**: `split_leaf` and `split_internal` each
  take over ownership of their incoming node's pin, call
  `insert_into_parent`, and then unpin **both** the original node and the
  newly allocated sibling (both `is_dirty = true`). `insert_into_parent`
  unpins the new root (if it creates one) or the parent (if no further
  split is needed); if the parent overflows and triggers `split_internal`,
  that recursive call takes over the parent's pin.
- **Sibling preference in coalesce_or_redistribute**: prefers the **left**
  sibling (`node_idx > 0`) over the right. Falls back to right sibling only
  when there is no left sibling.
- **Coalesce direction**: always right-into-left (right node's entries moved
  into the left node, then the right page is freed). This applies to both
  leaf and internal pages.
- **Internal redistribute (right sibling)**: parent separator descends into
  node as `key_at(1)`, right sibling's `value_at(0)` becomes node's new
  rightmost child, then `right_sib->key_at(1)` is promoted to the parent as
  the new separator, and `right_sib->remove(0)` is called — correct per the
  index-0-key convention (`key_at(1)` becomes the new unused sentinel at 0).
- **Page deallocation on coalesce**: `BufferPoolManager` has no
  `deallocate_page` method. "Freed" pages after coalesce are handled with
  `unpin_page(id, false)` only (same deferral as `drop_table` not freeing
  heap pages). No functional impact for Phase 1.
- **Doxygen bug fix in b_plus_tree.hpp**: `move_half_to`'s `/** ... */`
  block had an embedded `/*is_dirty=*/` construct whose `*/` prematurely
  closed the doc comment — B3 rewrote the sentence to avoid the embedded
  `*/`.
- **Explicit template instantiation across two TUs**: both `b_plus_tree.cpp`
  and `b_plus_tree_remove.cpp` end with
  `template class BPlusTree<int64_t, RID, std::less<int64_t>>;`. No ODR
  violation because each TU instantiates only the methods it defines; the
  linker merges the two partial instantiation objects.
- **`begin(key)` page-boundary edge case**: after `find_leaf_page(key)` and
  `key_index(key)`, if `pos >= leaf->get_size()`, the iterator follows
  `next_page_id` to the next leaf (position 0) before returning, ensuring
  the iterator is always left in a valid-or-end state.

## Next steps (Step 2)

The following follow-up files implement the bodies of the templates
declared here, using **explicit template instantiation** at the bottom of
each `.cpp` (e.g.
`template class BPlusTreeInternalPage<int64_t, page_id_t, std::less<int64_t>>;`)
for the `int64_t` / `page_id_t` / `RID` / `std::less<int64_t>`
instantiation used by table indexes:

- [x] `b_plus_tree_internal_page.cpp` + `tests/index/b_plus_tree_internal_page_test.cpp`
      — implement `BPlusTreeInternalPage` per `b_plus_tree_internal_page.hpp`
      (layout constants, `init`, accessors, `lookup`, `insert_node_after`,
      `populate_new_root`, `remove`, `move_half_to`). **Done.**
- [x] `b_plus_tree_leaf_page.cpp` + `tests/index/b_plus_tree_leaf_page_test.cpp`
      — implement `BPlusTreeLeafPage` per `b_plus_tree_leaf_page.hpp`
      (layout constants, `init`, accessors, `key_index`, `lookup`,
      `insert`, `remove`, `move_half_to`, `next_page_id` linked list).
      **Done.**
- [x] `b_plus_tree.cpp` — implements `BPlusTree`'s insert/search/iterator
      surface per `b_plus_tree.hpp`: constructor, `get_value`,
      `find_leaf_page`, `start_new_tree`, `insert`, `insert_into_leaf`,
      `split_leaf`, `split_internal`, `insert_into_parent`, `Iterator`
      (including `begin`/`begin(key)`/`end`). **Done.**
- [x] `b_plus_tree_remove.cpp` — implements `BPlusTree::remove` and
      `coalesce_or_redistribute` (redistribution and coalescing, root
      shrinking/emptying), as a separate translation unit from
      `b_plus_tree.cpp` for the same `BPlusTree<...>` instantiation(s).
      **Done.**
- [x] `CMakeLists.txt` updated: `b_plus_tree.cpp` and
      `b_plus_tree_remove.cpp` added to `minidb_index` library sources.
      **Done.**
- [ ] `tests/index/b_plus_tree_test.cpp` — integration tests: sequential
      and random insert, point lookup (`get_value`), range scan
      (`begin()`/`begin(key)`/`end()` across multiple leaves via
      `next_page_id`), remove with redistribution and coalescing, and
      duplicate-key rejection.

If, while implementing, a method's documented semantics turn out to be
ambiguous or insufficient (e.g. the exact sibling-preference order in
`coalesce_or_redistribute`, or the exception type thrown by
`Iterator::operator*` on `is_end()`), Step 2 implementers should pick one
consistent behavior, document it in the `.cpp` and/or update the header
Doxygen comment to match (without changing method *signatures* without
coordination), and note the decision in this README's status section.
