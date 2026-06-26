#include "catalog/catalog.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "common/config.hpp"
#include "common/types.hpp"
#include "storage/disk_manager.hpp"
#include "storage/table_heap.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

// This test file targets only the public, locked interface of
// catalog.hpp (see src/catalog/README.md). The implementation
// (catalog.cpp) was written alongside this test file - this file does not
// depend on, nor is it aware of, catalog.cpp's internal details.

using namespace minidb;

namespace {

// Running counter so that each test gets its own unique filename.
// WHY: gtest may run tests in parallel (e.g. --gtest_shuffle or multiple
// test binaries at the same time), so the test name alone may not be
// enough to guarantee that two runs don't point at the same file.
std::atomic<int> g_unique_counter{0};

}  // namespace

/**
 * @brief Test fixture for the Catalog's public interface.
 *
 * SetUp() prepares a unique, out-of-project file path
 * (std::filesystem::temp_directory_path()), creates a DiskManager, a
 * BufferPoolManager and a Catalog backed by it. TearDown() cleans up both
 * the main .minidb file and its associated .wal log.
 */
class CatalogTest : public ::testing::Test {
protected:
    // Large enough that ordinary create_table calls in most tests never
    // hit "pool full" - the dedicated exhaustion test uses its own,
    // smaller pool size.
    static constexpr size_t kDefaultPoolSize = 8;

    void SetUp() override {
        const int id = g_unique_counter.fetch_add(1);
        const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();

        // The filename includes the test name (makes debugging easier if
        // a test leaves a leftover file) and a running number, so that
        // parallel test runs don't collide.
        const std::string filename =
            "minidb_catalog_test_" + std::string(info->name()) + "_" + std::to_string(id) + ".minidb";

        db_path_ = std::filesystem::temp_directory_path() / filename;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        // Ensure a clean starting state in case a previous run left
        // behind files with the same name (e.g. a crashed test).
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
        catalog_ = std::make_unique<Catalog>(bpm_.get());
    }

    void TearDown() override {
        // Destroy in reverse-dependency order: Catalog doesn't own bpm_,
        // but bpm_'s destructor (flush_all_pages) needs disk_manager_ to
        // still be alive (see BufferPoolManager's constructor ownership
        // contract).
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Builds a small multi-column schema used by several tests:
     *        INTEGER (4 bytes) + VARCHAR(50) (50 bytes) + BIGINT (8 bytes).
     *
     * @return A Schema whose tuple_size() is 4 + 50 + 8 = 62 bytes of column
     *         data, plus a 1-byte leading NULL bitmap (ceil(3/8) = 1) = 63.
     */
    static Schema make_sample_schema() {
        std::vector<Column> columns;
        columns.emplace_back("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true);
        columns.emplace_back("name", /*length=*/50, /*nullable=*/true, /*primary_key=*/false);
        columns.emplace_back("created_at", TypeId::BIGINT, /*nullable=*/false, /*primary_key=*/false);
        return Schema(std::move(columns));
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog> catalog_;
};

// ---------------------------------------------------------------------
// Column constructors
// ---------------------------------------------------------------------

// A fixed-size column (e.g. INTEGER) is constructed successfully and its
// fields are set as documented: length == 0 for non-VARCHAR types.
TEST_F(CatalogTest, ColumnFixedSizeConstructorSetsFields) {
    Column col("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true);

    EXPECT_EQ(col.name, "id");
    EXPECT_EQ(col.type, TypeId::INTEGER);
    EXPECT_EQ(col.length, 0u);
    EXPECT_FALSE(col.nullable);
    EXPECT_TRUE(col.primary_key);
}

// A VARCHAR column is constructed successfully: type is forced to VARCHAR
// and length is stored as given.
TEST_F(CatalogTest, ColumnVarcharConstructorSetsFields) {
    Column col("name", /*length=*/50, /*nullable=*/true, /*primary_key=*/false);

    EXPECT_EQ(col.name, "name");
    EXPECT_EQ(col.type, TypeId::VARCHAR);
    EXPECT_EQ(col.length, 50u);
    EXPECT_TRUE(col.nullable);
    EXPECT_FALSE(col.primary_key);
}

// The fixed-size constructor rejects an empty name.
TEST_F(CatalogTest, ColumnFixedSizeConstructorThrowsOnEmptyName) {
    EXPECT_THROW(Column("", TypeId::INTEGER, false, false), std::invalid_argument);
}

// The VARCHAR constructor rejects an empty name.
TEST_F(CatalogTest, ColumnVarcharConstructorThrowsOnEmptyName) {
    EXPECT_THROW(Column("", 10u, false, false), std::invalid_argument);
}

// The fixed-size constructor rejects TypeId::INVALID.
TEST_F(CatalogTest, ColumnFixedSizeConstructorThrowsOnInvalidType) {
    EXPECT_THROW(Column("col", TypeId::INVALID, false, false), std::invalid_argument);
}

// The fixed-size constructor rejects TypeId::VARCHAR - the VARCHAR
// constructor must be used instead.
TEST_F(CatalogTest, ColumnFixedSizeConstructorThrowsOnVarcharType) {
    EXPECT_THROW(Column("col", TypeId::VARCHAR, false, false), std::invalid_argument);
}

// The VARCHAR constructor rejects length == 0.
TEST_F(CatalogTest, ColumnVarcharConstructorThrowsOnZeroLength) {
    EXPECT_THROW(Column("col", 0u, false, false), std::invalid_argument);
}

// The VARCHAR constructor rejects length > kMaxVarcharLength.
TEST_F(CatalogTest, ColumnVarcharConstructorThrowsOnLengthTooLarge) {
    EXPECT_THROW(Column("col", Column::kMaxVarcharLength + 1, false, false), std::invalid_argument);
}

// A VARCHAR column at exactly kMaxVarcharLength is accepted (boundary
// value, not rejected).
TEST_F(CatalogTest, ColumnVarcharConstructorAcceptsMaxLength) {
    Column col("col", Column::kMaxVarcharLength, false, false);
    EXPECT_EQ(col.length, Column::kMaxVarcharLength);
}

// ---------------------------------------------------------------------
// Column::fixed_length()
// ---------------------------------------------------------------------

// fixed_length() returns the documented byte size for every fixed-size
// TypeId.
TEST_F(CatalogTest, FixedLengthForEachFixedSizeType) {
    EXPECT_EQ(Column("c", TypeId::BOOLEAN, false, false).fixed_length(), 1u);
    EXPECT_EQ(Column("c", TypeId::INTEGER, false, false).fixed_length(), 4u);
    EXPECT_EQ(Column("c", TypeId::BIGINT, false, false).fixed_length(), 8u);
    EXPECT_EQ(Column("c", TypeId::FLOAT, false, false).fixed_length(), 4u);
    EXPECT_EQ(Column("c", TypeId::DOUBLE, false, false).fixed_length(), 8u);
    EXPECT_EQ(Column("c", TypeId::TIMESTAMP, false, false).fixed_length(), 8u);
}

// fixed_length() for a VARCHAR column returns its configured length.
TEST_F(CatalogTest, FixedLengthForVarcharReturnsLength) {
    Column col("name", /*length=*/123, false, false);
    EXPECT_EQ(col.fixed_length(), 123u);
}

// fixed_length() throws std::logic_error for TypeId::INVALID. There is no
// public constructor that produces such a Column (both reject INVALID), so
// this test constructs one via aggregate-style direct member assignment by
// going through a default-constructed Column is not possible either
// (Column has no default constructor) - instead we build a valid Column
// and then verify the documented exception type by directly checking the
// switch's default branch is reachable only via an INVALID type. Since
// Column's public constructors make TypeId::INVALID unreachable, this test
// instead documents the contract using a Column built through the
// fixed-size constructor with a valid type, and a second check that
// constructing with INVALID throws at construction time (covered above by
// ColumnFixedSizeConstructorThrowsOnInvalidType). To still exercise
// fixed_length()'s own throw path, we rely on the fact that TypeId is a
// plain enum and can be cast directly without going through a Column
// constructor.
TEST_F(CatalogTest, FixedLengthThrowsOnInvalidType) {
    // Construct a valid column, then overwrite its type field directly to
    // TypeId::INVALID. This is the only way to reach fixed_length()'s
    // std::logic_error branch, since both constructors reject
    // TypeId::INVALID up front.
    Column col("c", TypeId::INTEGER, false, false);
    col.type = TypeId::INVALID;

    EXPECT_THROW(col.fixed_length(), std::logic_error);
}

// ---------------------------------------------------------------------
// Schema
// ---------------------------------------------------------------------

// tuple_size() and column_offset() for a multi-column schema: offsets
// accumulate the preceding columns' fixed_length() values, and the last
// column's offset + its fixed_length() equals tuple_size().
TEST_F(CatalogTest, SchemaTupleSizeAndColumnOffsets) {
    Schema schema = make_sample_schema();

    // INTEGER (4) + VARCHAR(50) (50) + BIGINT (8) = 62, plus a 1-byte leading
    // NULL bitmap (ceil(3/8) = 1) = 63.
    EXPECT_EQ(schema.tuple_size(), 63u);

    EXPECT_EQ(schema.column_offset(0), 1u);    // id starts after the 1-byte null bitmap
    EXPECT_EQ(schema.column_offset(1), 5u);    // name starts after bitmap+id (1+4 bytes)
    EXPECT_EQ(schema.column_offset(2), 55u);   // created_at starts after bitmap+id+name (1+4+50)

    // The last column's offset + its size equals the total tuple size.
    EXPECT_EQ(schema.column_offset(2) + schema.get_column(2).fixed_length(), schema.tuple_size());

    EXPECT_EQ(schema.get_column_count(), 3u);
}

// column_offset() throws std::out_of_range for an index >= columns.size().
TEST_F(CatalogTest, SchemaColumnOffsetThrowsOutOfRange) {
    Schema schema = make_sample_schema();
    EXPECT_THROW(schema.column_offset(3), std::out_of_range);
}

// get_column() throws std::out_of_range for an index >= columns.size().
TEST_F(CatalogTest, SchemaGetColumnThrowsOutOfRange) {
    Schema schema = make_sample_schema();
    EXPECT_THROW(schema.get_column(3), std::out_of_range);
}

// tuple_size() and column_offset(0) for an empty schema: 0, since there are
// no columns to sum over.
TEST_F(CatalogTest, EmptySchemaTupleSizeIsZero) {
    Schema schema(std::vector<Column>{});
    EXPECT_EQ(schema.tuple_size(), 0u);
    EXPECT_EQ(schema.get_column_count(), 0u);
}

// ---------------------------------------------------------------------
// Catalog::create_table - success path
// ---------------------------------------------------------------------

// A successful create_table call returns a TableInfo* with the expected
// name, schema and a valid (non-INVALID) first_page_id, and assigns oid 0
// to the first table created.
TEST_F(CatalogTest, CreateTableSuccessReturnsPopulatedTableInfo) {
    Schema schema = make_sample_schema();

    TableInfo* info = catalog_->create_table("users", schema);

    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->name, "users");
    EXPECT_EQ(info->schema.get_column_count(), 3u);
    // Same 3-column schema as SchemaTupleSizeAndColumnOffsets: 62 bytes of
    // column data + 1-byte leading NULL bitmap = 63.
    EXPECT_EQ(info->schema.tuple_size(), 63u);
    // page_id 0 is reserved for the DiskManager's meta page, so any page
    // returned by new_page() (via allocate_page()) is >= 1.
    EXPECT_NE(info->first_page_id, INVALID_PAGE_ID);
    EXPECT_GE(info->first_page_id, 1);
    EXPECT_EQ(info->oid, 0u);
}

// Successive successful create_table calls assign sequential oids starting
// at 0.
TEST_F(CatalogTest, CreateTableAssignsSequentialOids) {
    Schema schema = make_sample_schema();

    TableInfo* first = catalog_->create_table("first_table", schema);
    TableInfo* second = catalog_->create_table("second_table", schema);
    TableInfo* third = catalog_->create_table("third_table", schema);

    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(third, nullptr);

    EXPECT_EQ(first->oid, 0u);
    EXPECT_EQ(second->oid, 1u);
    EXPECT_EQ(third->oid, 2u);
}

// ---------------------------------------------------------------------
// Catalog::create_table - failure modes
// ---------------------------------------------------------------------

// An empty table name is rejected with nullptr and consumes no oid.
TEST_F(CatalogTest, CreateTableEmptyNameReturnsNullptr) {
    Schema schema = make_sample_schema();

    EXPECT_EQ(catalog_->create_table("", schema), nullptr);

    // State unchanged: the next successful create_table still gets oid 0.
    TableInfo* info = catalog_->create_table("real_table", schema);
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->oid, 0u);
}

// A duplicate table name is rejected with nullptr, and the failed call does
// not consume an oid - the next successful create_table still gets the
// expected next sequential oid.
TEST_F(CatalogTest, CreateTableDuplicateNameReturnsNullptrAndDoesNotConsumeOid) {
    Schema schema = make_sample_schema();

    TableInfo* first = catalog_->create_table("dup_table", schema);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->oid, 0u);

    // Second attempt with the same name fails.
    EXPECT_EQ(catalog_->create_table("dup_table", schema), nullptr);

    // The next successful create_table gets oid 1, not 2 - the failed
    // duplicate attempt did not consume an oid.
    TableInfo* second = catalog_->create_table("other_table", schema);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->oid, 1u);
}

// When the buffer pool is exhausted (all frames pinned from outside the
// Catalog), create_table returns nullptr and leaves the Catalog's state
// unchanged.
TEST_F(CatalogTest, CreateTableReturnsNullptrWhenBufferPoolFull) {
    // A small, dedicated pool/DB for this test so that exhaustion can be
    // triggered deterministically with few new_page() calls.
    const int id = g_unique_counter.fetch_add(1);
    const std::string filename = "minidb_catalog_test_pool_full_" + std::to_string(id) + ".minidb";
    std::filesystem::path small_db_path = std::filesystem::temp_directory_path() / filename;
    std::filesystem::path small_wal_path = small_db_path;
    small_wal_path += ".wal";

    std::filesystem::remove(small_db_path);
    std::filesystem::remove(small_wal_path);

    constexpr size_t kSmallPoolSize = 2;
    auto small_disk_manager = std::make_unique<DiskManager>(small_db_path.string());
    auto small_bpm = std::make_unique<BufferPoolManager>(kSmallPoolSize, small_disk_manager.get());
    auto small_catalog = std::make_unique<Catalog>(small_bpm.get());

    // Pin every frame in the pool from outside the Catalog by repeatedly
    // calling new_page() without unpinning, until new_page() itself starts
    // returning nullptr.
    std::vector<page_id_t> pinned_ids;
    for (size_t i = 0; i < kSmallPoolSize; ++i) {
        Page* page = small_bpm->new_page();
        ASSERT_NE(page, nullptr);
        pinned_ids.push_back(page->page_id);
    }

    // The pool is now full of pinned pages - new_page() (and therefore
    // create_table) cannot obtain a frame.
    ASSERT_EQ(small_bpm->new_page(), nullptr);

    Schema schema = make_sample_schema();
    EXPECT_EQ(small_catalog->create_table("no_room", schema), nullptr);

    // State unchanged: the table does not exist and no oid was consumed -
    // verify indirectly via get_table.
    EXPECT_EQ(small_catalog->get_table("no_room"), nullptr);

    // Cleanup: unpin everything so destructors can flush cleanly.
    for (const page_id_t pid : pinned_ids) {
        small_bpm->unpin_page(pid, false);
    }

    small_catalog.reset();
    small_bpm.reset();
    small_disk_manager.reset();

    std::error_code ec;
    std::filesystem::remove(small_db_path, ec);
    std::filesystem::remove(small_wal_path, ec);
}

// ---------------------------------------------------------------------
// Catalog::get_table
// ---------------------------------------------------------------------

// get_table(name) and get_table(oid) both find an existing table and
// return the same TableInfo*.
TEST_F(CatalogTest, GetTableFindsExistingTableByNameAndOid) {
    Schema schema = make_sample_schema();
    TableInfo* created = catalog_->create_table("orders", schema);
    ASSERT_NE(created, nullptr);

    TableInfo* by_name = catalog_->get_table("orders");
    TableInfo* by_oid = catalog_->get_table(created->oid);

    EXPECT_EQ(by_name, created);
    EXPECT_EQ(by_oid, created);
}

// get_table(name) and get_table(oid) both return nullptr for a table that
// was never created.
TEST_F(CatalogTest, GetTableReturnsNullptrForMissingTable) {
    EXPECT_EQ(catalog_->get_table("does_not_exist"), nullptr);
    EXPECT_EQ(catalog_->get_table(static_cast<table_oid_t>(999)), nullptr);
}

// ---------------------------------------------------------------------
// Catalog::drop_table
// ---------------------------------------------------------------------

// drop_table removes an existing table: subsequent get_table by name and by
// oid both return nullptr.
TEST_F(CatalogTest, DropTableRemovesExistingTable) {
    Schema schema = make_sample_schema();
    TableInfo* created = catalog_->create_table("temp_table", schema);
    ASSERT_NE(created, nullptr);
    const table_oid_t oid = created->oid;

    catalog_->drop_table("temp_table");

    EXPECT_EQ(catalog_->get_table("temp_table"), nullptr);
    EXPECT_EQ(catalog_->get_table(oid), nullptr);
}

// Calling drop_table again for an already-dropped table (or for a name that
// never existed) is a silent no-op: no crash, no exception.
TEST_F(CatalogTest, DropTableIsIdempotentNoOpForMissingTable) {
    Schema schema = make_sample_schema();
    TableInfo* created = catalog_->create_table("temp_table2", schema);
    ASSERT_NE(created, nullptr);

    catalog_->drop_table("temp_table2");

    // Dropping again is a silent no-op.
    EXPECT_NO_THROW(catalog_->drop_table("temp_table2"));

    // Dropping a name that never existed is also a silent no-op.
    EXPECT_NO_THROW(catalog_->drop_table("never_existed"));

    EXPECT_EQ(catalog_->get_table("temp_table2"), nullptr);
}

// ---------------------------------------------------------------------
// Table metadata persistence (page 1 convention) - new tests below.
//
// These tests exercise Catalog's on-disk persistence of table metadata
// (see catalog.hpp's "Table metadata persistence" class-level docs):
// load_catalog()/persist_catalog()/initialize_empty_catalog(), the
// constructor's load-vs-initialize branch on bpm_->get_num_pages(), and
// the resulting durability of name/schema/first_page_id/oid across a
// clean process restart (modeled here as destroying and recreating the
// DiskManager/BufferPoolManager/Catalog trio against the same file path).
// ---------------------------------------------------------------------

namespace {

/**
 * @brief Asserts that two Schema objects describe identical columns.
 *
 * Compares every column's name/type/length/nullable/primary_key in
 * declaration order, plus the overall column count. Used after a Catalog
 * reload to confirm a table's schema round-tripped through
 * persist_catalog()/load_catalog() byte-for-byte (semantically).
 *
 * @param expected The schema as originally constructed (before persisting).
 * @param actual   The schema read back from a freshly reloaded Catalog.
 */
void ExpectSchemasEqual(const Schema& expected, const Schema& actual) {
    ASSERT_EQ(expected.get_column_count(), actual.get_column_count());
    for (uint32_t i = 0; i < expected.get_column_count(); ++i) {
        const Column& exp_col = expected.get_column(i);
        const Column& act_col = actual.get_column(i);
        EXPECT_EQ(exp_col.name, act_col.name) << "column index " << i;
        EXPECT_EQ(exp_col.type, act_col.type) << "column index " << i;
        EXPECT_EQ(exp_col.length, act_col.length) << "column index " << i;
        EXPECT_EQ(exp_col.nullable, act_col.nullable) << "column index " << i;
        EXPECT_EQ(exp_col.primary_key, act_col.primary_key) << "column index " << i;
    }
}

}  // namespace

// Test 1: basic round-trip. Create one table with a multi-type,
// multi-constraint schema, destroy the Catalog/BufferPoolManager (a clean
// destructor run - not a crash simulation), reopen the same file with a
// fresh BufferPoolManager + Catalog, and confirm get_table() returns a
// TableInfo whose name/schema/first_page_id/oid exactly match the original.
TEST_F(CatalogTest, TableMetadataSurvivesCleanReloadBasicRoundTrip) {
    std::vector<Column> columns;
    columns.emplace_back("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true);
    columns.emplace_back("balance", TypeId::BIGINT, /*nullable=*/false, /*primary_key=*/false);
    columns.emplace_back("nickname", /*length=*/40, /*nullable=*/true, /*primary_key=*/false);
    columns.emplace_back("is_active", TypeId::BOOLEAN, /*nullable=*/true, /*primary_key=*/false);
    Schema schema(columns);

    TableInfo* created = catalog_->create_table("accounts", schema);
    ASSERT_NE(created, nullptr);
    const page_id_t expected_first_page_id = created->first_page_id;
    const table_oid_t expected_oid = created->oid;

    // Clean shutdown: destroy Catalog then BufferPoolManager (flushes dirty
    // pages), keep DiskManager's underlying file path around for reopening.
    catalog_.reset();
    bpm_.reset();

    // Reopen the same file with a fresh BufferPoolManager (sharing the same
    // DiskManager instance, which is still open) and a fresh Catalog.
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    TableInfo* reloaded = catalog_->get_table("accounts");
    ASSERT_NE(reloaded, nullptr);
    EXPECT_EQ(reloaded->name, "accounts");
    EXPECT_EQ(reloaded->first_page_id, expected_first_page_id);
    EXPECT_EQ(reloaded->oid, expected_oid);
    ExpectSchemasEqual(schema, reloaded->schema);
}

// Test 2: multiple tables, each with a different schema, all survive a
// reload - and get_table_names() reports every one of them afterward.
TEST_F(CatalogTest, MultipleTablesWithDifferentSchemasSurviveReload) {
    Schema schema_a(std::vector<Column>{
        Column{"id", TypeId::INTEGER, false, true},
    });
    Schema schema_b(std::vector<Column>{
        Column{"key", TypeId::BIGINT, false, true},
        Column{"value", /*length=*/100, true, false},
    });
    Schema schema_c(std::vector<Column>{
        Column{"x", TypeId::FLOAT, true, false},
        Column{"y", TypeId::DOUBLE, true, false},
        Column{"flag", TypeId::BOOLEAN, false, false},
    });

    ASSERT_NE(catalog_->create_table("table_a", schema_a), nullptr);
    ASSERT_NE(catalog_->create_table("table_b", schema_b), nullptr);
    ASSERT_NE(catalog_->create_table("table_c", schema_c), nullptr);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    TableInfo* a = catalog_->get_table("table_a");
    TableInfo* b = catalog_->get_table("table_b");
    TableInfo* c = catalog_->get_table("table_c");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);
    ExpectSchemasEqual(schema_a, a->schema);
    ExpectSchemasEqual(schema_b, b->schema);
    ExpectSchemasEqual(schema_c, c->schema);

    std::vector<std::string> names = catalog_->get_table_names();
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"table_a", "table_b", "table_c"}));
}

// Test 3: oid continuity after reload. Tables created after a reload must
// receive oids strictly higher than every oid assigned before the reload -
// proving next_table_oid_ was recomputed from the loaded data (max seen + 1)
// rather than reset to 0, which could otherwise collide with an existing oid.
TEST_F(CatalogTest, OidAssignmentContinuesAfterReloadWithoutCollision) {
    Schema schema = make_sample_schema();

    TableInfo* t1 = catalog_->create_table("pre_reload_1", schema);
    TableInfo* t2 = catalog_->create_table("pre_reload_2", schema);
    TableInfo* t3 = catalog_->create_table("pre_reload_3", schema);
    ASSERT_NE(t1, nullptr);
    ASSERT_NE(t2, nullptr);
    ASSERT_NE(t3, nullptr);

    const table_oid_t max_oid_before_reload =
        std::max({t1->oid, t2->oid, t3->oid});

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    TableInfo* post_reload = catalog_->create_table("post_reload", schema);
    ASSERT_NE(post_reload, nullptr);

    EXPECT_GT(post_reload->oid, max_oid_before_reload);
}

// Test 4: get_table(table_oid_t) - not just the name-based overload - also
// returns the correct TableInfo* after a reload.
TEST_F(CatalogTest, GetTableByOidWorksAfterReload) {
    Schema schema = make_sample_schema();
    TableInfo* created = catalog_->create_table("by_oid_table", schema);
    ASSERT_NE(created, nullptr);
    const table_oid_t oid = created->oid;

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    TableInfo* by_oid = catalog_->get_table(oid);
    ASSERT_NE(by_oid, nullptr);
    EXPECT_EQ(by_oid->name, "by_oid_table");
    EXPECT_EQ(by_oid->oid, oid);

    // The name-based and oid-based lookups must resolve to the exact same
    // (reloaded) TableInfo instance.
    TableInfo* by_name = catalog_->get_table("by_oid_table");
    EXPECT_EQ(by_name, by_oid);
}

// Test 5: end-to-end durability of actual row data through a reloaded
// table. Rows are inserted via a real TableHeap built on the table's
// first_page_id before the reload; after destroying and reloading the
// Catalog + BufferPoolManager, a NEW TableHeap built on the RELOADED
// TableInfo::first_page_id must read back the same rows. This proves the
// persisted first_page_id is a genuinely correct, durable pointer to the
// table's real data - not just a name/schema round-trip disconnected from
// the actual heap.
TEST_F(CatalogTest, RowDataReadableThroughReloadedTableHeap) {
    Schema schema(std::vector<Column>{
        Column{"id", TypeId::INTEGER, false, true},
        Column{"label", /*length=*/20, true, false},
    });

    TableInfo* created = catalog_->create_table("rows_table", schema);
    ASSERT_NE(created, nullptr);

    {
        TableHeap heap(bpm_.get(), created->first_page_id);
        RID rid1{INVALID_PAGE_ID, 0};
        RID rid2{INVALID_PAGE_ID, 0};
        Tuple t1({Value(int32_t{1}), Value(std::string("alpha"))}, &created->schema);
        Tuple t2({Value(int32_t{2}), Value(std::string("beta"))}, &created->schema);
        ASSERT_TRUE(heap.insert_tuple(t1, &rid1));
        ASSERT_TRUE(heap.insert_tuple(t2, &rid2));
    }

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    TableInfo* reloaded = catalog_->get_table("rows_table");
    ASSERT_NE(reloaded, nullptr);

    TableHeap reloaded_heap(bpm_.get(), reloaded->first_page_id);
    std::vector<std::pair<int32_t, std::string>> rows;
    for (auto it = reloaded_heap.begin(); !it.is_end(); ++it) {
        const Tuple& tuple = *it;
        const int32_t id = tuple.get_value(&reloaded->schema, 0).get_integer();
        const std::string label = tuple.get_value(&reloaded->schema, 1).get_varchar();
        rows.emplace_back(id, label);
    }

    ASSERT_EQ(rows.size(), 2u);
    std::sort(rows.begin(), rows.end());
    EXPECT_EQ(rows[0].first, 1);
    EXPECT_EQ(rows[0].second, "alpha");
    EXPECT_EQ(rows[1].first, 2);
    EXPECT_EQ(rows[1].second, "beta");
}

// Test 6: a brand-new (never-before-existed) database file initializes an
// empty catalog without crashing - exercises initialize_empty_catalog()
// directly via the constructor's bpm_->get_num_pages() <= 1 branch.
TEST_F(CatalogTest, BrandNewDatabaseFileInitializesEmptyCatalog) {
    const int id = g_unique_counter.fetch_add(1);
    const std::string filename = "minidb_catalog_test_brand_new_" + std::to_string(id) + ".minidb";
    std::filesystem::path fresh_db_path = std::filesystem::temp_directory_path() / filename;
    std::filesystem::path fresh_wal_path = fresh_db_path;
    fresh_wal_path += ".wal";

    // This path must genuinely never have existed before this point.
    std::filesystem::remove(fresh_db_path);
    std::filesystem::remove(fresh_wal_path);
    ASSERT_FALSE(std::filesystem::exists(fresh_db_path));

    auto fresh_disk_manager = std::make_unique<DiskManager>(fresh_db_path.string());
    auto fresh_bpm = std::make_unique<BufferPoolManager>(kDefaultPoolSize, fresh_disk_manager.get());
    auto fresh_catalog = std::make_unique<Catalog>(fresh_bpm.get());

    EXPECT_TRUE(fresh_catalog->get_table_names().empty());
    EXPECT_EQ(fresh_catalog->get_table("anything"), nullptr);

    fresh_catalog.reset();
    fresh_bpm.reset();
    fresh_disk_manager.reset();

    std::error_code ec;
    std::filesystem::remove(fresh_db_path, ec);
    std::filesystem::remove(fresh_wal_path, ec);
}

// Test 7: drop_table is durable too. Create two tables, drop one, reload,
// and confirm only the surviving table is present - the dropped table's
// metadata must not silently reappear after reload (which would happen if
// drop_table forgot to call persist_catalog()).
TEST_F(CatalogTest, DroppedTableDoesNotReappearAfterReload) {
    Schema schema = make_sample_schema();

    ASSERT_NE(catalog_->create_table("keep_me", schema), nullptr);
    ASSERT_NE(catalog_->create_table("drop_me", schema), nullptr);

    catalog_->drop_table("drop_me");

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    EXPECT_NE(catalog_->get_table("keep_me"), nullptr);
    EXPECT_EQ(catalog_->get_table("drop_me"), nullptr);

    std::vector<std::string> names = catalog_->get_table_names();
    EXPECT_EQ(names.size(), 1u);
    ASSERT_FALSE(names.empty());
    EXPECT_EQ(names[0], "keep_me");
}

// Test 8: a catalog with MANY tables - enough to require more than one
// chained catalog page - round-trips correctly. This is the most important
// persistence test: every simpler round-trip test above would still pass
// even with a broken next_page_id chain, since a single table (or a handful)
// fits entirely on one catalog page.
//
// Per-table on-disk entry size (see catalog.cpp's serialize_table_entry):
// oid(4) + first_page_id(4) + name_len(4)+name bytes + column_count(4) +
// 1 column * [col_name_len(4)+1 + type(1) + length(4) + nullable(1) +
// primary_key(1)] = 16 + name_len + 4 + 12 = 32 + name_len bytes. With
// short names like "t0".."t249" (1-4 chars), each entry is roughly 33-36
// bytes. Available space per page is PAGE_SIZE(4096) - 8 (page header) =
// 4088 bytes, i.e. roughly 113-124 entries per page. 250 tables therefore
// forces at least 3 chained catalog pages (250 / ~120 ~= 3), comfortably
// exceeding the "more than one page" requirement.
TEST_F(CatalogTest, ManyTablesForcingMultiPageChainRoundTripCorrectly) {
    constexpr int kNumTables = 250;

    // A pool large enough to create 250 single-page tables without ever
    // needing to evict a pinned page (this test creates and unpins pages
    // sequentially, so a modest pool size is fine, but use a generous value
    // for headroom against the catalog's own chained pages).
    catalog_.reset();
    bpm_.reset();
    constexpr size_t kLargePoolSize = 64;
    bpm_ = std::make_unique<BufferPoolManager>(kLargePoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    std::vector<std::string> expected_names;
    expected_names.reserve(kNumTables);

    for (int i = 0; i < kNumTables; ++i) {
        const std::string name = "t" + std::to_string(i);
        Schema schema(std::vector<Column>{
            Column{"a", TypeId::INTEGER, false, false},
        });
        TableInfo* info = catalog_->create_table(name, schema);
        ASSERT_NE(info, nullptr) << "failed creating table " << name;
        expected_names.push_back(name);
    }

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kLargePoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    std::vector<std::string> actual_names = catalog_->get_table_names();
    EXPECT_EQ(actual_names.size(), static_cast<size_t>(kNumTables));

    std::sort(expected_names.begin(), expected_names.end());
    std::sort(actual_names.begin(), actual_names.end());
    EXPECT_EQ(actual_names, expected_names);

    // Spot-check every single table's schema (not just its name) survived
    // correctly - a broken page chain could otherwise drop or corrupt
    // entries on the second/third page while leaving the first page's
    // tables looking fine.
    for (int i = 0; i < kNumTables; ++i) {
        const std::string name = "t" + std::to_string(i);
        TableInfo* info = catalog_->get_table(name);
        ASSERT_NE(info, nullptr) << "missing table " << name << " after reload";
        ASSERT_EQ(info->schema.get_column_count(), 1u);
        EXPECT_EQ(info->schema.get_column(0).name, "a");
        EXPECT_EQ(info->schema.get_column(0).type, TypeId::INTEGER);
    }
}

// Test 9: indexes now DO persist across a reload (see catalog.hpp's "Index
// metadata persistence" docs). Basic round-trip: create a table, create an
// index on it with a non-empty column_name, reload, and confirm get_index()
// finds it with the correct table_name/column_name/oid.
TEST_F(CatalogTest, IndexMetadataSurvivesCleanReloadBasicRoundTrip) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("indexed_table", schema), nullptr);

    IndexInfo* index = catalog_->create_index("idx_id", "indexed_table", "id");
    ASSERT_NE(index, nullptr);
    const index_oid_t expected_oid = index->oid;
    ASSERT_EQ(catalog_->get_table_indexes("indexed_table").size(), 1u);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    // The table survives the reload, as before.
    ASSERT_NE(catalog_->get_table("indexed_table"), nullptr);

    // The index now also survives the reload, with its metadata intact.
    IndexInfo* reloaded = catalog_->get_index("idx_id");
    ASSERT_NE(reloaded, nullptr);
    EXPECT_EQ(reloaded->name, "idx_id");
    EXPECT_EQ(reloaded->table_name, "indexed_table");
    EXPECT_EQ(reloaded->column_name, "id");
    EXPECT_EQ(reloaded->oid, expected_oid);
    ASSERT_NE(reloaded->index, nullptr);

    ASSERT_EQ(catalog_->get_table_indexes("indexed_table").size(), 1u);
}

// Test 9b: (key, RID) pairs inserted into an index's BPlusTree before a
// reload must still be findable via get_value() on the RELOADED IndexInfo's
// tree - proving the reopened BPlusTree resumes from the correct, durable
// root_page_id rather than starting as an empty tree.
TEST_F(CatalogTest, IndexEntriesSurviveReloadAndAreFindable) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("kv_table", schema), nullptr);

    IndexInfo* index = catalog_->create_index("idx_kv", "kv_table", "id");
    ASSERT_NE(index, nullptr);

    // Insert a few (key, RID) pairs directly into the tree before reloading.
    ASSERT_TRUE(index->index->insert(10, RID{1, 0}));
    ASSERT_TRUE(index->index->insert(20, RID{1, 1}));
    ASSERT_TRUE(index->index->insert(30, RID{2, 0}));

    // Persist the post-insert root_page_id (insert() does not itself call
    // persist_catalog() - only create_index()/drop_index() do), so the
    // reload below sees a tree that actually has a root page.
    catalog_->create_index("idx_kv_helper_noop", "kv_table");  // forces a persist_catalog() call

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    IndexInfo* reloaded = catalog_->get_index("idx_kv");
    ASSERT_NE(reloaded, nullptr);
    ASSERT_NE(reloaded->index, nullptr);

    std::vector<RID> result;
    ASSERT_TRUE(reloaded->index->get_value(10, &result));
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], (RID{1, 0}));

    result.clear();
    ASSERT_TRUE(reloaded->index->get_value(20, &result));
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], (RID{1, 1}));

    result.clear();
    ASSERT_TRUE(reloaded->index->get_value(30, &result));
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], (RID{2, 0}));
}

// Test 9c: after reloading, the reopened index remains fully WRITABLE, not
// just readable - inserting a brand-new key must succeed and be findable.
TEST_F(CatalogTest, ReloadedIndexRemainsWritable) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("writable_table", schema), nullptr);

    IndexInfo* index = catalog_->create_index("idx_writable", "writable_table", "id");
    ASSERT_NE(index, nullptr);
    ASSERT_TRUE(index->index->insert(1, RID{5, 0}));

    // create_index already calls persist_catalog() once for idx_writable
    // (capturing root_page_id at that time, before the insert above). Create
    // a second harmless index to force another persist_catalog() call that
    // captures the up-to-date root_page_id after the insert.
    ASSERT_NE(catalog_->create_index("idx_writable_helper", "writable_table"), nullptr);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    IndexInfo* reloaded = catalog_->get_index("idx_writable");
    ASSERT_NE(reloaded, nullptr);

    // Insert a brand-new key into the reopened tree.
    ASSERT_TRUE(reloaded->index->insert(2, RID{6, 0}));

    std::vector<RID> result;
    ASSERT_TRUE(reloaded->index->get_value(1, &result));
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], (RID{5, 0}));

    result.clear();
    ASSERT_TRUE(reloaded->index->get_value(2, &result));
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], (RID{6, 0}));
}

// Test 9d: multiple indexes (on the same and on different tables) all
// survive a reload, each with its own correct table_name/column_name pairing
// - not mixed up with another index's metadata.
TEST_F(CatalogTest, MultipleIndexesSurviveReloadWithCorrectPairings) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("multi_table_a", schema), nullptr);
    ASSERT_NE(catalog_->create_table("multi_table_b", schema), nullptr);

    IndexInfo* idx1 = catalog_->create_index("idx_a_id", "multi_table_a", "id");
    IndexInfo* idx2 = catalog_->create_index("idx_a_name", "multi_table_a", "name");
    IndexInfo* idx3 = catalog_->create_index("idx_b_id", "multi_table_b", "id");
    ASSERT_NE(idx1, nullptr);
    ASSERT_NE(idx2, nullptr);
    ASSERT_NE(idx3, nullptr);

    ASSERT_TRUE(idx1->index->insert(100, RID{1, 0}));
    ASSERT_TRUE(idx3->index->insert(200, RID{2, 0}));

    // Force one more persist_catalog() call to capture root_page_ids after
    // the inserts above.
    ASSERT_NE(catalog_->create_index("idx_force_persist", "multi_table_b"), nullptr);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    IndexInfo* r1 = catalog_->get_index("idx_a_id");
    IndexInfo* r2 = catalog_->get_index("idx_a_name");
    IndexInfo* r3 = catalog_->get_index("idx_b_id");
    ASSERT_NE(r1, nullptr);
    ASSERT_NE(r2, nullptr);
    ASSERT_NE(r3, nullptr);

    EXPECT_EQ(r1->table_name, "multi_table_a");
    EXPECT_EQ(r1->column_name, "id");
    EXPECT_EQ(r2->table_name, "multi_table_a");
    EXPECT_EQ(r2->column_name, "name");
    EXPECT_EQ(r3->table_name, "multi_table_b");
    EXPECT_EQ(r3->column_name, "id");

    std::vector<RID> result;
    ASSERT_TRUE(r1->index->get_value(100, &result));
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], (RID{1, 0}));

    result.clear();
    ASSERT_TRUE(r3->index->get_value(200, &result));
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0], (RID{2, 0}));

    EXPECT_EQ(catalog_->get_table_indexes("multi_table_a").size(), 2u);
}

// Test 9e: drop_index() followed by a reload genuinely removes the dropped
// index - it must not reappear - while any OTHER index that was NOT dropped
// remains present and correct.
TEST_F(CatalogTest, DroppedIndexDoesNotReappearAfterReloadOthersSurvive) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("drop_idx_table", schema), nullptr);

    ASSERT_NE(catalog_->create_index("idx_keep", "drop_idx_table", "id"), nullptr);
    ASSERT_NE(catalog_->create_index("idx_drop", "drop_idx_table", "name"), nullptr);

    catalog_->drop_index("idx_drop");

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    EXPECT_EQ(catalog_->get_index("idx_drop"), nullptr);

    IndexInfo* kept = catalog_->get_index("idx_keep");
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ(kept->table_name, "drop_idx_table");
    EXPECT_EQ(kept->column_name, "id");

    EXPECT_EQ(catalog_->get_table_indexes("drop_idx_table").size(), 1u);
}

// Test 9f: "deep tree" reload - enough keys are inserted before reloading to
// force at least one BPlusTree split (root becomes an internal page, not a
// leaf). Uses small leaf_max_size/internal_max_size (3) so a split happens
// with very few inserts, keeping the test fast. Confirms reloading still
// resolves every key correctly even when the root is an internal page.
TEST_F(CatalogTest, DeepTreeWithInternalRootSurvivesReload) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("deep_tree_table", schema), nullptr);

    IndexInfo* index = catalog_->create_index(
        "idx_deep", "deep_tree_table", "id", /*leaf_max_size=*/3, /*internal_max_size=*/3);
    ASSERT_NE(index, nullptr);

    // Insert enough keys to force at least one leaf split, which then forces
    // the tree to grow an internal root above the original leaf.
    constexpr int kNumKeys = 20;
    for (int i = 0; i < kNumKeys; ++i) {
        ASSERT_TRUE(index->index->insert(i, RID{i, 0})) << "insert failed for key " << i;
    }

    // The root must no longer be the lone original leaf page_id - a split
    // necessarily allocates new pages, so get_root_page_id() alone can't
    // directly prove "internal" from here, but inserting 20 keys into a
    // leaf_max_size=3 tree mathematically guarantees at least one split (a
    // single leaf cannot hold more than 3 entries).

    // Force a persist_catalog() call so the post-insert root_page_id (after
    // all splits) is what gets serialized, not the original empty-tree
    // sentinel from index creation time.
    ASSERT_NE(catalog_->create_index("idx_deep_helper", "deep_tree_table"), nullptr);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    IndexInfo* reloaded = catalog_->get_index("idx_deep");
    ASSERT_NE(reloaded, nullptr);
    ASSERT_NE(reloaded->index, nullptr);

    for (int i = 0; i < kNumKeys; ++i) {
        std::vector<RID> result;
        ASSERT_TRUE(reloaded->index->get_value(i, &result)) << "key " << i << " not found after reload";
        ASSERT_EQ(result.size(), 1u);
        EXPECT_EQ(result[0], (RID{i, 0})) << "key " << i << " mapped to wrong RID after reload";
    }
}

// Test 9g: a database file containing ONLY tables and no indexes still
// reloads correctly with indexes_ empty - no regression / no crash when the
// index section of a page is entirely absent.
TEST_F(CatalogTest, TablesOnlyDatabaseReloadsWithEmptyIndexes) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("only_table_a", schema), nullptr);
    ASSERT_NE(catalog_->create_table("only_table_b", schema), nullptr);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    ASSERT_NE(catalog_->get_table("only_table_a"), nullptr);
    ASSERT_NE(catalog_->get_table("only_table_b"), nullptr);

    EXPECT_TRUE(catalog_->get_table_indexes("only_table_a").empty());
    EXPECT_TRUE(catalog_->get_table_indexes("only_table_b").empty());
    EXPECT_EQ(catalog_->get_index("anything"), nullptr);

    // The catalog must remain usable: a fresh index can still be created
    // normally after a tables-only reload.
    IndexInfo* fresh = catalog_->create_index("idx_fresh", "only_table_a", "id");
    ASSERT_NE(fresh, nullptr);
    EXPECT_EQ(fresh->oid, 0u);
}

// Test 9h: next_index_oid_ correctly continues from the right value after a
// reload - an index created after reloading must not receive an oid that
// collides with any previously-loaded index's oid.
TEST_F(CatalogTest, NextIndexOidContinuesAfterReloadWithoutCollision) {
    Schema schema = make_sample_schema();
    ASSERT_NE(catalog_->create_table("oid_table", schema), nullptr);

    IndexInfo* i1 = catalog_->create_index("idx_oid_1", "oid_table", "id");
    IndexInfo* i2 = catalog_->create_index("idx_oid_2", "oid_table", "name");
    ASSERT_NE(i1, nullptr);
    ASSERT_NE(i2, nullptr);

    const index_oid_t max_oid_before_reload = std::max(i1->oid, i2->oid);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    IndexInfo* post_reload = catalog_->create_index("idx_oid_post_reload", "oid_table", "created_at");
    ASSERT_NE(post_reload, nullptr);

    EXPECT_GT(post_reload->oid, max_oid_before_reload);
}

// Test 10a: edge case - a VARCHAR column at exactly kMaxVarcharLength
// survives a reload (the largest single-column value the on-disk format
// must support without truncation or overflow).
TEST_F(CatalogTest, VarcharColumnAtMaxLengthSurvivesReload) {
    Schema schema(std::vector<Column>{
        Column{"big_text", Column::kMaxVarcharLength, /*nullable=*/true, /*primary_key=*/false},
    });

    TableInfo* created = catalog_->create_table("max_varchar_table", schema);
    ASSERT_NE(created, nullptr);

    catalog_.reset();
    bpm_.reset();
    bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());

    TableInfo* reloaded = catalog_->get_table("max_varchar_table");
    ASSERT_NE(reloaded, nullptr);
    ASSERT_EQ(reloaded->schema.get_column_count(), 1u);
    EXPECT_EQ(reloaded->schema.get_column(0).type, TypeId::VARCHAR);
    EXPECT_EQ(reloaded->schema.get_column(0).length, Column::kMaxVarcharLength);
}

// Test 10b: edge case - an empty database (zero tables ever created) can be
// reloaded multiple times in a row without accumulating spurious state or
// crashing on repeated initialize/load cycles.
TEST_F(CatalogTest, EmptyDatabaseSurvivesMultipleConsecutiveReloads) {
    // catalog_ from SetUp() is already an empty, freshly initialized catalog
    // with zero tables created so far.
    EXPECT_TRUE(catalog_->get_table_names().empty());

    for (int i = 0; i < 3; ++i) {
        catalog_.reset();
        bpm_.reset();
        bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
        catalog_ = std::make_unique<Catalog>(bpm_.get());

        EXPECT_TRUE(catalog_->get_table_names().empty())
            << "iteration " << i << " unexpectedly has tables";
        EXPECT_EQ(catalog_->get_table("anything"), nullptr);
    }

    // The catalog is still fully usable after repeated reloads - confirm a
    // table can still be created and looked up normally.
    Schema schema = make_sample_schema();
    TableInfo* info = catalog_->create_table("after_many_reloads", schema);
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(catalog_->get_table("after_many_reloads"), info);
}
