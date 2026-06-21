#include "catalog/catalog.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "common/config.hpp"
#include "common/types.hpp"
#include "storage/disk_manager.hpp"

// Tests for Catalog's index-management API: create_index, get_index (by name
// and oid), drop_index, and the usability of the BPlusTree stored inside
// IndexInfo.  Only the public interface declared in catalog.hpp is exercised;
// no B+Tree headers are included directly.

using namespace minidb;

namespace {

// Monotonically-increasing counter so every test gets a unique temp filename,
// regardless of test ordering or potential parallelism.
std::atomic<int> g_idx_counter{0};

}  // namespace

/**
 * @brief Test fixture for Catalog index-management tests.
 *
 * SetUp() creates a uniquely-named temp .minidb file, a DiskManager, a
 * BufferPoolManager (pool_size = 50, large enough that ordinary tests never
 * hit "pool full"), and a Catalog backed by the BPM.  TearDown() destroys
 * all three objects in reverse-dependency order and removes the temp files.
 */
class CatalogIndexTest : public ::testing::Test {
protected:
    // Pool large enough that splitting/merging inside the BPlusTree never
    // exhausts the buffer pool in these functional tests.
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_idx_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        // Embed the test name in the file so leftover files are identifiable.
        const std::string filename =
            "minidb_idx_test_" + std::string(info->name()) + "_" +
            std::to_string(id) + ".minidb";

        db_path_  = std::filesystem::temp_directory_path() / filename;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        // Remove stale files from a previous crashed run.
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_          = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
        catalog_      = std::make_unique<Catalog>(bpm_.get());
    }

    void TearDown() override {
        // Destroy in reverse-dependency order so BPM can flush cleanly.
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Creates a minimal single-column table in the catalog.
     *
     * @param cat  The Catalog to create the table in.
     * @param name The table name.
     * @return     Non-owning pointer to the created TableInfo.  Never nullptr
     *             when the name is valid and the buffer pool has space.
     */
    static TableInfo* make_table(Catalog& cat, const std::string& name) {
        Schema s{std::vector<Column>{
            Column{"id", TypeId::BIGINT, /*nullable=*/false, /*primary_key=*/true}}};
        return cat.create_table(name, s);
    }

    std::filesystem::path              db_path_;
    std::filesystem::path              wal_path_;
    std::unique_ptr<DiskManager>       disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog>           catalog_;
};

// -------------------------------------------------------------------------
// Basic create_index
// -------------------------------------------------------------------------

/**
 * @brief A single successful create_index returns a non-null IndexInfo whose
 *        name, table_name, oid, and index pointer are all correctly set.
 */
TEST_F(CatalogIndexTest, CreateIndex_SuccessReturnsNonNull) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    IndexInfo* info = catalog_->create_index("idx_t", "t");

    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->name, "idx_t");
    EXPECT_EQ(info->table_name, "t");
    EXPECT_EQ(info->oid, 0u);
    // WHY: the BPlusTree must be constructed and owned; a null pointer here
    // would make the index completely unusable.
    EXPECT_NE(info->index, nullptr);
}

/**
 * @brief Three consecutive successful create_index calls assign oids 0, 1, 2
 *        in order.
 */
TEST_F(CatalogIndexTest, CreateIndex_AssignsSequentialOids) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    IndexInfo* a = catalog_->create_index("idx_a", "t");
    IndexInfo* b = catalog_->create_index("idx_b", "t");
    IndexInfo* c = catalog_->create_index("idx_c", "t");

    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);

    EXPECT_EQ(a->oid, 0u);
    EXPECT_EQ(b->oid, 1u);
    EXPECT_EQ(c->oid, 2u);
}

/**
 * @brief An empty index_name is rejected with nullptr; the oid counter is
 *        not incremented, so the next successful call still receives oid 0.
 */
TEST_F(CatalogIndexTest, CreateIndex_EmptyNameReturnsNullptr) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    EXPECT_EQ(catalog_->create_index("", "t"), nullptr);

    // WHY: oid counter must not advance on failure; verify by checking the
    // next successful create gets oid 0 rather than 1.
    IndexInfo* info = catalog_->create_index("idx_t", "t");
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->oid, 0u);
}

/**
 * @brief A table_name that does not name an existing table yields nullptr.
 */
TEST_F(CatalogIndexTest, CreateIndex_TableNotFoundReturnsNullptr) {
    // WHY: creating an index on a non-existent table would produce dangling
    // metadata; the Catalog must enforce that the table exists first.
    IndexInfo* info = catalog_->create_index("idx_ghost", "no_such_table");
    EXPECT_EQ(info, nullptr);
}

/**
 * @brief Creating an index with a name that already exists returns nullptr.
 */
TEST_F(CatalogIndexTest, CreateIndex_DuplicateNameReturnsNullptr) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    ASSERT_NE(catalog_->create_index("idx_t", "t"), nullptr);

    // Second call with identical name must fail.
    EXPECT_EQ(catalog_->create_index("idx_t", "t"), nullptr);
}

/**
 * @brief A failed duplicate create_index does not consume an oid; the next
 *        successful call receives the next sequential value without a gap.
 */
TEST_F(CatalogIndexTest, CreateIndex_DuplicateDoesNotConsumeOid) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    IndexInfo* first = catalog_->create_index("idx_t", "t");
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->oid, 0u);

    // Duplicate — must fail.
    EXPECT_EQ(catalog_->create_index("idx_t", "t"), nullptr);

    // WHY: the oid counter must not have advanced on the failed attempt.
    IndexInfo* second = catalog_->create_index("idx_t2", "t");
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->oid, 1u);
}

/**
 * @brief Two different indexes on the same table both succeed.
 */
TEST_F(CatalogIndexTest, CreateIndex_MultipleIndexesSameTable) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    IndexInfo* i1 = catalog_->create_index("idx_t_1", "t");
    IndexInfo* i2 = catalog_->create_index("idx_t_2", "t");

    EXPECT_NE(i1, nullptr);
    EXPECT_NE(i2, nullptr);
    // They must be distinct objects.
    EXPECT_NE(i1, i2);
}

// -------------------------------------------------------------------------
// get_index
// -------------------------------------------------------------------------

/**
 * @brief get_index(name) returns the same pointer that create_index returned.
 */
TEST_F(CatalogIndexTest, GetIndexByName_FindsExisting) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    IndexInfo* created = catalog_->create_index("idx_t", "t");
    ASSERT_NE(created, nullptr);

    IndexInfo* found = catalog_->get_index("idx_t");
    EXPECT_EQ(found, created);
}

/**
 * @brief get_index with a name that was never created returns nullptr.
 */
TEST_F(CatalogIndexTest, GetIndexByName_MissingReturnsNullptr) {
    EXPECT_EQ(catalog_->get_index("no_such_index"), nullptr);
}

/**
 * @brief get_index(oid) returns the same pointer that create_index returned.
 */
TEST_F(CatalogIndexTest, GetIndexByOid_FindsExisting) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    IndexInfo* created = catalog_->create_index("idx_t", "t");
    ASSERT_NE(created, nullptr);

    IndexInfo* found = catalog_->get_index(created->oid);
    EXPECT_EQ(found, created);
}

/**
 * @brief get_index with an oid that was never assigned returns nullptr.
 */
TEST_F(CatalogIndexTest, GetIndexByOid_MissingReturnsNullptr) {
    EXPECT_EQ(catalog_->get_index(static_cast<index_oid_t>(999)), nullptr);
}

// -------------------------------------------------------------------------
// drop_index
// -------------------------------------------------------------------------

/**
 * @brief After drop_index, both name-based and oid-based lookups return
 *        nullptr.
 */
TEST_F(CatalogIndexTest, DropIndex_RemovesFromBothLookups) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    IndexInfo* info = catalog_->create_index("idx_t", "t");
    ASSERT_NE(info, nullptr);
    const index_oid_t oid = info->oid;

    catalog_->drop_index("idx_t");

    EXPECT_EQ(catalog_->get_index("idx_t"), nullptr);
    EXPECT_EQ(catalog_->get_index(oid), nullptr);
}

/**
 * @brief Dropping an index that does not exist is a silent no-op (no crash,
 *        no exception).
 */
TEST_F(CatalogIndexTest, DropIndex_IdempotentForMissingIndex) {
    // WHY: matches the same idempotent-drop contract as drop_table so that
    // "DROP INDEX IF EXISTS"-style semantics work without a prior existence
    // check.
    EXPECT_NO_THROW(catalog_->drop_index("never_existed"));

    // Dropping again after a successful drop is also a no-op.
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    ASSERT_NE(catalog_->create_index("idx_t", "t"), nullptr);
    catalog_->drop_index("idx_t");
    EXPECT_NO_THROW(catalog_->drop_index("idx_t"));
}

/**
 * @brief Dropping one index does not affect a sibling index on the same
 *        table.
 */
TEST_F(CatalogIndexTest, DropIndex_DoesNotAffectOtherIndexes) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    IndexInfo* i1 = catalog_->create_index("idx_1", "t");
    IndexInfo* i2 = catalog_->create_index("idx_2", "t");
    ASSERT_NE(i1, nullptr);
    ASSERT_NE(i2, nullptr);

    catalog_->drop_index("idx_1");

    EXPECT_EQ(catalog_->get_index("idx_1"), nullptr);
    // WHY: dropping idx_1 must not invalidate or remove idx_2's registration.
    EXPECT_EQ(catalog_->get_index("idx_2"), i2);
}

// -------------------------------------------------------------------------
// BPlusTree usability
// -------------------------------------------------------------------------

/**
 * @brief The BPlusTree stored inside IndexInfo can insert and retrieve a
 *        (key, RID) pair via the info->index pointer without including
 *        B+Tree headers directly.
 */
TEST_F(CatalogIndexTest, CreateIndex_BPlusTreeIsUsable) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    IndexInfo* info = catalog_->create_index("idx_t", "t");
    ASSERT_NE(info, nullptr);

    const RID rid{1, 0};
    EXPECT_TRUE(info->index->insert(42, rid));

    std::vector<RID> results;
    EXPECT_TRUE(info->index->get_value(42, &results));
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0], rid);
}

/**
 * @brief Inserting three (key, RID) pairs and then removing the middle one
 *        leaves the other two intact and makes the removed key unfindable.
 */
TEST_F(CatalogIndexTest, CreateIndex_BPlusTreeInsertAndRemove) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    IndexInfo* info = catalog_->create_index("idx_t", "t");
    ASSERT_NE(info, nullptr);

    const RID rid10{1, 0};
    const RID rid20{2, 0};
    const RID rid30{3, 0};

    ASSERT_TRUE(info->index->insert(10, rid10));
    ASSERT_TRUE(info->index->insert(20, rid20));
    ASSERT_TRUE(info->index->insert(30, rid30));

    // Remove the middle key.
    EXPECT_TRUE(info->index->remove(20));

    // Keys 10 and 30 must still be findable.
    std::vector<RID> r10;
    EXPECT_TRUE(info->index->get_value(10, &r10));
    ASSERT_EQ(r10.size(), 1u);
    EXPECT_EQ(r10[0], rid10);

    std::vector<RID> r30;
    EXPECT_TRUE(info->index->get_value(30, &r30));
    ASSERT_EQ(r30.size(), 1u);
    EXPECT_EQ(r30[0], rid30);

    // Key 20 must be gone.
    std::vector<RID> r20;
    EXPECT_FALSE(info->index->get_value(20, &r20));
    EXPECT_TRUE(r20.empty());
}

// -------------------------------------------------------------------------
// Interaction with tables
// -------------------------------------------------------------------------

/**
 * @brief Dropping a table after an index was created on it does not
 *        invalidate the IndexInfo pointer or its BPlusTree — the Catalog does
 *        not cascade-drop indexes.
 */
TEST_F(CatalogIndexTest, CreateIndex_TableDroppedBeforeIndex_IndexStillUsable) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    IndexInfo* info = catalog_->create_index("idx_t", "t");
    ASSERT_NE(info, nullptr);

    // Drop the backing table.
    catalog_->drop_table("t");

    // WHY: the Catalog is documented not to cascade-drop indexes, so the
    // IndexInfo (and its in-memory BPlusTree) must remain accessible.
    EXPECT_EQ(catalog_->get_index("idx_t"), info);
    EXPECT_NE(info->index, nullptr);

    // The tree itself must still accept inserts.
    EXPECT_TRUE(info->index->insert(99, RID{9, 9}));
}

/**
 * @brief Attempting to create an index on a table that has already been
 *        dropped returns nullptr.
 */
TEST_F(CatalogIndexTest, CreateIndex_OnDroppedTableFails) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    catalog_->drop_table("t");

    // WHY: the table name no longer refers to a live table, so create_index
    // must treat it like an unknown table.
    EXPECT_EQ(catalog_->create_index("idx_t", "t"), nullptr);
}

// -------------------------------------------------------------------------
// Larger oid consistency
// -------------------------------------------------------------------------

/**
 * @brief Table oids and index oids are maintained in independent counters:
 *        two tables get oids 0,1 and two indexes separately get oids 0,1.
 */
TEST_F(CatalogIndexTest, OidCounterIndependentOfTableOids) {
    TableInfo* t1 = make_table(*catalog_, "t1");
    TableInfo* t2 = make_table(*catalog_, "t2");
    ASSERT_NE(t1, nullptr);
    ASSERT_NE(t2, nullptr);

    // Table oid space: 0 and 1.
    EXPECT_EQ(t1->oid, 0u);
    EXPECT_EQ(t2->oid, 1u);

    IndexInfo* i1 = catalog_->create_index("idx_1", "t1");
    IndexInfo* i2 = catalog_->create_index("idx_2", "t2");
    ASSERT_NE(i1, nullptr);
    ASSERT_NE(i2, nullptr);

    // WHY: index oid space starts independently from 0, not from 2.
    EXPECT_EQ(i1->oid, 0u);
    EXPECT_EQ(i2->oid, 1u);
}

/**
 * @brief Create an index (oid 0), drop it, then create another index;
 *        the second index gets oid 1 (oids are never reused) and both
 *        name-based and oid-based lookups work correctly for it.
 */
TEST_F(CatalogIndexTest, MultipleCreateDropCycles) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    IndexInfo* first = catalog_->create_index("idx_first", "t");
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->oid, 0u);

    catalog_->drop_index("idx_first");

    IndexInfo* second = catalog_->create_index("idx_second", "t");
    ASSERT_NE(second, nullptr);

    // WHY: the oid counter is monotonically increasing and never reuses a
    // previously-assigned value, even after a drop.
    EXPECT_EQ(second->oid, 1u);

    // Both lookup paths must find the new index.
    EXPECT_EQ(catalog_->get_index("idx_second"), second);
    EXPECT_EQ(catalog_->get_index(static_cast<index_oid_t>(1)), second);

    // The dropped index must no longer be findable.
    EXPECT_EQ(catalog_->get_index("idx_first"), nullptr);
    EXPECT_EQ(catalog_->get_index(static_cast<index_oid_t>(0)), nullptr);
}

// -------------------------------------------------------------------------
// Column-aware indexing (IndexInfo::column_name, get_table_indexes)
// -------------------------------------------------------------------------

/**
 * @brief create_index with a column_name that names a real column in the
 *        table's schema succeeds, and the returned IndexInfo's column_name
 *        field matches the value passed in.
 */
TEST_F(CatalogIndexTest, CreateIndex_WithValidColumnNameSucceeds) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    // make_table's schema has a single column named "id" - see make_table.
    IndexInfo* info = catalog_->create_index("idx_t_id", "t", "id");

    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->name, "idx_t_id");
    EXPECT_EQ(info->table_name, "t");
    EXPECT_EQ(info->column_name, "id");
}

/**
 * @brief create_index with a column_name that does NOT name a column in the
 *        table's schema returns nullptr, and does not consume an oid.
 */
TEST_F(CatalogIndexTest, CreateIndex_WithUnknownColumnNameReturnsNullptr) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    // WHY: "no_such_column" is not part of make_table's schema (only "id"
    // is), so this must be rejected rather than silently creating an index
    // the future Query Planner could never correctly match to a predicate.
    EXPECT_EQ(catalog_->create_index("idx_bad", "t", "no_such_column"), nullptr);

    // The oid counter must not have advanced on the failed attempt.
    IndexInfo* info = catalog_->create_index("idx_ok", "t", "id");
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->oid, 0u);
}

/**
 * @brief The 2-argument create_index(name, table) overload (no column_name)
 *        still succeeds and leaves IndexInfo::column_name as an empty
 *        string - preserving backward compatibility with Phase 1 callers.
 */
TEST_F(CatalogIndexTest, CreateIndex_WithoutColumnNameLeavesItEmpty) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    IndexInfo* info = catalog_->create_index("idx_t", "t");

    ASSERT_NE(info, nullptr);
    EXPECT_TRUE(info->column_name.empty());
}

/**
 * @brief get_table_indexes returns every IndexInfo* created on the given
 *        table, regardless of creation order.
 */
TEST_F(CatalogIndexTest, GetTableIndexes_ReturnsAllIndexesForTable) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);

    IndexInfo* i1 = catalog_->create_index("idx_1", "t", "id");
    IndexInfo* i2 = catalog_->create_index("idx_2", "t");
    IndexInfo* i3 = catalog_->create_index("idx_3", "t", "id");
    ASSERT_NE(i1, nullptr);
    ASSERT_NE(i2, nullptr);
    ASSERT_NE(i3, nullptr);

    std::vector<IndexInfo*> indexes = catalog_->get_table_indexes("t");

    ASSERT_EQ(indexes.size(), 3u);
    // WHY: order is unspecified per get_table_indexes's contract, so check
    // membership rather than a fixed sequence.
    EXPECT_NE(std::find(indexes.begin(), indexes.end(), i1), indexes.end());
    EXPECT_NE(std::find(indexes.begin(), indexes.end(), i2), indexes.end());
    EXPECT_NE(std::find(indexes.begin(), indexes.end(), i3), indexes.end());
}

/**
 * @brief get_table_indexes returns an empty vector for a table that exists
 *        but has no indexes, and for a table name that does not exist at
 *        all.
 */
TEST_F(CatalogIndexTest, GetTableIndexes_EmptyForNoIndexesOrUnknownTable) {
    ASSERT_NE(make_table(*catalog_, "t"), nullptr);
    ASSERT_NE(make_table(*catalog_, "t_with_index"), nullptr);
    ASSERT_NE(catalog_->create_index("idx_other", "t_with_index"), nullptr);

    // "t" exists but has no indexes of its own.
    EXPECT_TRUE(catalog_->get_table_indexes("t").empty());

    // "no_such_table" was never created at all.
    EXPECT_TRUE(catalog_->get_table_indexes("no_such_table").empty());
}
