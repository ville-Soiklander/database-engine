#include "catalog/catalog.hpp"

#include <gtest/gtest.h>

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
     * @return A Schema whose tuple_size() is 4 + 50 + 8 = 62 bytes.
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

    // INTEGER (4) + VARCHAR(50) (50) + BIGINT (8) = 62.
    EXPECT_EQ(schema.tuple_size(), 62u);

    EXPECT_EQ(schema.column_offset(0), 0u);    // id starts at 0
    EXPECT_EQ(schema.column_offset(1), 4u);    // name starts after id (4 bytes)
    EXPECT_EQ(schema.column_offset(2), 54u);   // created_at starts after id+name (4+50)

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
    EXPECT_EQ(info->schema.tuple_size(), 62u);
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
