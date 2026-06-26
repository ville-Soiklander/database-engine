/**
 * @file expr_evaluator_and_query_executor_test.cpp
 * @brief Tests for Module 9 (Executor / Volcano model): ExprEvaluator,
 *        compare_values, SeqScanExecutor, IndexScanExecutor, FilterExecutor,
 *        ProjectionExecutor, SortExecutor, and LimitExecutor.
 *
 * One shared fixture (QueryExecutorTest) sets up a Catalog-backed "users"
 * table with 3 rows inserted directly via TableHeap (bypassing the
 * not-yet-finished InsertExecutor) and a B+Tree index on "id" backfilled by
 * hand. compare_values and the row-context-free parts of ExprEvaluator use a
 * standalone Tuple+Schema independent of this fixture.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "executor/aggregate_executor.hpp"
#include "executor/execution_error.hpp"
#include "executor/executor.hpp"
#include "executor/expr_evaluator.hpp"
#include "executor/filter_executor.hpp"
#include "executor/group_aggregate_executor.hpp"
#include "executor/index_scan_executor.hpp"
#include "executor/limit_executor.hpp"
#include "executor/projection_executor.hpp"
#include "executor/seq_scan_executor.hpp"
#include "executor/sort_executor.hpp"
#include "parser/ast.hpp"
#include "planner/plan_node.hpp"
#include "storage/disk_manager.hpp"
#include "storage/table_heap.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

using namespace minidb;

namespace {

// Monotonically-increasing counter so every test gets a unique temp filename,
// matching the pattern used by catalog_index_test.cpp / table_heap_test.cpp.
std::atomic<int> g_qe_counter{0};

}  // namespace

// ===========================================================================
// Fixture
// ===========================================================================

/**
 * @brief Shared fixture for all Executor tests in this file.
 *
 * SetUp() builds a "users" table (id INTEGER PK, name VARCHAR(30), age
 * INTEGER) via the Catalog, inserts 3 rows directly through TableHeap, and
 * backfills a B+Tree index "idx_id" on the "id" column for
 * IndexScanExecutor tests.
 */
class QueryExecutorTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_qe_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string filename = "minidb_qe_test_" +
                                      std::string(info->name()) + "_" +
                                      std::to_string(id) + ".minidb";

        db_path_  = std::filesystem::temp_directory_path() / filename;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_          = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
        catalog_      = std::make_unique<Catalog>(bpm_.get());

        // Schema: id INTEGER (PK, not null), name VARCHAR(30) (nullable),
        // age INTEGER (nullable).
        users_schema_ = std::make_unique<Schema>(std::vector<Column>{
            Column("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true),
            Column("name", /*length=*/30, /*nullable=*/true, /*primary_key=*/false),
            Column("age", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false),
        });

        table_info_ = catalog_->create_table("users", *users_schema_);
        ASSERT_NE(table_info_, nullptr);

        TableHeap heap(bpm_.get(), table_info_->first_page_id);

        IndexInfo* idx = catalog_->create_index("idx_id", "users", "id");
        ASSERT_NE(idx, nullptr);

        // Insert 3 rows: (1, Alice, 30), (2, Bob, 25), (3, Carol, 35).
        insert_row(heap, idx, 1, "Alice", 30);
        insert_row(heap, idx, 2, "Bob", 25);
        insert_row(heap, idx, 3, "Carol", 35);

        ctx_ = std::make_unique<ExecutorContext>();
        ctx_->catalog = catalog_.get();
        ctx_->bpm     = bpm_.get();
    }

    void TearDown() override {
        ctx_.reset();
        table_info_ = nullptr;
        users_schema_.reset();
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Inserts one (id, name, age) row into the heap and backfills the
     *        index, mirroring what CreateIndexExecutor/InsertExecutor would
     *        eventually do, since both are being written in parallel.
     */
    void insert_row(TableHeap& heap, IndexInfo* idx, int32_t row_id,
                     const std::string& name, int32_t age) {
        RID rid;
        Tuple tuple({Value(row_id), Value(std::string(name)), Value(age)},
                    users_schema_.get());
        ASSERT_TRUE(heap.insert_tuple(tuple, &rid));
        ASSERT_TRUE(idx->index->insert(static_cast<int64_t>(row_id), rid));
    }

    /** @brief Builds `col op literal` as a BinaryExpr (unqualified column). */
    static std::unique_ptr<Expr> make_cmp(const std::string& col, BinaryOp op, Value v) {
        return std::make_unique<BinaryExpr>(
            std::make_unique<ColumnRefExpr>("", col), op,
            std::make_unique<LiteralExpr>(std::move(v)));
    }

    /** @brief Drains an executor's next() calls into a vector of Tuples. */
    static std::vector<Tuple> drain(Executor& exec) {
        std::vector<Tuple> rows;
        Tuple t;
        while (exec.next(&t)) {
            rows.push_back(t);
        }
        return rows;
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog> catalog_;
    std::unique_ptr<Schema> users_schema_;
    TableInfo* table_info_ = nullptr;
    std::unique_ptr<ExecutorContext> ctx_;
};

// ===========================================================================
// compare_values
// ===========================================================================

TEST(CompareValuesTest, EqualIntegers) {
    EXPECT_EQ(compare_values(Value(int32_t{5}), Value(int32_t{5})), 0);
}

TEST(CompareValuesTest, LessThanIntegers) {
    EXPECT_LT(compare_values(Value(int32_t{3}), Value(int32_t{5})), 0);
}

TEST(CompareValuesTest, GreaterThanIntegers) {
    EXPECT_GT(compare_values(Value(int32_t{9}), Value(int32_t{5})), 0);
}

TEST(CompareValuesTest, EqualVarchars) {
    EXPECT_EQ(compare_values(Value(std::string("abc")), Value(std::string("abc"))), 0);
}

TEST(CompareValuesTest, DifferentVarcharsLexicographic) {
    EXPECT_LT(compare_values(Value(std::string("abc")), Value(std::string("abd"))), 0);
    EXPECT_GT(compare_values(Value(std::string("b")), Value(std::string("a"))), 0);
}

TEST(CompareValuesTest, MixedNumericTypesCompareByValue) {
    // INTEGER vs DOUBLE: both numeric, widened to double for comparison.
    EXPECT_EQ(compare_values(Value(int32_t{10}), Value(double{10.0})), 0);
    EXPECT_LT(compare_values(Value(int32_t{5}), Value(double{5.5})), 0);
}

TEST(CompareValuesTest, VarcharVsNumericThrows) {
    EXPECT_THROW(compare_values(Value(std::string("5")), Value(int32_t{5})), ExecutionError);
}

// Phase 4c-2b: compare_values() now follows a NULLS-FIRST ordering instead
// of throwing on a NULL operand (see its docs in expr_evaluator.hpp) - this
// replaces the old NullOperandThrows test, which asserted the prior
// throw-on-NULL contract.
TEST(CompareValuesTest, BothNullCompareEqual) {
    EXPECT_EQ(compare_values(Value(), Value()), 0);
}

TEST(CompareValuesTest, NullSortsBeforeNonNull) {
    EXPECT_LT(compare_values(Value(), Value(int32_t{5})), 0);
}

TEST(CompareValuesTest, NonNullSortsAfterNull) {
    EXPECT_GT(compare_values(Value(int32_t{5}), Value()), 0);
}

TEST(CompareValuesTest, NonNullNonComparableStillThrows) {
    // Regression check: only the NULL branch changed - two non-null,
    // non-comparable values (VARCHAR vs INTEGER) must still throw.
    EXPECT_THROW(compare_values(Value(std::string("5")), Value(int32_t{5})), ExecutionError);
}

// ===========================================================================
// ExprEvaluator (standalone Tuple+Schema, no Catalog/TableHeap needed)
// ===========================================================================

namespace {

/** @brief Builds a 1-row (id, name, age) Schema+Tuple pair for evaluator tests. */
struct EvalFixtureRow {
    Schema schema;
    Tuple tuple;

    EvalFixtureRow()
        : schema(std::vector<Column>{
              Column("id", TypeId::INTEGER, false, true),
              Column("name", 30u, true, false),
              Column("age", TypeId::INTEGER, true, false),
          }),
          tuple({Value(int32_t{7}), Value(std::string("Dave")), Value(int32_t{40})}, &schema) {}
};

}  // namespace

TEST(ExprEvaluatorTest, LiteralReturnsUnchangedValue) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    LiteralExpr lit(Value(int32_t{99}));
    Value result = eval.evaluate(lit);

    EXPECT_EQ(result.get_integer(), 99);
}

TEST(ExprEvaluatorTest, ColumnRefReturnsRowValue) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    ColumnRefExpr col("", "age");
    Value result = eval.evaluate(col);

    EXPECT_EQ(result.get_integer(), 40);
}

TEST(ExprEvaluatorTest, ColumnRefNonexistentColumnThrows) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    ColumnRefExpr col("", "does_not_exist");
    EXPECT_THROW(eval.evaluate(col), ExecutionError);
}

TEST(ExprEvaluatorTest, ColumnRefWithNullContextThrows) {
    ExprEvaluator eval(nullptr, nullptr);

    ColumnRefExpr col("", "age");
    EXPECT_THROW(eval.evaluate(col), ExecutionError);
}

TEST(ExprEvaluatorTest, BinaryEqProducesCorrectBoolean) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    BinaryExpr eq_true(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Eq,
                        std::make_unique<LiteralExpr>(Value(int32_t{40})));
    EXPECT_TRUE(eval.evaluate(eq_true).get_boolean());

    BinaryExpr eq_false(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Eq,
                         std::make_unique<LiteralExpr>(Value(int32_t{1})));
    EXPECT_FALSE(eval.evaluate(eq_false).get_boolean());
}

TEST(ExprEvaluatorTest, BinaryNeqProducesCorrectBoolean) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    BinaryExpr neq(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Neq,
                    std::make_unique<LiteralExpr>(Value(int32_t{1})));
    EXPECT_TRUE(eval.evaluate(neq).get_boolean());
}

TEST(ExprEvaluatorTest, BinaryLtProducesCorrectBoolean) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    BinaryExpr lt(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Lt,
                   std::make_unique<LiteralExpr>(Value(int32_t{100})));
    EXPECT_TRUE(eval.evaluate(lt).get_boolean());
}

TEST(ExprEvaluatorTest, BinaryGtProducesCorrectBoolean) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    BinaryExpr gt(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Gt,
                   std::make_unique<LiteralExpr>(Value(int32_t{1})));
    EXPECT_TRUE(eval.evaluate(gt).get_boolean());
}

TEST(ExprEvaluatorTest, BinaryLeqGeqProduceCorrectBoolean) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    BinaryExpr leq(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Leq,
                    std::make_unique<LiteralExpr>(Value(int32_t{40})));
    EXPECT_TRUE(eval.evaluate(leq).get_boolean());

    BinaryExpr geq(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Geq,
                    std::make_unique<LiteralExpr>(Value(int32_t{40})));
    EXPECT_TRUE(eval.evaluate(geq).get_boolean());
}

TEST(ExprEvaluatorTest, BinaryAndCombinesBooleans) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    // (age > 1) AND (age < 100) -> true.
    BinaryExpr and_expr(
        std::make_unique<BinaryExpr>(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Gt,
                                      std::make_unique<LiteralExpr>(Value(int32_t{1}))),
        BinaryOp::And,
        std::make_unique<BinaryExpr>(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Lt,
                                      std::make_unique<LiteralExpr>(Value(int32_t{100}))));
    EXPECT_TRUE(eval.evaluate(and_expr).get_boolean());
}

TEST(ExprEvaluatorTest, BinaryOrCombinesBooleans) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    // (age > 1000) OR (age == 40) -> true.
    BinaryExpr or_expr(
        std::make_unique<BinaryExpr>(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Gt,
                                      std::make_unique<LiteralExpr>(Value(int32_t{1000}))),
        BinaryOp::Or,
        std::make_unique<BinaryExpr>(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Eq,
                                      std::make_unique<LiteralExpr>(Value(int32_t{40}))));
    EXPECT_TRUE(eval.evaluate(or_expr).get_boolean());
}

TEST(ExprEvaluatorTest, UnaryNotNegatesBoolean) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    UnaryExpr not_expr(
        UnaryOp::Not,
        std::make_unique<BinaryExpr>(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::Eq,
                                      std::make_unique<LiteralExpr>(Value(int32_t{1}))));
    EXPECT_TRUE(eval.evaluate(not_expr).get_boolean());
}

TEST(ExprEvaluatorTest, AndOnNonBooleanOperandThrows) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    // "age" evaluates to an INTEGER, not a boolean -> AND must throw.
    BinaryExpr bad_and(std::make_unique<ColumnRefExpr>("", "age"), BinaryOp::And,
                        std::make_unique<LiteralExpr>(Value(true)));
    EXPECT_THROW(eval.evaluate(bad_and), ExecutionError);
}

TEST(ExprEvaluatorTest, NotOnNonBooleanOperandThrows) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    UnaryExpr bad_not(UnaryOp::Not, std::make_unique<ColumnRefExpr>("", "age"));
    EXPECT_THROW(eval.evaluate(bad_not), ExecutionError);
}

// ===========================================================================
// is_true() (Phase 4c-2b)
// ===========================================================================

TEST(IsTrueTest, TrueBooleanIsTrue) {
    EXPECT_TRUE(is_true(Value(true)));
}

TEST(IsTrueTest, FalseBooleanIsNotTrue) {
    EXPECT_FALSE(is_true(Value(false)));
}

TEST(IsTrueTest, NullBooleanIsNotTrue) {
    // A default-constructed Value() is_null() with TypeId::INVALID - not
    // TypeId::BOOLEAN - but it must still come back false, not throw, since
    // is_true() is meant to be safe to call on any predicate result.
    EXPECT_FALSE(is_true(Value()));
}

TEST(IsTrueTest, NonBooleanValueIsNotTrue) {
    EXPECT_FALSE(is_true(Value(int32_t{1})));
}

// ===========================================================================
// Three-valued NULL logic in evaluate_binary()/evaluate_unary() (Phase 4c-2b)
// ===========================================================================

TEST(ExprEvaluatorTest, ComparisonWithNullOperandIsUnknownNotThrow) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    // NULL = 5 -> UNKNOWN (a NULL boolean Value), not a thrown exception.
    BinaryExpr eq(std::make_unique<LiteralExpr>(Value()), BinaryOp::Eq,
                  std::make_unique<LiteralExpr>(Value(int32_t{5})));
    Value eq_result = eval.evaluate(eq);
    EXPECT_TRUE(eq_result.is_null());

    BinaryExpr lt(std::make_unique<LiteralExpr>(Value()), BinaryOp::Lt,
                  std::make_unique<LiteralExpr>(Value(int32_t{5})));
    EXPECT_TRUE(eval.evaluate(lt).is_null());

    BinaryExpr gt(std::make_unique<LiteralExpr>(Value(int32_t{5})), BinaryOp::Gt,
                  std::make_unique<LiteralExpr>(Value()));
    EXPECT_TRUE(eval.evaluate(gt).is_null());

    BinaryExpr neq(std::make_unique<LiteralExpr>(Value()), BinaryOp::Neq,
                   std::make_unique<LiteralExpr>(Value()));
    EXPECT_TRUE(eval.evaluate(neq).is_null());
}

namespace {

/** @brief One operand of a three-valued AND/OR truth table case: TRUE, FALSE, or UNKNOWN (NULL). */
enum class Tri { True, False, Unknown };

/** @brief Builds a LiteralExpr Value for a Tri operand (NULL for Unknown). */
Value tri_to_value(Tri t) {
    switch (t) {
        case Tri::True:  return Value(true);
        case Tri::False: return Value(false);
        case Tri::Unknown: return Value();
    }
    return Value();
}

}  // namespace

/** @brief All 9 combinations of {TRUE, FALSE, UNKNOWN} x {TRUE, FALSE, UNKNOWN} for AND, per the SQL standard truth table. */
TEST(ExprEvaluatorTest, ThreeValuedAndTruthTable) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    struct Case { Tri left; Tri right; Tri expected; };
    const Case cases[] = {
        {Tri::True, Tri::True, Tri::True},
        {Tri::True, Tri::False, Tri::False},
        {Tri::True, Tri::Unknown, Tri::Unknown},
        {Tri::False, Tri::True, Tri::False},
        {Tri::False, Tri::False, Tri::False},
        {Tri::False, Tri::Unknown, Tri::False},
        {Tri::Unknown, Tri::True, Tri::Unknown},
        {Tri::Unknown, Tri::False, Tri::False},
        {Tri::Unknown, Tri::Unknown, Tri::Unknown},
    };

    for (const Case& c : cases) {
        BinaryExpr and_expr(std::make_unique<LiteralExpr>(tri_to_value(c.left)), BinaryOp::And,
                             std::make_unique<LiteralExpr>(tri_to_value(c.right)));
        Value result = eval.evaluate(and_expr);
        if (c.expected == Tri::Unknown) {
            EXPECT_TRUE(result.is_null());
        } else {
            ASSERT_FALSE(result.is_null());
            EXPECT_EQ(result.get_boolean(), c.expected == Tri::True);
        }
    }
}

/** @brief All 9 combinations of {TRUE, FALSE, UNKNOWN} x {TRUE, FALSE, UNKNOWN} for OR, per the SQL standard truth table. */
TEST(ExprEvaluatorTest, ThreeValuedOrTruthTable) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    struct Case { Tri left; Tri right; Tri expected; };
    const Case cases[] = {
        {Tri::True, Tri::True, Tri::True},
        {Tri::True, Tri::False, Tri::True},
        {Tri::True, Tri::Unknown, Tri::True},
        {Tri::False, Tri::True, Tri::True},
        {Tri::False, Tri::False, Tri::False},
        {Tri::False, Tri::Unknown, Tri::Unknown},
        {Tri::Unknown, Tri::True, Tri::True},
        {Tri::Unknown, Tri::False, Tri::Unknown},
        {Tri::Unknown, Tri::Unknown, Tri::Unknown},
    };

    for (const Case& c : cases) {
        BinaryExpr or_expr(std::make_unique<LiteralExpr>(tri_to_value(c.left)), BinaryOp::Or,
                            std::make_unique<LiteralExpr>(tri_to_value(c.right)));
        Value result = eval.evaluate(or_expr);
        if (c.expected == Tri::Unknown) {
            EXPECT_TRUE(result.is_null());
        } else {
            ASSERT_FALSE(result.is_null());
            EXPECT_EQ(result.get_boolean(), c.expected == Tri::True);
        }
    }
}

TEST(ExprEvaluatorTest, NotOfNullIsUnknown) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    UnaryExpr not_null(UnaryOp::Not, std::make_unique<LiteralExpr>(Value()));
    EXPECT_TRUE(eval.evaluate(not_null).is_null());
}

TEST(ExprEvaluatorTest, NotOfTrueAndFalseUnchanged) {
    EvalFixtureRow row;
    ExprEvaluator eval(&row.tuple, &row.schema);

    UnaryExpr not_true(UnaryOp::Not, std::make_unique<LiteralExpr>(Value(true)));
    Value r1 = eval.evaluate(not_true);
    ASSERT_FALSE(r1.is_null());
    EXPECT_FALSE(r1.get_boolean());

    UnaryExpr not_false(UnaryOp::Not, std::make_unique<LiteralExpr>(Value(false)));
    Value r2 = eval.evaluate(not_false);
    ASSERT_FALSE(r2.is_null());
    EXPECT_TRUE(r2.get_boolean());
}

// ===========================================================================
// SeqScanExecutor
// ===========================================================================

TEST_F(QueryExecutorTest, SeqScanNoPredicateReturnsAllRows) {
    SeqScanPlanNode plan(*users_schema_, "users");
    SeqScanExecutor exec(ctx_.get(), &plan);
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 3u);
}

TEST_F(QueryExecutorTest, SeqScanWithPredicateFiltersRows) {
    SeqScanPlanNode plan(*users_schema_, "users");
    plan.predicate = make_cmp("age", BinaryOp::Gt, Value(int32_t{28}));

    SeqScanExecutor exec(ctx_.get(), &plan);
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    // Alice (30) and Carol (35) match; Bob (25) does not.
    ASSERT_EQ(rows.size(), 2u);
    for (const Tuple& t : rows) {
        EXPECT_GT(t.get_value(users_schema_.get(), 2).get_integer(), 28);
    }
}

TEST_F(QueryExecutorTest, SeqScanNonexistentTableThrows) {
    SeqScanPlanNode plan(*users_schema_, "no_such_table");
    SeqScanExecutor exec(ctx_.get(), &plan);

    EXPECT_THROW(exec.init(), ExecutionError);
}

TEST_F(QueryExecutorTest, SeqScanOutputSchemaMatchesPlan) {
    SeqScanPlanNode plan(*users_schema_, "users");
    SeqScanExecutor exec(ctx_.get(), &plan);

    EXPECT_EQ(exec.output_schema().get_column_count(), plan.output_schema.get_column_count());
}

TEST_F(QueryExecutorTest, SeqScanNextAfterExhaustionKeepsReturningFalse) {
    SeqScanPlanNode plan(*users_schema_, "users");
    SeqScanExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple t;
    int produced = 0;
    while (exec.next(&t)) {
        ++produced;
    }
    EXPECT_EQ(produced, 3);

    // Calling next() repeatedly after exhaustion must keep returning false.
    EXPECT_FALSE(exec.next(&t));
    EXPECT_FALSE(exec.next(&t));
}

// ===========================================================================
// FilterExecutor
// ===========================================================================

TEST_F(QueryExecutorTest, FilterWrapsScanAndAppliesPredicate) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{28})));
    FilterExecutor exec(ctx_.get(), &filter_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 2u);
}

TEST_F(QueryExecutorTest, FilterMatchingZeroRowsReturnsNoRows) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{1000})));
    FilterExecutor exec(ctx_.get(), &filter_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_TRUE(rows.empty());
}

TEST_F(QueryExecutorTest, FilterMatchingAllRowsReturnsEveryRow) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{0})));
    FilterExecutor exec(ctx_.get(), &filter_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 3u);
}

/**
 * @brief Phase 4c-2b regression check: a WHERE clause that evaluates to
 *        UNKNOWN (not just FALSE) for some row correctly EXCLUDES that row,
 *        the same way a LEFT JOIN's NULL-filled column would be excluded by
 *        a later ON/WHERE comparison, instead of throwing or incorrectly
 *        including it.
 *
 * Adds a 4th row (id=4, name=Dave, age=NULL) directly via TableHeap. "age >
 * 0" evaluates to UNKNOWN for that row (NULL > 0 is UNKNOWN, not FALSE -
 * see evaluate_binary()'s docs), which FilterExecutor must still treat as
 * "exclude" via is_true().
 */
TEST_F(QueryExecutorTest, FilterExcludesRowWhenPredicateIsUnknownNotJustFalse) {
    TableHeap heap(bpm_.get(), table_info_->first_page_id);
    RID rid;
    Tuple null_age_tuple({Value(int32_t{4}), Value(std::string("Dave")), Value()}, users_schema_.get());
    ASSERT_TRUE(heap.insert_tuple(null_age_tuple, &rid));

    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{0})));
    FilterExecutor exec(ctx_.get(), &filter_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    // Alice (30), Bob (25), Carol (35) pass; Dave (NULL age) does not -
    // excluded for evaluating to UNKNOWN, not because it was FALSE.
    EXPECT_EQ(rows.size(), 3u);
    for (const Tuple& t : rows) {
        EXPECT_NE(t.get_value(users_schema_.get(), 1).get_varchar(), "Dave");
    }
}

// ===========================================================================
// ProjectionExecutor
// ===========================================================================

TEST_F(QueryExecutorTest, ProjectionSingleColumnNameOnly) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    Schema proj_schema(std::vector<Column>{
        Column("name", 30u, true, false),
    });
    ProjectionPlanNode proj_plan(proj_schema, std::vector<std::string>{"name"});
    ProjectionExecutor exec(ctx_.get(), &proj_plan, std::move(scan));
    exec.init();

    ASSERT_EQ(exec.output_schema().get_column_count(), 1u);

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 3u);

    std::vector<std::string> names;
    for (const Tuple& t : rows) {
        names.push_back(t.get_value(&exec.output_schema(), 0).get_varchar());
    }
    EXPECT_NE(std::find(names.begin(), names.end(), "Alice"), names.end());
    EXPECT_NE(std::find(names.begin(), names.end(), "Bob"), names.end());
    EXPECT_NE(std::find(names.begin(), names.end(), "Carol"), names.end());
}

TEST_F(QueryExecutorTest, ProjectionReorderedColumnsMatchProjectionOrder) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    // Project {"id", "age"} — 2 of 3 table columns, table order is
    // (id, name, age), so this also drops "name" from the middle.
    Schema proj_schema(std::vector<Column>{
        Column("id", TypeId::INTEGER, false, true),
        Column("age", TypeId::INTEGER, true, false),
    });
    ProjectionPlanNode proj_plan(proj_schema, std::vector<std::string>{"id", "age"});
    ProjectionExecutor exec(ctx_.get(), &proj_plan, std::move(scan));
    exec.init();

    ASSERT_EQ(exec.output_schema().get_column_count(), 2u);

    Tuple t;
    ASSERT_TRUE(exec.next(&t));
    // Column 0 of the projected row must be "id" (int), column 1 "age" (int) —
    // matches projection order, not the table's original (id, name, age) layout.
    EXPECT_EQ(exec.output_schema().get_column(0).name, "id");
    EXPECT_EQ(exec.output_schema().get_column(1).name, "age");
}

TEST_F(QueryExecutorTest, ProjectionAllThreeRowsProduced) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    Schema proj_schema(std::vector<Column>{Column("name", 30u, true, false)});
    ProjectionPlanNode proj_plan(proj_schema, std::vector<std::string>{"name"});
    ProjectionExecutor exec(ctx_.get(), &proj_plan, std::move(scan));
    exec.init();

    EXPECT_EQ(drain(exec).size(), 3u);
}

TEST_F(QueryExecutorTest, ProjectionOutputSchemaMatchesProjectedColumns) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    Schema proj_schema(std::vector<Column>{
        Column("age", TypeId::INTEGER, true, false),
        Column("name", 30u, true, false),
    });
    ProjectionPlanNode proj_plan(proj_schema, std::vector<std::string>{"age", "name"});
    ProjectionExecutor exec(ctx_.get(), &proj_plan, std::move(scan));

    EXPECT_EQ(exec.output_schema().get_column_count(), 2u);
    EXPECT_EQ(exec.output_schema().get_column(0).name, "age");
    EXPECT_EQ(exec.output_schema().get_column(1).name, "name");
}

// ===========================================================================
// SortExecutor
// ===========================================================================

TEST_F(QueryExecutorTest, SortByAgeAscending) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    SortPlanNode sort_plan(*users_schema_, std::vector<OrderByClause>{{"", "age", /*ascending=*/true}});
    SortExecutor exec(ctx_.get(), &sort_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 3u);
    // Expected ascending order: Bob(25), Alice(30), Carol(35).
    EXPECT_EQ(rows[0].get_value(users_schema_.get(), 2).get_integer(), 25);
    EXPECT_EQ(rows[1].get_value(users_schema_.get(), 2).get_integer(), 30);
    EXPECT_EQ(rows[2].get_value(users_schema_.get(), 2).get_integer(), 35);
}

TEST_F(QueryExecutorTest, SortByAgeDescending) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    SortPlanNode sort_plan(*users_schema_, std::vector<OrderByClause>{{"", "age", /*ascending=*/false}});
    SortExecutor exec(ctx_.get(), &sort_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 3u);
    // Expected descending order: Carol(35), Alice(30), Bob(25).
    EXPECT_EQ(rows[0].get_value(users_schema_.get(), 2).get_integer(), 35);
    EXPECT_EQ(rows[1].get_value(users_schema_.get(), 2).get_integer(), 30);
    EXPECT_EQ(rows[2].get_value(users_schema_.get(), 2).get_integer(), 25);
}

TEST_F(QueryExecutorTest, SortOutputSchemaMatchesChild) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    SortPlanNode sort_plan(*users_schema_, std::vector<OrderByClause>{{"", "id", true}});
    SortExecutor exec(ctx_.get(), &sort_plan, std::move(scan));

    EXPECT_EQ(exec.output_schema().get_column_count(), users_schema_->get_column_count());
}

TEST_F(QueryExecutorTest, SortProducesAllRowsEvenAfterFullExhaustion) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    SortPlanNode sort_plan(*users_schema_, std::vector<OrderByClause>{{"", "id", true}});
    SortExecutor exec(ctx_.get(), &sort_plan, std::move(scan));
    exec.init();

    Tuple t;
    int count = 0;
    while (exec.next(&t)) {
        ++count;
    }
    EXPECT_EQ(count, 3);
    // Exhausted: further calls must return false, not crash.
    EXPECT_FALSE(exec.next(&t));
}

// ===========================================================================
// IndexScanExecutor
// ===========================================================================

TEST_F(QueryExecutorTest, IndexScanEqualityFindsExactRow) {
    IndexScanPlanNode plan(*users_schema_, "users", "idx_id");
    plan.key_predicate = make_cmp("id", BinaryOp::Eq, Value(int32_t{2}));

    IndexScanExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple t;
    ASSERT_TRUE(exec.next(&t));
    EXPECT_EQ(t.get_value(users_schema_.get(), 1).get_varchar(), "Bob");
    EXPECT_FALSE(exec.next(&t));
}

TEST_F(QueryExecutorTest, IndexScanMissingKeyReturnsNoRows) {
    IndexScanPlanNode plan(*users_schema_, "users", "idx_id");
    plan.key_predicate = make_cmp("id", BinaryOp::Eq, Value(int32_t{999}));

    IndexScanExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple t;
    EXPECT_FALSE(exec.next(&t));
}

TEST_F(QueryExecutorTest, IndexScanOutputSchemaMatchesTable) {
    IndexScanPlanNode plan(*users_schema_, "users", "idx_id");
    plan.key_predicate = make_cmp("id", BinaryOp::Eq, Value(int32_t{1}));

    IndexScanExecutor exec(ctx_.get(), &plan);
    EXPECT_EQ(exec.output_schema().get_column_count(), users_schema_->get_column_count());
}

// ===========================================================================
// LimitExecutor
// ===========================================================================

TEST_F(QueryExecutorTest, LimitTwoOffsetNoneReturnsExactlyTwoRows) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    LimitPlanNode limit_plan(*users_schema_, /*lim=*/2, /*off=*/-1);
    LimitExecutor exec(ctx_.get(), &limit_plan, std::move(scan));
    exec.init();

    EXPECT_EQ(drain(exec).size(), 2u);
}

TEST_F(QueryExecutorTest, LimitNoneOffsetOneSkipsFirstRow) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    LimitPlanNode limit_plan(*users_schema_, /*lim=*/-1, /*off=*/1);
    LimitExecutor exec(ctx_.get(), &limit_plan, std::move(scan));
    exec.init();

    // 3 total rows, skip 1 -> 2 remain.
    EXPECT_EQ(drain(exec).size(), 2u);
}

TEST_F(QueryExecutorTest, LimitOneOffsetOneReturnsExactlyOneRowSkippingFirst) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    LimitPlanNode limit_plan(*users_schema_, /*lim=*/1, /*off=*/1);
    LimitExecutor exec(ctx_.get(), &limit_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 1u);
}

TEST_F(QueryExecutorTest, LimitZeroReturnsZeroRowsImmediately) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    LimitPlanNode limit_plan(*users_schema_, /*lim=*/0, /*off=*/-1);
    LimitExecutor exec(ctx_.get(), &limit_plan, std::move(scan));
    exec.init();

    Tuple t;
    // limit == 0: next() must immediately return false, no crash.
    EXPECT_FALSE(exec.next(&t));
}

// ===========================================================================
// AggregateExecutor
//
// Fixture rows: (id=1, name=Alice, age=30), (id=2, name=Bob, age=25),
// (id=3, name=Carol, age=35) - so age values are {30, 25, 35}: sum=90,
// avg=30.0, min=25, max=35.
// ===========================================================================

namespace {

/** @brief Builds a COUNT(*) AggregateSpec with display_name "COUNT(*)". */
AggregateSpec make_count_star_spec() {
    AggregateSpec spec;
    spec.func = AggregateFunc::Count;
    spec.is_count_star = true;
    spec.distinct = false;
    spec.argument = nullptr;
    spec.display_name = "COUNT(*)";
    return spec;
}

/** @brief Builds a FUNC(col) or FUNC(DISTINCT col) AggregateSpec over an unqualified column name. */
AggregateSpec make_col_spec(AggregateFunc func, const std::string& col, bool distinct = false) {
    AggregateSpec spec;
    spec.func = func;
    spec.is_count_star = false;
    spec.distinct = distinct;
    spec.argument = std::make_unique<ColumnRefExpr>("", col);
    spec.display_name = "SPEC";  // cosmetic only; not asserted on in these tests
    return spec;
}

}  // namespace

TEST_F(QueryExecutorTest, CountStarOnFullTableReturnsRowCount) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_count_star_spec());
    Schema out_schema(std::vector<Column>{Column("COUNT(*)", TypeId::BIGINT, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&exec.output_schema(), 0).get_bigint(), 3);
}

TEST_F(QueryExecutorTest, CountStarWithWhereReflectsOnlyMatchingRows) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    // Only Alice (30) and Carol (35) satisfy age > 28.
    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{28})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<AggregateSpec> specs;
    specs.push_back(make_count_star_spec());
    Schema out_schema(std::vector<Column>{Column("COUNT(*)", TypeId::BIGINT, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(filter));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&exec.output_schema(), 0).get_bigint(), 2);
}

TEST_F(QueryExecutorTest, SumAvgMinMaxOverAgeColumn) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Sum, "age"));
    specs.push_back(make_col_spec(AggregateFunc::Avg, "age"));
    specs.push_back(make_col_spec(AggregateFunc::Min, "age"));
    specs.push_back(make_col_spec(AggregateFunc::Max, "age"));

    // age is INTEGER -> SUM widens to BIGINT; AVG is always DOUBLE; MIN/MAX
    // keep the argument's own type (INTEGER), matching Planner's rules.
    Schema out_schema(std::vector<Column>{
        Column("SUM", TypeId::BIGINT, true, false),
        Column("AVG", TypeId::DOUBLE, true, false),
        Column("MIN", TypeId::INTEGER, true, false),
        Column("MAX", TypeId::INTEGER, true, false),
    });
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    const Schema& out = exec.output_schema();

    // age values: {30, 25, 35} -> sum=90, avg=30.0, min=25, max=35.
    EXPECT_EQ(rows[0].get_value(&out, 0).get_bigint(), 90);
    EXPECT_DOUBLE_EQ(rows[0].get_value(&out, 1).get_double(), 30.0);
    EXPECT_EQ(rows[0].get_value(&out, 2).get_integer(), 25);
    EXPECT_EQ(rows[0].get_value(&out, 3).get_integer(), 35);
}

/**
 * @brief Phase 4c-2b: a row whose aggregate argument is NULL is skipped by
 *        COUNT(col)/SUM/AVG/MIN/MAX alike, but NOT by COUNT(*) - which keeps
 *        counting every row regardless of any NULL column.
 *
 * Adds a 4th row (id=4, name=Dave, age=NULL) to the fixture's 3 existing
 * rows (ages {30, 25, 35}), directly via TableHeap (bypassing InsertExecutor,
 * mirroring CountDistinctCountsUniqueValuesNotRows's own pattern below) so
 * the NULL genuinely survives a Tuple round-trip (see the storage layer's
 * NULL bitmap fix this phase builds on).
 */
TEST_F(QueryExecutorTest, AggregatesSkipNullInputRowsExceptCountStar) {
    TableHeap heap(bpm_.get(), table_info_->first_page_id);
    RID rid;
    Tuple null_age_tuple({Value(int32_t{4}), Value(std::string("Dave")), Value()}, users_schema_.get());
    ASSERT_TRUE(heap.insert_tuple(null_age_tuple, &rid));

    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_count_star_spec());
    specs.push_back(make_col_spec(AggregateFunc::Count, "age"));
    specs.push_back(make_col_spec(AggregateFunc::Sum, "age"));
    specs.push_back(make_col_spec(AggregateFunc::Avg, "age"));
    specs.push_back(make_col_spec(AggregateFunc::Min, "age"));
    specs.push_back(make_col_spec(AggregateFunc::Max, "age"));

    Schema out_schema(std::vector<Column>{
        Column("COUNT(*)", TypeId::BIGINT, true, false),
        Column("COUNT(age)", TypeId::BIGINT, true, false),
        Column("SUM", TypeId::BIGINT, true, false),
        Column("AVG", TypeId::DOUBLE, true, false),
        Column("MIN", TypeId::INTEGER, true, false),
        Column("MAX", TypeId::INTEGER, true, false),
    });
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    const Schema& out = exec.output_schema();

    // 4 rows total (the NULL-age row included), but only 3 have a non-null
    // age: {30, 25, 35} -> sum=90, avg=30.0, min=25, max=35 - identical to
    // SumAvgMinMaxOverAgeColumn's result, as if the NULL row were never
    // there for every function except COUNT(*).
    EXPECT_EQ(rows[0].get_value(&out, 0).get_bigint(), 4);   // COUNT(*) counts every row.
    EXPECT_EQ(rows[0].get_value(&out, 1).get_bigint(), 3);   // COUNT(age) skips the NULL row.
    EXPECT_EQ(rows[0].get_value(&out, 2).get_bigint(), 90);
    EXPECT_DOUBLE_EQ(rows[0].get_value(&out, 3).get_double(), 30.0);
    EXPECT_EQ(rows[0].get_value(&out, 4).get_integer(), 25);
    EXPECT_EQ(rows[0].get_value(&out, 5).get_integer(), 35);
}

TEST_F(QueryExecutorTest, CountDistinctCountsUniqueValuesNotRows) {
    // Insert a 4th row with a duplicate age (30, same as Alice) so the
    // table has a genuine duplicate to deduplicate against: ages become
    // {30, 25, 35, 30} - 3 distinct values, 4 total rows.
    TableHeap heap(bpm_.get(), table_info_->first_page_id);
    RID rid;
    Tuple dup_tuple({Value(int32_t{4}), Value(std::string("Dave")), Value(int32_t{30})}, users_schema_.get());
    ASSERT_TRUE(heap.insert_tuple(dup_tuple, &rid));

    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Count, "age", /*distinct=*/true));
    Schema out_schema(std::vector<Column>{Column("COUNT(DISTINCT age)", TypeId::BIGINT, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    // 4 rows total, but only 3 distinct age values (30, 25, 35).
    EXPECT_EQ(rows[0].get_value(&exec.output_schema(), 0).get_bigint(), 3);
}

TEST_F(QueryExecutorTest, SumAndCountOnEmptyResultSetYieldZero) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    // No row has age > 1000, so the Filter passes zero rows to the Aggregate.
    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{1000})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Sum, "age"));
    specs.push_back(make_count_star_spec());
    Schema out_schema(std::vector<Column>{
        Column("SUM(age)", TypeId::BIGINT, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(filter));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    const Schema& out = exec.output_schema();
    EXPECT_EQ(rows[0].get_value(&out, 0).get_bigint(), 0);
    EXPECT_EQ(rows[0].get_value(&out, 1).get_bigint(), 0);
}

TEST_F(QueryExecutorTest, AvgOnEmptyResultSetThrows) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{1000})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Avg, "age"));
    Schema out_schema(std::vector<Column>{Column("AVG(age)", TypeId::DOUBLE, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(filter));
    EXPECT_THROW(exec.init(), ExecutionError);
}

TEST_F(QueryExecutorTest, MinOnEmptyResultSetThrows) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{1000})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Min, "age"));
    Schema out_schema(std::vector<Column>{Column("MIN(age)", TypeId::INTEGER, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(filter));
    EXPECT_THROW(exec.init(), ExecutionError);
}

TEST_F(QueryExecutorTest, MaxOnEmptyResultSetThrows) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*users_schema_, make_cmp("age", BinaryOp::Gt, Value(int32_t{1000})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Max, "age"));
    Schema out_schema(std::vector<Column>{Column("MAX(age)", TypeId::INTEGER, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(filter));
    EXPECT_THROW(exec.init(), ExecutionError);
}

TEST_F(QueryExecutorTest, SumOverDoubleColumnYieldsDoubleResult) {
    // Build a separate table with a DOUBLE column, since "users" has none.
    Schema scores_schema(std::vector<Column>{
        Column("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true),
        Column("score", TypeId::DOUBLE, /*nullable=*/true, /*primary_key=*/false),
    });
    TableInfo* scores_info = catalog_->create_table("scores", scores_schema);
    ASSERT_NE(scores_info, nullptr);

    TableHeap heap(bpm_.get(), scores_info->first_page_id);
    RID rid;
    Tuple t1({Value(int32_t{1}), Value(double{1.5})}, &scores_schema);
    Tuple t2({Value(int32_t{2}), Value(double{2.5})}, &scores_schema);
    ASSERT_TRUE(heap.insert_tuple(t1, &rid));
    ASSERT_TRUE(heap.insert_tuple(t2, &rid));

    SeqScanPlanNode scan_plan(scores_schema, "scores");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Sum, "score"));
    Schema out_schema(std::vector<Column>{Column("SUM(score)", TypeId::DOUBLE, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_DOUBLE_EQ(rows[0].get_value(&exec.output_schema(), 0).get_double(), 4.0);
}

TEST_F(QueryExecutorTest, MaxWithWhereCombinesFilterAndAggregateCorrectly) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    // WHERE id = 1 leaves only Alice (age 30) - MAX(age) over that single
    // row must be 30, proving the WHERE + aggregate combination resolves
    // the correct column end to end.
    FilterPlanNode filter_plan(*users_schema_, make_cmp("id", BinaryOp::Eq, Value(int32_t{1})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Max, "age"));
    Schema out_schema(std::vector<Column>{Column("MAX(age)", TypeId::INTEGER, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(filter));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&exec.output_schema(), 0).get_integer(), 30);
}

TEST_F(QueryExecutorTest, AggregateNextAfterExhaustionKeepsReturningFalse) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_count_star_spec());
    Schema out_schema(std::vector<Column>{Column("COUNT(*)", TypeId::BIGINT, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    Tuple t;
    EXPECT_TRUE(exec.next(&t));
    EXPECT_FALSE(exec.next(&t));
    EXPECT_FALSE(exec.next(&t));
}

// ===========================================================================
// AggregateExecutor HAVING
//
// Fixture rows unchanged: ages {30, 25, 35} -> COUNT(*) = 3.
// ===========================================================================

namespace {

/** @brief Builds `COUNT(*) op literal` as a BinaryExpr whose left side is an AggregateExpr. */
std::unique_ptr<BinaryExpr> make_having_count_star_cmp(BinaryOp op, int64_t literal) {
    auto count_star = std::make_unique<AggregateExpr>(AggregateFunc::Count, /*count_star=*/true,
                                                        /*dist=*/false, nullptr);
    return std::make_unique<BinaryExpr>(std::move(count_star), op,
                                         std::make_unique<LiteralExpr>(Value(literal, TypeId::BIGINT)));
}

}  // namespace

TEST_F(QueryExecutorTest, WholeTableHavingTrueProducesOneRow) {
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_count_star_spec());
    Schema out_schema(std::vector<Column>{Column("COUNT(*)", TypeId::BIGINT, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    // HAVING COUNT(*) > 1 - true, since there are 3 rows.
    auto having_bin = make_having_count_star_cmp(BinaryOp::Gt, 1);
    agg_plan.having_predicate = std::move(having_bin);
    AggregateSpec having_spec = make_count_star_spec();
    agg_plan.having_aggregates.push_back(std::move(having_spec));
    agg_plan.having_aggregate_nodes.push_back(
        static_cast<const AggregateExpr*>(static_cast<BinaryExpr*>(agg_plan.having_predicate.get())->left.get()));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&exec.output_schema(), 0).get_bigint(), 3);
}

TEST_F(QueryExecutorTest, WholeTableHavingFalseProducesZeroRows) {
    // This is the key semantic: HAVING false on a whole-table aggregate
    // query yields ZERO rows, not a row with some fallback value.
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_count_star_spec());
    Schema out_schema(std::vector<Column>{Column("COUNT(*)", TypeId::BIGINT, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    // HAVING COUNT(*) > 100 - false, since there are only 3 rows.
    auto having_bin = make_having_count_star_cmp(BinaryOp::Gt, 100);
    agg_plan.having_predicate = std::move(having_bin);
    AggregateSpec having_spec = make_count_star_spec();
    agg_plan.having_aggregates.push_back(std::move(having_spec));
    agg_plan.having_aggregate_nodes.push_back(
        static_cast<const AggregateExpr*>(static_cast<BinaryExpr*>(agg_plan.having_predicate.get())->left.get()));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 0u);

    Tuple t;
    EXPECT_FALSE(exec.next(&t));
}

TEST_F(QueryExecutorTest, HavingReferencingAggregateNotInSelectListStillFilters) {
    // SELECT SUM(age) ... HAVING COUNT(*) > 100 - COUNT(*) is never
    // projected (output_schema has only SUM(age)), but having_aggregates
    // must still be computed and used to filter. Since COUNT(*) (3) is not
    // > 100, this must produce zero rows.
    SeqScanPlanNode scan_plan(*users_schema_, "users");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<AggregateSpec> specs;
    specs.push_back(make_col_spec(AggregateFunc::Sum, "age"));
    Schema out_schema(std::vector<Column>{Column("SUM(age)", TypeId::BIGINT, true, false)});
    AggregatePlanNode agg_plan(std::move(out_schema), std::move(specs));

    auto having_bin = make_having_count_star_cmp(BinaryOp::Gt, 100);
    agg_plan.having_predicate = std::move(having_bin);
    AggregateSpec having_spec = make_count_star_spec();
    agg_plan.having_aggregates.push_back(std::move(having_spec));
    agg_plan.having_aggregate_nodes.push_back(
        static_cast<const AggregateExpr*>(static_cast<BinaryExpr*>(agg_plan.having_predicate.get())->left.get()));

    AggregateExecutor exec(ctx_.get(), &agg_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 0u);

    // Verify the output schema/column set has exactly one column
    // (SUM(age)) - COUNT(*) is never exposed in the output.
    EXPECT_EQ(exec.output_schema().get_column_count(), 1u);
    EXPECT_EQ(exec.output_schema().get_column(0).name, "SUM(age)");
}

// ===========================================================================
// GroupAggregateExecutor
//
// A separate "emp" table (dept, region, salary, role) is built per-test via
// the make_emp_table() helper below, since "users" has no columns suited to
// grouping. Standard fixture data (see make_emp_table()'s own docs):
//   (Engineering, North, 1000, Eng), (Engineering, North, 2000, Mgr),
//   (Sales,       North, 1500, Eng), (Sales,       South, 1500, Eng)
// so dept={Engineering: 2 rows, Sales: 2 rows}, region x dept has 3 distinct
// combinations (Engineering/North, Sales/North, Sales/South), and "Eng"
// appears as a role in both dept groups (for per-group DISTINCT scoping).
// ===========================================================================

namespace {

/** @brief Builds a GroupSelectItem for a plain group-by column. */
GroupSelectItem make_group_column_item(const std::string& col) {
    GroupSelectItem item;
    item.is_aggregate = false;
    item.column_name = col;
    return item;
}

/** @brief Builds a GroupSelectItem wrapping a COUNT(*) AggregateSpec. */
GroupSelectItem make_group_count_star_item() {
    GroupSelectItem item;
    item.is_aggregate = true;
    item.aggregate = make_count_star_spec();
    return item;
}

/** @brief Builds a GroupSelectItem wrapping a FUNC(col)/FUNC(DISTINCT col) AggregateSpec. */
GroupSelectItem make_group_agg_item(AggregateFunc func, const std::string& col, bool distinct = false) {
    GroupSelectItem item;
    item.is_aggregate = true;
    item.aggregate = make_col_spec(func, col, distinct);
    return item;
}

}  // namespace

/**
 * @brief Extension of QueryExecutorTest adding a second "emp" table with
 *        columns suited to GROUP BY: dept (VARCHAR), region (VARCHAR),
 *        salary (INTEGER), role (VARCHAR).
 *
 * Reuses the same Catalog/BufferPoolManager the base fixture already set
 * up (SetUp() runs first), so "users" and "emp" coexist in one Catalog
 * exactly like a real multi-table database would.
 */
class GroupAggregateExecutorTest : public QueryExecutorTest {
protected:
    void SetUp() override {
        QueryExecutorTest::SetUp();

        emp_schema_ = std::make_unique<Schema>(std::vector<Column>{
            Column("dept", /*length=*/20, /*nullable=*/true, /*primary_key=*/false),
            Column("region", /*length=*/20, /*nullable=*/true, /*primary_key=*/false),
            Column("salary", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false),
            Column("role", /*length=*/20, /*nullable=*/true, /*primary_key=*/false),
        });
        emp_info_ = catalog_->create_table("emp", *emp_schema_);
        ASSERT_NE(emp_info_, nullptr);

        TableHeap heap(bpm_.get(), emp_info_->first_page_id);
        insert_emp_row(heap, "Engineering", "North", 1000, "Eng");
        insert_emp_row(heap, "Engineering", "North", 2000, "Mgr");
        insert_emp_row(heap, "Sales", "North", 1500, "Eng");
        insert_emp_row(heap, "Sales", "South", 1500, "Eng");
    }

    void TearDown() override {
        emp_info_ = nullptr;
        emp_schema_.reset();
        QueryExecutorTest::TearDown();
    }

    void insert_emp_row(TableHeap& heap, const std::string& dept, const std::string& region, int32_t salary,
                         const std::string& role) {
        RID rid;
        Tuple tuple({Value(std::string(dept)), Value(std::string(region)), Value(salary), Value(std::string(role))},
                    emp_schema_.get());
        ASSERT_TRUE(heap.insert_tuple(tuple, &rid));
    }

    /** @brief Finds a result row by its "dept" column value (column index 0 in the group's output). */
    static const Tuple* find_row_by_first_column(const std::vector<Tuple>& rows, const Schema& schema,
                                                  const std::string& value) {
        for (const Tuple& row : rows) {
            if (row.get_value(&schema, 0).get_varchar() == value) {
                return &row;
            }
        }
        return nullptr;
    }

    std::unique_ptr<Schema> emp_schema_;
    TableInfo* emp_info_ = nullptr;
};

TEST_F(GroupAggregateExecutorTest, GroupByDeptCountStarOneRowPerGroup) {
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 2u);

    const Tuple* eng = find_row_by_first_column(rows, out_schema, "Engineering");
    const Tuple* sales = find_row_by_first_column(rows, out_schema, "Sales");
    ASSERT_NE(eng, nullptr);
    ASSERT_NE(sales, nullptr);
    EXPECT_EQ(eng->get_value(&out_schema, 1).get_bigint(), 2);
    EXPECT_EQ(sales->get_value(&out_schema, 1).get_bigint(), 2);
}

TEST_F(GroupAggregateExecutorTest, GroupByCountStarThenDeptOutputColumnOrderMatchesSelectList) {
    // SELECT COUNT(*), dept ... - output column order must be COUNT(*) then
    // dept, proving the executor reads select_items strictly in order
    // regardless of how it internally tracks aggregates vs. plain columns.
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_count_star_item());
    items.push_back(make_group_column_item("dept"));
    Schema out_schema(std::vector<Column>{
        Column("COUNT(*)", TypeId::BIGINT, true, false),
        Column("dept", /*length=*/20, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 2u);

    // Verify output Schema's own column order, not just values.
    EXPECT_EQ(exec.output_schema().get_column(0).name, "COUNT(*)");
    EXPECT_EQ(exec.output_schema().get_column(1).name, "dept");

    for (const Tuple& row : rows) {
        int64_t count = row.get_value(&out_schema, 0).get_bigint();
        std::string dept = row.get_value(&out_schema, 1).get_varchar();
        EXPECT_EQ(count, 2);
        EXPECT_TRUE(dept == "Engineering" || dept == "Sales");
    }
}

TEST_F(GroupAggregateExecutorTest, GroupBySumAvgMinMaxOverSalaryPerDept) {
    // Engineering salaries: {1000, 2000} -> sum=3000, avg=1500, min=1000, max=2000.
    // Sales salaries: {1500, 1500} -> sum=3000, avg=1500, min=1500, max=1500.
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_agg_item(AggregateFunc::Sum, "salary"));
    items.push_back(make_group_agg_item(AggregateFunc::Avg, "salary"));
    items.push_back(make_group_agg_item(AggregateFunc::Min, "salary"));
    items.push_back(make_group_agg_item(AggregateFunc::Max, "salary"));
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("SUM", TypeId::BIGINT, true, false),
        Column("AVG", TypeId::DOUBLE, true, false),
        Column("MIN", TypeId::INTEGER, true, false),
        Column("MAX", TypeId::INTEGER, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 2u);

    const Tuple* eng = find_row_by_first_column(rows, out_schema, "Engineering");
    ASSERT_NE(eng, nullptr);
    EXPECT_EQ(eng->get_value(&out_schema, 1).get_bigint(), 3000);
    EXPECT_DOUBLE_EQ(eng->get_value(&out_schema, 2).get_double(), 1500.0);
    EXPECT_EQ(eng->get_value(&out_schema, 3).get_integer(), 1000);
    EXPECT_EQ(eng->get_value(&out_schema, 4).get_integer(), 2000);

    const Tuple* sales = find_row_by_first_column(rows, out_schema, "Sales");
    ASSERT_NE(sales, nullptr);
    EXPECT_EQ(sales->get_value(&out_schema, 1).get_bigint(), 3000);
    EXPECT_DOUBLE_EQ(sales->get_value(&out_schema, 2).get_double(), 1500.0);
    EXPECT_EQ(sales->get_value(&out_schema, 3).get_integer(), 1500);
    EXPECT_EQ(sales->get_value(&out_schema, 4).get_integer(), 1500);
}

TEST_F(GroupAggregateExecutorTest, GroupByCountDistinctRoleIsScopedPerGroupNotGlobally) {
    // "Eng" appears as a role in BOTH dept groups (Engineering and Sales).
    // Per-group DISTINCT must count it once in EACH group, not deduplicate
    // it globally across groups - Engineering roles {Eng, Mgr} -> 2 distinct;
    // Sales roles {Eng, Eng} -> 1 distinct.
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_agg_item(AggregateFunc::Count, "role", /*distinct=*/true));
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(DISTINCT role)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 2u);

    const Tuple* eng = find_row_by_first_column(rows, out_schema, "Engineering");
    const Tuple* sales = find_row_by_first_column(rows, out_schema, "Sales");
    ASSERT_NE(eng, nullptr);
    ASSERT_NE(sales, nullptr);
    EXPECT_EQ(eng->get_value(&out_schema, 1).get_bigint(), 2);
    EXPECT_EQ(sales->get_value(&out_schema, 1).get_bigint(), 1);
}

TEST_F(GroupAggregateExecutorTest, GroupByWithFilterBeneathReflectsOnlyFilteredRows) {
    // WHERE salary > 1000 excludes the Engineering/1000/Eng row, leaving
    // Engineering with just 1 row (the Mgr/2000 one) and Sales with 2.
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*emp_schema_, make_cmp("salary", BinaryOp::Gt, Value(int32_t{1000})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(filter));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 2u);

    const Tuple* eng = find_row_by_first_column(rows, out_schema, "Engineering");
    const Tuple* sales = find_row_by_first_column(rows, out_schema, "Sales");
    ASSERT_NE(eng, nullptr);
    ASSERT_NE(sales, nullptr);
    EXPECT_EQ(eng->get_value(&out_schema, 1).get_bigint(), 1);
    EXPECT_EQ(sales->get_value(&out_schema, 1).get_bigint(), 2);
}

TEST_F(GroupAggregateExecutorTest, GroupByMultiColumnRegionAndDeptProducesSeparateGroups) {
    // Sales/North and Sales/South must be separate groups even though both
    // share dept="Sales" - proving multi-column grouping distinguishes rows
    // that agree on one key but differ on another.
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("region"));
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("region", /*length=*/20, true, false),
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"region", "dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    // 3 distinct (region, dept) combinations: (North, Engineering),
    // (North, Sales), (South, Sales).
    ASSERT_EQ(rows.size(), 3u);

    int64_t total = 0;
    for (const Tuple& row : rows) {
        total += row.get_value(&out_schema, 2).get_bigint();
    }
    EXPECT_EQ(total, 4);
}

TEST_F(GroupAggregateExecutorTest, GroupByWithFilterExcludingAllRowsReturnsZeroRows) {
    // WHERE salary > 999999 matches nothing, so the Filter passes zero rows
    // to GroupAggregateExecutor - zero groups are ever created, so next()
    // must return false immediately, NOT one row with a 0 count (the key
    // semantic difference from AggregateExecutor's always-one-row
    // behavior over a whole-table aggregate).
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*emp_schema_, make_cmp("salary", BinaryOp::Gt, Value(int32_t{999999})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(filter));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 0u);

    // Double-check via next() directly, in case drain() masked something.
    Tuple t;
    EXPECT_FALSE(exec.next(&t));
}

TEST_F(GroupAggregateExecutorTest, GroupByNextAfterExhaustionKeepsReturningFalse) {
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    Tuple t;
    EXPECT_TRUE(exec.next(&t));
    EXPECT_TRUE(exec.next(&t));
    EXPECT_FALSE(exec.next(&t));
    EXPECT_FALSE(exec.next(&t));
}

// ===========================================================================
// GroupAggregateExecutor HAVING
//
// Reuses the same "emp" fixture: dept={Engineering: 2 rows (salaries 1000,
// 2000), Sales: 2 rows (salaries 1500, 1500)}.
// ===========================================================================

namespace {

/** @brief Builds `COUNT(*) op literal` as a BinaryExpr<AggregateExpr, LiteralExpr> for a GroupAggregatePlanNode's having_predicate. */
std::unique_ptr<BinaryExpr> make_group_having_count_star_cmp(BinaryOp op, int64_t literal) {
    auto count_star = std::make_unique<AggregateExpr>(AggregateFunc::Count, /*count_star=*/true,
                                                        /*dist=*/false, nullptr);
    return std::make_unique<BinaryExpr>(std::move(count_star), op,
                                         std::make_unique<LiteralExpr>(Value(literal, TypeId::BIGINT)));
}

}  // namespace

TEST_F(GroupAggregateExecutorTest, HavingFiltersOutGroupsNotMeetingCondition) {
    // HAVING COUNT(*) > 2 - neither Engineering (2 rows) nor Sales (2 rows)
    // satisfies this, so all groups must be filtered out.
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    group_plan.having_predicate = make_group_having_count_star_cmp(BinaryOp::Gt, 2);
    group_plan.having_aggregates.push_back(make_count_star_spec());
    group_plan.having_aggregate_nodes.push_back(static_cast<const AggregateExpr*>(
        static_cast<BinaryExpr*>(group_plan.having_predicate.get())->left.get()));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    EXPECT_EQ(rows.size(), 0u);
}

TEST_F(GroupAggregateExecutorTest, HavingKeepsOnlyGroupsMeetingCondition) {
    // Add a third Engineering row so Engineering has 3 rows, Sales still 2.
    // HAVING COUNT(*) > 2 must keep only Engineering.
    TableHeap heap(bpm_.get(), emp_info_->first_page_id);
    insert_emp_row(heap, "Engineering", "South", 3000, "Eng");

    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    group_plan.having_predicate = make_group_having_count_star_cmp(BinaryOp::Gt, 2);
    group_plan.having_aggregates.push_back(make_count_star_spec());
    group_plan.having_aggregate_nodes.push_back(static_cast<const AggregateExpr*>(
        static_cast<BinaryExpr*>(group_plan.having_predicate.get())->left.get()));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&out_schema, 0).get_varchar(), "Engineering");
    EXPECT_EQ(rows[0].get_value(&out_schema, 1).get_bigint(), 3);
}

TEST_F(GroupAggregateExecutorTest, HavingReferencingAggregateNotInSelectListStillFiltersAndIsNotExposed) {
    // SELECT dept ... GROUP BY dept HAVING COUNT(*) > 2 - COUNT(*) is never
    // projected (output_schema has only "dept"), but having_aggregates must
    // still be computed and used to filter groups. Add a third Engineering
    // row so only Engineering (3 rows) survives; Sales (2 rows) does not.
    TableHeap heap(bpm_.get(), emp_info_->first_page_id);
    insert_emp_row(heap, "Engineering", "South", 3000, "Eng");

    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    group_plan.having_predicate = make_group_having_count_star_cmp(BinaryOp::Gt, 2);
    group_plan.having_aggregates.push_back(make_count_star_spec());
    group_plan.having_aggregate_nodes.push_back(static_cast<const AggregateExpr*>(
        static_cast<BinaryExpr*>(group_plan.having_predicate.get())->left.get()));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(scan));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&out_schema, 0).get_varchar(), "Engineering");

    // COUNT(*) must NOT be exposed anywhere in the output schema/row -
    // output_schema has exactly one column ("dept").
    EXPECT_EQ(exec.output_schema().get_column_count(), 1u);
    EXPECT_EQ(exec.output_schema().get_column(0).name, "dept");
}

TEST_F(GroupAggregateExecutorTest, HavingCombinedWithWhereFilterAppliesBothStages) {
    // WHERE salary > 1000 excludes the Engineering/1000/Eng row (leaving
    // Engineering with 1 row, the Mgr/2000 one) and keeps both Sales rows
    // (2 rows, both salary 1500). HAVING COUNT(*) > 1 then filters out
    // Engineering (post-WHERE count 1) but keeps Sales (post-WHERE count 2)
    // - proving WHERE (pre-grouping) and HAVING (post-grouping) both take
    // effect, in the right order.
    SeqScanPlanNode scan_plan(*emp_schema_, "emp");
    auto scan = std::make_unique<SeqScanExecutor>(ctx_.get(), &scan_plan);

    FilterPlanNode filter_plan(*emp_schema_, make_cmp("salary", BinaryOp::Gt, Value(int32_t{1000})));
    auto filter = std::make_unique<FilterExecutor>(ctx_.get(), &filter_plan, std::move(scan));

    std::vector<GroupSelectItem> items;
    items.push_back(make_group_column_item("dept"));
    items.push_back(make_group_count_star_item());
    Schema out_schema(std::vector<Column>{
        Column("dept", /*length=*/20, true, false),
        Column("COUNT(*)", TypeId::BIGINT, true, false),
    });
    GroupAggregatePlanNode group_plan(out_schema, {"dept"}, std::move(items));

    group_plan.having_predicate = make_group_having_count_star_cmp(BinaryOp::Gt, 1);
    group_plan.having_aggregates.push_back(make_count_star_spec());
    group_plan.having_aggregate_nodes.push_back(static_cast<const AggregateExpr*>(
        static_cast<BinaryExpr*>(group_plan.having_predicate.get())->left.get()));

    GroupAggregateExecutor exec(ctx_.get(), &group_plan, std::move(filter));
    exec.init();

    std::vector<Tuple> rows = drain(exec);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&out_schema, 0).get_varchar(), "Sales");
    EXPECT_EQ(rows[0].get_value(&out_schema, 1).get_bigint(), 2);
}
