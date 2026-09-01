/**
 * @file parser_test.cpp
 * @brief Unit tests for the MiniDB recursive-descent SQL Parser (Module 7).
 *
 * Coverage: SELECT (projection, DISTINCT, WHERE expression precedence,
 * ORDER BY, LIMIT/OFFSET, qualified column refs, literal kinds), INSERT,
 * UPDATE, DELETE, CREATE TABLE (column definitions and type keywords),
 * DROP TABLE, CREATE INDEX, and error/edge cases (ParseError, empty input,
 * line/col tracking, single-statement consumption).
 *
 * Every test tokenizes a SQL string with Tokenizer, feeds the result to
 * Parser::parse(), and asserts on the resulting AST shape using the
 * kind() + static_cast dispatch pattern documented in ast.hpp.
 */

#include <gtest/gtest.h>

#include "parser/ast.hpp"
#include "parser/parse_error.hpp"
#include "parser/parser.hpp"
#include "parser/tokenizer.hpp"

namespace minidb {

// ---------------------------------------------------------------------------
// Test helpers
// ---------------------------------------------------------------------------

/**
 * @brief Tokenizes and parses @p sql in one step.
 *
 * WHY a helper: every test needs a fresh Tokenizer + Parser pair and the
 * same two-line boilerplate, so factoring it out keeps each TEST() focused
 * on the assertions that matter for that case.
 *
 * @param sql  SQL source string.
 * @return     The parsed Stmt (may be nullptr for empty/whitespace input).
 */
// WHY the anonymous namespace: these helpers need internal linkage, and an
// anonymous namespace is preferred over file-scope `static`
// (misc-use-anonymous-namespace).
namespace {

std::unique_ptr<Stmt> parse_sql(const std::string& sql) {
    Tokenizer tokenizer;
    Parser parser;
    auto tokens = tokenizer.tokenize(sql);
    return parser.parse(tokens);
}

/**
 * @brief Asserts that parsing @p sql throws ParseError.
 *
 * WHY a helper: EXPECT_THROW alone cannot inspect the exception's line/col
 * fields, but most error tests only care that a ParseError was raised at
 * all, so this keeps those call sites terse.
 *
 * @param sql  SQL source string expected to be rejected by the parser.
 */
void expect_parse_error(const std::string& sql) {
    Tokenizer tokenizer;
    Parser parser;
    auto tokens = tokenizer.tokenize(sql);
    EXPECT_THROW(parser.parse(tokens), ParseError);
}

}  // namespace

// ===========================================================================
// SELECT statements
// ===========================================================================

TEST(ParserSelect, StarProjection) {
    auto stmt = parse_sql("SELECT * FROM t;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Select);
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_TRUE(sel.select_star);
    EXPECT_EQ(sel.table, "t");
    EXPECT_TRUE(sel.select_items.empty());
    EXPECT_FALSE(sel.distinct);
    EXPECT_EQ(sel.where_clause, nullptr);
}

TEST(ParserSelect, ExplicitColumnList) {
    auto stmt = parse_sql("SELECT a, b, c FROM t;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_FALSE(sel.select_star);
    ASSERT_EQ(sel.select_items.size(), 3u);
    EXPECT_EQ(sel.select_items[0].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[0].column_name, "a");
    EXPECT_EQ(sel.select_items[1].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[1].column_name, "b");
    EXPECT_EQ(sel.select_items[2].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[2].column_name, "c");
}

TEST(ParserSelect, DistinctModifier) {
    auto stmt = parse_sql("SELECT DISTINCT a FROM t;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_TRUE(sel.distinct);
    EXPECT_FALSE(sel.select_star);
    ASSERT_EQ(sel.select_items.size(), 1u);
    EXPECT_EQ(sel.select_items[0].column_name, "a");
}

TEST(ParserSelect, WhereEqualityComparison) {
    auto stmt = parse_sql("SELECT * FROM t WHERE id = 1;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_NE(sel.where_clause, nullptr);
    ASSERT_EQ(sel.where_clause->kind(), ExprKind::Binary);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    EXPECT_EQ(bin.op, BinaryOp::Eq);

    ASSERT_EQ(bin.left->kind(), ExprKind::ColumnRef);
    auto& col = static_cast<ColumnRefExpr&>(*bin.left);
    EXPECT_EQ(col.column_name, "id");
    EXPECT_TRUE(col.table_name.empty());

    ASSERT_EQ(bin.right->kind(), ExprKind::Literal);
    auto& lit = static_cast<LiteralExpr&>(*bin.right);
    EXPECT_EQ(lit.value.get_type_id(), TypeId::INTEGER);
    EXPECT_EQ(lit.value.get_integer(), 1);
}

TEST(ParserSelect, WhereAndHasHigherPrecedenceTopLevel) {
    // "a > 5 AND b < 10" must parse with AND as the root node and the two
    // comparisons as its children, proving AND binds tighter than the
    // (absent) OR but still combines two full comparison sub-expressions.
    auto stmt = parse_sql("SELECT * FROM t WHERE a > 5 AND b < 10;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.where_clause->kind(), ExprKind::Binary);
    auto& top = static_cast<BinaryExpr&>(*sel.where_clause);
    EXPECT_EQ(top.op, BinaryOp::And);

    ASSERT_EQ(top.left->kind(), ExprKind::Binary);
    auto& lhs = static_cast<BinaryExpr&>(*top.left);
    EXPECT_EQ(lhs.op, BinaryOp::Gt);

    ASSERT_EQ(top.right->kind(), ExprKind::Binary);
    auto& rhs = static_cast<BinaryExpr&>(*top.right);
    EXPECT_EQ(rhs.op, BinaryOp::Lt);
}

TEST(ParserSelect, WhereOrAtTopLevel) {
    auto stmt = parse_sql("SELECT * FROM t WHERE a = 1 OR b = 2;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.where_clause->kind(), ExprKind::Binary);
    auto& top = static_cast<BinaryExpr&>(*sel.where_clause);
    EXPECT_EQ(top.op, BinaryOp::Or);
    EXPECT_EQ(top.left->kind(), ExprKind::Binary);
    EXPECT_EQ(top.right->kind(), ExprKind::Binary);
}

TEST(ParserSelect, WhereNotWrapsComparison) {
    auto stmt = parse_sql("SELECT * FROM t WHERE NOT a = 1;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.where_clause->kind(), ExprKind::Unary);
    auto& un = static_cast<UnaryExpr&>(*sel.where_clause);
    EXPECT_EQ(un.op, UnaryOp::Not);
    ASSERT_EQ(un.operand->kind(), ExprKind::Binary);
    auto& inner = static_cast<BinaryExpr&>(*un.operand);
    EXPECT_EQ(inner.op, BinaryOp::Eq);
}

TEST(ParserSelect, OrderBySingleColumnDefaultsAscending) {
    auto stmt = parse_sql("SELECT * FROM t ORDER BY a;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.order_by.size(), 1u);
    EXPECT_EQ(sel.order_by[0].column, "a");
    EXPECT_TRUE(sel.order_by[0].ascending);
}

TEST(ParserSelect, OrderByMultipleColumnsWithExplicitDirection) {
    auto stmt = parse_sql("SELECT * FROM t ORDER BY a DESC, b ASC;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.order_by.size(), 2u);
    EXPECT_EQ(sel.order_by[0].column, "a");
    EXPECT_FALSE(sel.order_by[0].ascending);
    EXPECT_EQ(sel.order_by[1].column, "b");
    EXPECT_TRUE(sel.order_by[1].ascending);
}

TEST(ParserSelect, LimitWithoutOffset) {
    auto stmt = parse_sql("SELECT * FROM t LIMIT 10;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.limit, 10);
    EXPECT_EQ(sel.offset, -1);
}

TEST(ParserSelect, LimitWithOffset) {
    auto stmt = parse_sql("SELECT * FROM t LIMIT 10 OFFSET 5;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.limit, 10);
    EXPECT_EQ(sel.offset, 5);
}

TEST(ParserSelect, NoLimitClauseDefaultsToMinusOne) {
    auto stmt = parse_sql("SELECT * FROM t;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.limit, -1);
    EXPECT_EQ(sel.offset, -1);
}

TEST(ParserSelect, QualifiedColumnReferenceInWhere) {
    auto stmt = parse_sql("SELECT * FROM t WHERE t.id = 1;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    auto& col = static_cast<ColumnRefExpr&>(*bin.left);
    EXPECT_EQ(col.table_name, "t");
    EXPECT_EQ(col.column_name, "id");
}

TEST(ParserSelect, NegativeIntegerLiteral) {
    auto stmt = parse_sql("SELECT * FROM t WHERE a = -5;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    auto& lit = static_cast<LiteralExpr&>(*bin.right);
    EXPECT_EQ(lit.value.get_type_id(), TypeId::INTEGER);
    EXPECT_EQ(lit.value.get_integer(), -5);
}

TEST(ParserSelect, DoubleLiteral) {
    auto stmt = parse_sql("SELECT * FROM t WHERE a = 3.14;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    auto& lit = static_cast<LiteralExpr&>(*bin.right);
    EXPECT_EQ(lit.value.get_type_id(), TypeId::DOUBLE);
    EXPECT_DOUBLE_EQ(lit.value.get_double(), 3.14);
}

TEST(ParserSelect, StringLiteralQuotesStripped) {
    auto stmt = parse_sql("SELECT * FROM t WHERE name = 'hello';");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    auto& lit = static_cast<LiteralExpr&>(*bin.right);
    EXPECT_EQ(lit.value.get_type_id(), TypeId::VARCHAR);
    // The tokenizer already strips the surrounding single quotes, so the
    // literal's content must be exactly "hello" with no quote characters.
    EXPECT_EQ(lit.value.get_varchar(), "hello");
}

TEST(ParserSelect, BooleanLiteralTrue) {
    auto stmt = parse_sql("SELECT * FROM t WHERE active = TRUE;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    auto& lit = static_cast<LiteralExpr&>(*bin.right);
    EXPECT_EQ(lit.value.get_type_id(), TypeId::BOOLEAN);
    EXPECT_TRUE(lit.value.get_boolean());
}

TEST(ParserSelect, BooleanLiteralFalse) {
    auto stmt = parse_sql("SELECT * FROM t WHERE active = FALSE;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    auto& lit = static_cast<LiteralExpr&>(*bin.right);
    EXPECT_EQ(lit.value.get_type_id(), TypeId::BOOLEAN);
    EXPECT_FALSE(lit.value.get_boolean());
}

TEST(ParserSelect, NullLiteral) {
    auto stmt = parse_sql("SELECT * FROM t WHERE x = NULL;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& bin = static_cast<BinaryExpr&>(*sel.where_clause);
    auto& lit = static_cast<LiteralExpr&>(*bin.right);
    EXPECT_TRUE(lit.value.is_null());
}

TEST(ParserSelect, ParenthesesOverridePrecedence) {
    // Without parens, "a = 1 AND b = 2 OR c = 3" would parse as
    // (a=1 AND b=2) OR c=3 anyway since AND binds tighter than OR by
    // default. This test instead verifies the explicit grouping
    // "(a = 1 AND b = 2) OR c = 3" produces exactly that shape, proving
    // parenthesised sub-expressions are honoured by parse_term().
    auto stmt = parse_sql("SELECT * FROM t WHERE (a = 1 AND b = 2) OR c = 3;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.where_clause->kind(), ExprKind::Binary);
    auto& top = static_cast<BinaryExpr&>(*sel.where_clause);
    EXPECT_EQ(top.op, BinaryOp::Or);

    ASSERT_EQ(top.left->kind(), ExprKind::Binary);
    auto& grouped = static_cast<BinaryExpr&>(*top.left);
    EXPECT_EQ(grouped.op, BinaryOp::And);

    ASSERT_EQ(top.right->kind(), ExprKind::Binary);
    auto& rhs = static_cast<BinaryExpr&>(*top.right);
    EXPECT_EQ(rhs.op, BinaryOp::Eq);
}

// ===========================================================================
// SELECT aggregate functions
// ===========================================================================

TEST(ParserSelectAggregate, CountStar) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM t;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_FALSE(sel.select_star);
    ASSERT_EQ(sel.select_items.size(), 1u);
    EXPECT_EQ(sel.select_items[0].item_kind, SelectItemKind::Aggregate);
    EXPECT_EQ(sel.select_items[0].aggregate->func, AggregateFunc::Count);
    EXPECT_TRUE(sel.select_items[0].aggregate->is_count_star);
    EXPECT_FALSE(sel.select_items[0].aggregate->distinct);
    EXPECT_EQ(sel.select_items[0].aggregate->argument, nullptr);
}

TEST(ParserSelectAggregate, AllFiveFunctionsOnColumn) {
    auto stmt = parse_sql("SELECT COUNT(col), SUM(col), AVG(col), MIN(col), MAX(col) FROM t;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.select_items.size(), 5u);

    const AggregateFunc expected_funcs[] = {AggregateFunc::Count, AggregateFunc::Sum, AggregateFunc::Avg,
                                             AggregateFunc::Min, AggregateFunc::Max};
    for (size_t i = 0; i < 5; ++i) {
        ASSERT_EQ(sel.select_items[i].item_kind, SelectItemKind::Aggregate);
        const AggregateExpr& agg = *sel.select_items[i].aggregate;
        EXPECT_EQ(agg.func, expected_funcs[i]);
        EXPECT_FALSE(agg.is_count_star);
        EXPECT_FALSE(agg.distinct);
        ASSERT_NE(agg.argument, nullptr);
        ASSERT_EQ(agg.argument->kind(), ExprKind::ColumnRef);
        auto& col_ref = static_cast<ColumnRefExpr&>(*agg.argument);
        EXPECT_EQ(col_ref.column_name, "col");
    }
}

TEST(ParserSelectAggregate, CountDistinct) {
    auto stmt = parse_sql("SELECT COUNT(DISTINCT col) FROM t;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.select_items.size(), 1u);
    ASSERT_EQ(sel.select_items[0].item_kind, SelectItemKind::Aggregate);
    const AggregateExpr& agg = *sel.select_items[0].aggregate;
    EXPECT_EQ(agg.func, AggregateFunc::Count);
    EXPECT_FALSE(agg.is_count_star);
    EXPECT_TRUE(agg.distinct);
    ASSERT_NE(agg.argument, nullptr);
    auto& col_ref = static_cast<ColumnRefExpr&>(*agg.argument);
    EXPECT_EQ(col_ref.column_name, "col");
}

TEST(ParserSelectAggregate, MixedPlainColumnAndAggregateParsesSuccessfully) {
    // Rejecting this mix without GROUP BY is the Planner's job (a semantic
    // check), not the Parser's (a syntax check) - see SelectStatement::
    // select_items' docs.
    auto stmt = parse_sql("SELECT dept, COUNT(*) FROM t;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.select_items.size(), 2u);
    EXPECT_EQ(sel.select_items[0].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[0].column_name, "dept");
    EXPECT_EQ(sel.select_items[1].item_kind, SelectItemKind::Aggregate);
    EXPECT_TRUE(sel.select_items[1].aggregate->is_count_star);
}

// ===========================================================================
// SELECT GROUP BY
// ===========================================================================

TEST(ParserSelectGroupBy, ColumnThenAggregatePreservesOrder) {
    auto stmt = parse_sql("SELECT dept, COUNT(*) FROM t GROUP BY dept;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_EQ(sel.group_by.size(), 1u);
    EXPECT_TRUE(sel.group_by[0].table_name.empty());
    EXPECT_EQ(sel.group_by[0].column_name, "dept");

    ASSERT_EQ(sel.select_items.size(), 2u);
    EXPECT_EQ(sel.select_items[0].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[0].column_name, "dept");
    EXPECT_EQ(sel.select_items[1].item_kind, SelectItemKind::Aggregate);
    EXPECT_TRUE(sel.select_items[1].aggregate->is_count_star);
}

TEST(ParserSelectGroupBy, AggregateThenColumnPreservesReversedOrder) {
    // The key new capability this round adds: a plain column and an
    // aggregate call may appear in EITHER order in the select list, and
    // the parser must preserve whichever order was written.
    auto stmt = parse_sql("SELECT COUNT(*), dept FROM t GROUP BY dept;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_EQ(sel.select_items.size(), 2u);
    EXPECT_EQ(sel.select_items[0].item_kind, SelectItemKind::Aggregate);
    EXPECT_TRUE(sel.select_items[0].aggregate->is_count_star);
    EXPECT_EQ(sel.select_items[1].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[1].column_name, "dept");
}

TEST(ParserSelectGroupBy, MultiColumnGroupBy) {
    auto stmt = parse_sql("SELECT dept, region, COUNT(*) FROM t GROUP BY dept, region;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_EQ(sel.group_by.size(), 2u);
    EXPECT_EQ(sel.group_by[0].column_name, "dept");
    EXPECT_EQ(sel.group_by[1].column_name, "region");

    ASSERT_EQ(sel.select_items.size(), 3u);
    EXPECT_EQ(sel.select_items[0].column_name, "dept");
    EXPECT_EQ(sel.select_items[1].column_name, "region");
    EXPECT_EQ(sel.select_items[2].item_kind, SelectItemKind::Aggregate);
}

TEST(ParserSelectGroupBy, GroupByWithOrderByAndLimitParseTogether) {
    // Semantic validation of this combination is the Planner's job - this
    // test only checks that all three clauses parse onto the same
    // statement without conflict.
    auto stmt = parse_sql("SELECT dept, COUNT(*) FROM t GROUP BY dept ORDER BY dept LIMIT 5;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_EQ(sel.group_by.size(), 1u);
    EXPECT_EQ(sel.group_by[0].column_name, "dept");

    ASSERT_EQ(sel.order_by.size(), 1u);
    EXPECT_EQ(sel.order_by[0].column, "dept");

    EXPECT_EQ(sel.limit, 5);
}

// ===========================================================================
// SELECT HAVING
// ===========================================================================

TEST(ParserSelectHaving, SimpleAggregateComparison) {
    auto stmt = parse_sql("SELECT dept, COUNT(*) FROM t GROUP BY dept HAVING COUNT(*) > 5;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_NE(sel.having_clause, nullptr);
    ASSERT_EQ(sel.having_clause->kind(), ExprKind::Binary);
    auto& having_bin = static_cast<BinaryExpr&>(*sel.having_clause);
    EXPECT_EQ(having_bin.op, BinaryOp::Gt);

    ASSERT_EQ(having_bin.left->kind(), ExprKind::Aggregate);
    auto& having_agg = static_cast<AggregateExpr&>(*having_bin.left);
    EXPECT_EQ(having_agg.func, AggregateFunc::Count);
    EXPECT_TRUE(having_agg.is_count_star);

    ASSERT_EQ(having_bin.right->kind(), ExprKind::Literal);
}

TEST(ParserSelectHaving, WholeTableAggregateHaving) {
    // HAVING is also syntactically legal without GROUP BY - the Parser does
    // not check whether this combination is semantically meaningful.
    auto stmt = parse_sql("SELECT COUNT(*) FROM t HAVING COUNT(*) > 100;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    EXPECT_TRUE(sel.group_by.empty());
    ASSERT_NE(sel.having_clause, nullptr);
    EXPECT_EQ(sel.having_clause->kind(), ExprKind::Binary);
}

TEST(ParserSelectHaving, HavingReferencesAggregateNotInSelectList) {
    // SELECT dept ... HAVING COUNT(*) > 2 - COUNT(*) never appears in
    // select_items at all, only inside having_clause. The Parser does not
    // care; this is purely a syntax-level test.
    auto stmt = parse_sql("SELECT dept FROM t GROUP BY dept HAVING COUNT(*) > 2;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_EQ(sel.select_items.size(), 1u);
    EXPECT_EQ(sel.select_items[0].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[0].column_name, "dept");

    ASSERT_NE(sel.having_clause, nullptr);
    auto& having_bin = static_cast<BinaryExpr&>(*sel.having_clause);
    ASSERT_EQ(having_bin.left->kind(), ExprKind::Aggregate);
}

TEST(ParserSelectHaving, PlainComparisonNoAggregateStillParses) {
    // The parser does not validate semantics - a HAVING clause with no
    // aggregate function at all still parses successfully.
    auto stmt = parse_sql("SELECT dept FROM t GROUP BY dept HAVING dept = 'eng';");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_NE(sel.having_clause, nullptr);
    auto& having_bin = static_cast<BinaryExpr&>(*sel.having_clause);
    EXPECT_EQ(having_bin.op, BinaryOp::Eq);
    EXPECT_EQ(having_bin.left->kind(), ExprKind::ColumnRef);
    EXPECT_EQ(having_bin.right->kind(), ExprKind::Literal);
}

TEST(ParserSelectHaving, HavingWithGroupByAndOrderByAndLimitParseTogether) {
    auto stmt =
        parse_sql("SELECT dept, COUNT(*) FROM t GROUP BY dept HAVING COUNT(*) > 1 ORDER BY dept LIMIT 5;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);

    ASSERT_EQ(sel.group_by.size(), 1u);
    ASSERT_NE(sel.having_clause, nullptr);
    ASSERT_EQ(sel.order_by.size(), 1u);
    EXPECT_EQ(sel.limit, 5);
}

TEST(ParserSelectHaving, NoHavingClauseIsNullptr) {
    auto stmt = parse_sql("SELECT dept, COUNT(*) FROM t GROUP BY dept;");
    ASSERT_NE(stmt, nullptr);
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.having_clause, nullptr);
}

// ===========================================================================
// JOIN clauses (Phase 4c-1)
// ===========================================================================

TEST(ParserJoin, BareJoinParsesAsInnerKind) {
    auto stmt = parse_sql("SELECT * FROM employees JOIN departments ON employees.dept_id = departments.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].kind, JoinKind::Inner);
    EXPECT_EQ(sel.joins[0].table_name, "departments");
    EXPECT_EQ(sel.joins[0].table_alias, "");
    ASSERT_NE(sel.joins[0].on_condition, nullptr);
}

TEST(ParserJoin, ExplicitInnerJoinAlsoParsesAsInnerKind) {
    auto stmt = parse_sql("SELECT * FROM employees INNER JOIN departments ON employees.dept_id = departments.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].kind, JoinKind::Inner);
}

TEST(ParserJoin, JoinedTableAliasViaAsKeyword) {
    auto stmt = parse_sql("SELECT * FROM employees e JOIN departments AS d ON e.dept_id = d.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.table_alias, "e");
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].table_alias, "d");
}

TEST(ParserJoin, JoinedTableBareAliasNoAsKeyword) {
    auto stmt = parse_sql("SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.table_alias, "e");
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].table_alias, "d");
}

TEST(ParserJoin, NoAliasAtAllOnEitherSide) {
    auto stmt = parse_sql("SELECT * FROM employees JOIN departments ON employees.dept_id = departments.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.table_alias, "");
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].table_alias, "");
}

TEST(ParserJoin, FromTableAliasWithoutAnyJoin) {
    // table_alias is parsed for a plain, non-join SELECT too - just unused
    // by the Planner until a JOIN is present (see SelectStatement::
    // table_alias's docs).
    auto stmt = parse_sql("SELECT * FROM employees e;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.table_alias, "e");
    EXPECT_TRUE(sel.joins.empty());
}

TEST(ParserJoin, OnConditionExpressionContents) {
    auto stmt = parse_sql("SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    auto& on_bin = static_cast<BinaryExpr&>(*sel.joins[0].on_condition);
    EXPECT_EQ(on_bin.op, BinaryOp::Eq);
    auto& left = static_cast<ColumnRefExpr&>(*on_bin.left);
    auto& right = static_cast<ColumnRefExpr&>(*on_bin.right);
    EXPECT_EQ(left.table_name, "e");
    EXPECT_EQ(left.column_name, "dept_id");
    EXPECT_EQ(right.table_name, "d");
    EXPECT_EQ(right.column_name, "id");
}

TEST(ParserJoin, SelfJoinWithDistinctAliases) {
    auto stmt = parse_sql("SELECT * FROM employees e1 JOIN employees e2 ON e1.manager_id = e2.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.table, "employees");
    EXPECT_EQ(sel.table_alias, "e1");
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].table_name, "employees");
    EXPECT_EQ(sel.joins[0].table_alias, "e2");
}

TEST(ParserJoin, MissingOnThrows) {
    expect_parse_error("SELECT * FROM employees e JOIN departments d;");
}

TEST(ParserJoin, MissingOnConditionExpressionThrows) {
    expect_parse_error("SELECT * FROM employees e JOIN departments d ON;");
}

TEST(ParserJoin, JoinComposesWithWhere) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id WHERE e.age > 30;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    ASSERT_NE(sel.where_clause, nullptr);
}

TEST(ParserJoin, JoinComposesWithOrderByAndLimit) {
    // ORDER BY items may be written unqualified, exactly like a non-join
    // ORDER BY query - the Phase 4c-1b+ table-qualified form (e.g.
    // `ORDER BY e.id`) is exercised separately below.
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id ORDER BY name LIMIT 5;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    ASSERT_EQ(sel.order_by.size(), 1u);
    EXPECT_TRUE(sel.order_by[0].table_name.empty());
    EXPECT_EQ(sel.order_by[0].column, "name");
    EXPECT_EQ(sel.limit, 5);
}

TEST(ParserJoin, JoinComposesWithGroupByAndHaving) {
    // GROUP BY (and the plain SELECT-list column) items may be written
    // unqualified, exactly like a non-join GROUP BY query - the Phase
    // 4c-1b+ table-qualified form (e.g. `GROUP BY d.name`) is exercised
    // separately below.
    auto stmt = parse_sql(
        "SELECT name, COUNT(*) FROM employees e JOIN departments d ON e.dept_id = d.id "
        "GROUP BY name HAVING COUNT(*) > 1;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    ASSERT_EQ(sel.group_by.size(), 1u);
    EXPECT_TRUE(sel.group_by[0].table_name.empty());
    EXPECT_EQ(sel.group_by[0].column_name, "name");
    ASSERT_NE(sel.having_clause, nullptr);
}

// ===========================================================================
// LEFT OUTER JOIN + N-table join chains (Phase 4c-2a)
// ===========================================================================

TEST(ParserJoin, LeftJoinParsesAsLeftOuterKind) {
    auto stmt = parse_sql("SELECT * FROM employees e LEFT JOIN departments d ON e.dept_id = d.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].kind, JoinKind::LeftOuter);
    EXPECT_EQ(sel.joins[0].table_name, "departments");
}

TEST(ParserJoin, LeftOuterJoinParsesAsLeftOuterKind) {
    auto stmt = parse_sql("SELECT * FROM employees e LEFT OUTER JOIN departments d ON e.dept_id = d.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].kind, JoinKind::LeftOuter);
}

// Regression check: bare JOIN and INNER JOIN still parse to Inner now that
// LEFT is also recognized by parse_select()'s JOIN-loop condition.
TEST(ParserJoin, BareJoinAndInnerJoinStillParseAsInnerKind) {
    auto stmt1 = parse_sql("SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");
    auto& sel1 = static_cast<SelectStatement&>(*stmt1);
    ASSERT_EQ(sel1.joins.size(), 1u);
    EXPECT_EQ(sel1.joins[0].kind, JoinKind::Inner);

    auto stmt2 = parse_sql("SELECT * FROM employees e INNER JOIN departments d ON e.dept_id = d.id;");
    auto& sel2 = static_cast<SelectStatement&>(*stmt2);
    ASSERT_EQ(sel2.joins.size(), 1u);
    EXPECT_EQ(sel2.joins[0].kind, JoinKind::Inner);
}

// A 3-clause chain parses into `joins` with the correct kinds, in order.
TEST(ParserJoin, ThreeClauseChainParsesWithCorrectKindsInOrder) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id "
        "LEFT JOIN departments d2 ON d.id = d2.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 2u);
    EXPECT_EQ(sel.joins[0].kind, JoinKind::Inner);
    EXPECT_EQ(sel.joins[0].table_alias, "d");
    EXPECT_EQ(sel.joins[1].kind, JoinKind::LeftOuter);
    EXPECT_EQ(sel.joins[1].table_alias, "d2");
}

TEST(ParserJoin, MissingOnAfterLeftJoinThrows) {
    expect_parse_error("SELECT * FROM employees e LEFT JOIN departments d;");
}

TEST(ParserJoin, LeftJoinAliasParsesCorrectly) {
    auto stmt = parse_sql("SELECT * FROM employees e LEFT JOIN departments AS d ON e.dept_id = d.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.joins.size(), 1u);
    EXPECT_EQ(sel.joins[0].table_alias, "d");
    EXPECT_EQ(sel.joins[0].kind, JoinKind::LeftOuter);
}

// ===========================================================================
// Table-qualified SELECT-list / GROUP BY / ORDER BY items (Phase 4c-1b)
// ===========================================================================

TEST(ParserQualifiedColumnName, SelectListBothItemsQualified) {
    // The motivating case for this whole round: both joined tables have a
    // "name" column, so only the qualified form is writable at all.
    auto stmt = parse_sql(
        "SELECT e.name, d.name FROM employees e JOIN departments d ON e.dept_id = d.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.select_items.size(), 2u);
    EXPECT_EQ(sel.select_items[0].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[0].table_name, "e");
    EXPECT_EQ(sel.select_items[0].column_name, "name");
    EXPECT_EQ(sel.select_items[1].item_kind, SelectItemKind::Column);
    EXPECT_EQ(sel.select_items[1].table_name, "d");
    EXPECT_EQ(sel.select_items[1].column_name, "name");
}

TEST(ParserQualifiedColumnName, SelectListUnqualifiedStillWorks) {
    // Regression check: a plain, unqualified SELECT-list column still parses
    // exactly as before this round.
    auto stmt = parse_sql("SELECT a, b FROM t;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.select_items.size(), 2u);
    EXPECT_TRUE(sel.select_items[0].table_name.empty());
    EXPECT_EQ(sel.select_items[0].column_name, "a");
    EXPECT_TRUE(sel.select_items[1].table_name.empty());
    EXPECT_EQ(sel.select_items[1].column_name, "b");
}

TEST(ParserQualifiedColumnName, GroupByQualified) {
    auto stmt = parse_sql(
        "SELECT d.name, COUNT(*) FROM employees e JOIN departments d ON e.dept_id = d.id "
        "GROUP BY d.name;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.group_by.size(), 1u);
    EXPECT_EQ(sel.group_by[0].table_name, "d");
    EXPECT_EQ(sel.group_by[0].column_name, "name");
}

TEST(ParserQualifiedColumnName, GroupByUnqualifiedStillWorks) {
    // Regression check: a plain, unqualified GROUP BY column still parses
    // exactly as before this round.
    auto stmt = parse_sql("SELECT dept, COUNT(*) FROM t GROUP BY dept;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.group_by.size(), 1u);
    EXPECT_TRUE(sel.group_by[0].table_name.empty());
    EXPECT_EQ(sel.group_by[0].column_name, "dept");
}

TEST(ParserQualifiedColumnName, OrderByQualified) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id ORDER BY e.id;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.order_by.size(), 1u);
    EXPECT_EQ(sel.order_by[0].table_name, "e");
    EXPECT_EQ(sel.order_by[0].column, "id");
    EXPECT_TRUE(sel.order_by[0].ascending);
}

TEST(ParserQualifiedColumnName, OrderByQualifiedWithDescending) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id ORDER BY e.id DESC;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.order_by.size(), 1u);
    EXPECT_EQ(sel.order_by[0].table_name, "e");
    EXPECT_EQ(sel.order_by[0].column, "id");
    EXPECT_FALSE(sel.order_by[0].ascending);
}

TEST(ParserQualifiedColumnName, OrderByUnqualifiedStillWorks) {
    // Regression check: a plain, unqualified ORDER BY column still parses
    // exactly as before this round.
    auto stmt = parse_sql("SELECT * FROM t ORDER BY id DESC;");
    auto& sel = static_cast<SelectStatement&>(*stmt);
    ASSERT_EQ(sel.order_by.size(), 1u);
    EXPECT_TRUE(sel.order_by[0].table_name.empty());
    EXPECT_EQ(sel.order_by[0].column, "id");
    EXPECT_FALSE(sel.order_by[0].ascending);
}

TEST(ParserSelectAggregateError, StarOnlyValidAfterCount) {
    expect_parse_error("SELECT SUM(*) FROM t;");
}

TEST(ParserSelectAggregateError, MalformedMissingArgumentAndParen) {
    expect_parse_error("SELECT COUNT( FROM t;");
}

TEST(ParserSelectError, MissingFromThrows) {
    expect_parse_error("SELECT * users;");
}

TEST(ParserSelectEmpty, WhitespaceOnlyReturnsNullptr) {
    auto stmt = parse_sql("   ");
    EXPECT_EQ(stmt, nullptr);
}

TEST(ParserSelectEmpty, EmptyStringReturnsNullptr) {
    auto stmt = parse_sql("");
    EXPECT_EQ(stmt, nullptr);
}

// ===========================================================================
// INSERT statements
// ===========================================================================

TEST(ParserInsert, NoColumnListThreeValues) {
    auto stmt = parse_sql("INSERT INTO t VALUES (1, 'a', 3.14);");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Insert);
    auto& ins = static_cast<InsertStatement&>(*stmt);
    EXPECT_EQ(ins.table, "t");
    EXPECT_TRUE(ins.columns.empty());
    ASSERT_EQ(ins.values.size(), 3u);

    auto& v0 = static_cast<LiteralExpr&>(*ins.values[0]);
    EXPECT_EQ(v0.value.get_type_id(), TypeId::INTEGER);
    EXPECT_EQ(v0.value.get_integer(), 1);

    auto& v1 = static_cast<LiteralExpr&>(*ins.values[1]);
    EXPECT_EQ(v1.value.get_type_id(), TypeId::VARCHAR);
    EXPECT_EQ(v1.value.get_varchar(), "a");

    auto& v2 = static_cast<LiteralExpr&>(*ins.values[2]);
    EXPECT_EQ(v2.value.get_type_id(), TypeId::DOUBLE);
    EXPECT_DOUBLE_EQ(v2.value.get_double(), 3.14);
}

TEST(ParserInsert, ExplicitColumnList) {
    auto stmt = parse_sql("INSERT INTO t (a, b) VALUES (1, 2);");
    auto& ins = static_cast<InsertStatement&>(*stmt);
    ASSERT_EQ(ins.columns.size(), 2u);
    EXPECT_EQ(ins.columns[0], "a");
    EXPECT_EQ(ins.columns[1], "b");
    ASSERT_EQ(ins.values.size(), 2u);
}

TEST(ParserInsertError, MissingValuesKeywordThrows) {
    expect_parse_error("INSERT INTO t (1, 2);");
}

TEST(ParserInsertError, MismatchedParensThrows) {
    expect_parse_error("INSERT INTO t VALUES (1, 2;");
}

TEST(ParserInsertError, MissingIntoThrows) {
    expect_parse_error("INSERT t VALUES (1);");
}

// ===========================================================================
// UPDATE statements
// ===========================================================================

TEST(ParserUpdate, SingleAssignmentNoWhere) {
    auto stmt = parse_sql("UPDATE t SET a = 1;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Update);
    auto& upd = static_cast<UpdateStatement&>(*stmt);
    EXPECT_EQ(upd.table, "t");
    ASSERT_EQ(upd.assignments.size(), 1u);
    EXPECT_EQ(upd.assignments[0].column, "a");
    EXPECT_EQ(upd.where_clause, nullptr);
}

TEST(ParserUpdate, TwoAssignmentsWithWhere) {
    auto stmt = parse_sql("UPDATE t SET a = 1, b = 2 WHERE id = 5;");
    auto& upd = static_cast<UpdateStatement&>(*stmt);
    ASSERT_EQ(upd.assignments.size(), 2u);
    EXPECT_EQ(upd.assignments[0].column, "a");
    EXPECT_EQ(upd.assignments[1].column, "b");
    ASSERT_NE(upd.where_clause, nullptr);
    auto& bin = static_cast<BinaryExpr&>(*upd.where_clause);
    EXPECT_EQ(bin.op, BinaryOp::Eq);
}

TEST(ParserUpdate, AssignmentValueIsLiteralExpr) {
    auto stmt = parse_sql("UPDATE t SET a = 42;");
    auto& upd = static_cast<UpdateStatement&>(*stmt);
    ASSERT_EQ(upd.assignments[0].value->kind(), ExprKind::Literal);
    auto& lit = static_cast<LiteralExpr&>(*upd.assignments[0].value);
    EXPECT_EQ(lit.value.get_integer(), 42);
}

TEST(ParserUpdateError, MissingSetThrows) {
    expect_parse_error("UPDATE t a = 1;");
}

TEST(ParserUpdateError, MissingTableNameThrows) {
    expect_parse_error("UPDATE SET a = 1;");
}

// ===========================================================================
// DELETE statements
// ===========================================================================

TEST(ParserDelete, NoWhereClause) {
    auto stmt = parse_sql("DELETE FROM t;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Delete);
    auto& del = static_cast<DeleteStatement&>(*stmt);
    EXPECT_EQ(del.table, "t");
    EXPECT_EQ(del.where_clause, nullptr);
}

TEST(ParserDelete, WithWhereClause) {
    auto stmt = parse_sql("DELETE FROM t WHERE id = 1;");
    auto& del = static_cast<DeleteStatement&>(*stmt);
    ASSERT_NE(del.where_clause, nullptr);
    auto& bin = static_cast<BinaryExpr&>(*del.where_clause);
    EXPECT_EQ(bin.op, BinaryOp::Eq);
    auto& col = static_cast<ColumnRefExpr&>(*bin.left);
    EXPECT_EQ(col.column_name, "id");
}

TEST(ParserDeleteError, MissingFromThrows) {
    expect_parse_error("DELETE t WHERE id = 1;");
}

// ===========================================================================
// CREATE TABLE statements
// ===========================================================================

TEST(ParserCreateTable, TwoColumnsDefaults) {
    auto stmt = parse_sql("CREATE TABLE t (id INT, name VARCHAR(50));");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::CreateTable);
    auto& ct = static_cast<CreateTableStatement&>(*stmt);
    EXPECT_EQ(ct.table, "t");
    ASSERT_EQ(ct.columns.size(), 2u);

    const auto& id_col = ct.columns[0];
    EXPECT_EQ(id_col.name, "id");
    EXPECT_EQ(id_col.type, TypeId::INTEGER);
    EXPECT_TRUE(id_col.nullable);
    EXPECT_FALSE(id_col.primary_key);

    const auto& name_col = ct.columns[1];
    EXPECT_EQ(name_col.name, "name");
    EXPECT_EQ(name_col.type, TypeId::VARCHAR);
    EXPECT_EQ(name_col.length, 50u);
    EXPECT_TRUE(name_col.nullable);
    EXPECT_FALSE(name_col.primary_key);
}

TEST(ParserCreateTable, PrimaryKeyAndNotNull) {
    auto stmt = parse_sql(
        "CREATE TABLE t (id INT PRIMARY KEY, name VARCHAR(50) NOT NULL);");
    auto& ct = static_cast<CreateTableStatement&>(*stmt);
    ASSERT_EQ(ct.columns.size(), 2u);

    EXPECT_TRUE(ct.columns[0].primary_key);
    // PRIMARY KEY does not by itself force the parser to also set nullable
    // false unless NOT NULL is written explicitly, but the column under
    // test never declares NOT NULL, so the default (true) must hold.
    EXPECT_TRUE(ct.columns[0].nullable);

    EXPECT_FALSE(ct.columns[1].primary_key);
    EXPECT_FALSE(ct.columns[1].nullable);
}

TEST(ParserCreateTable, AllTypeKeywordsMapCorrectly) {
    auto stmt = parse_sql(
        "CREATE TABLE t (a BIGINT, b FLOAT, c DOUBLE, d BOOLEAN, e "
        "TIMESTAMP);");
    auto& ct = static_cast<CreateTableStatement&>(*stmt);
    ASSERT_EQ(ct.columns.size(), 5u);
    EXPECT_EQ(ct.columns[0].type, TypeId::BIGINT);
    EXPECT_EQ(ct.columns[1].type, TypeId::FLOAT);
    EXPECT_EQ(ct.columns[2].type, TypeId::DOUBLE);
    EXPECT_EQ(ct.columns[3].type, TypeId::BOOLEAN);
    EXPECT_EQ(ct.columns[4].type, TypeId::TIMESTAMP);
}

TEST(ParserCreateTable, IntegerKeywordSynonymMapsToInteger) {
    // INT_KW and INTEGER_KW must both map to TypeId::INTEGER per the
    // parser.hpp keyword table.
    auto stmt = parse_sql("CREATE TABLE t (a INTEGER);");
    auto& ct = static_cast<CreateTableStatement&>(*stmt);
    ASSERT_EQ(ct.columns.size(), 1u);
    EXPECT_EQ(ct.columns[0].type, TypeId::INTEGER);
}

TEST(ParserCreateTable, BoolKeywordSynonymMapsToBoolean) {
    auto stmt = parse_sql("CREATE TABLE t (a BOOL);");
    auto& ct = static_cast<CreateTableStatement&>(*stmt);
    EXPECT_EQ(ct.columns[0].type, TypeId::BOOLEAN);
}

TEST(ParserCreateTableError, VarcharWithoutLengthThrows) {
    expect_parse_error("CREATE TABLE t (name VARCHAR);");
}

TEST(ParserCreateTableError, MissingClosingParenThrows) {
    expect_parse_error("CREATE TABLE t (id INT;");
}

TEST(ParserCreateTableError, MissingTableNameThrows) {
    expect_parse_error("CREATE TABLE (id INT);");
}

// ===========================================================================
// DROP TABLE statements
// ===========================================================================

TEST(ParserDropTable, BasicDrop) {
    auto stmt = parse_sql("DROP TABLE t;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::DropTable);
    auto& drop = static_cast<DropTableStatement&>(*stmt);
    EXPECT_EQ(drop.table, "t");
}

TEST(ParserDropTableError, MissingTableKeywordThrows) {
    expect_parse_error("DROP t;");
}

// ===========================================================================
// DROP INDEX statements
// ===========================================================================

TEST(ParserDropIndex, BasicDrop) {
    auto stmt = parse_sql("DROP INDEX idx_id;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::DropIndex);
    auto& drop = static_cast<DropIndexStatement&>(*stmt);
    EXPECT_EQ(drop.index_name, "idx_id");
}

TEST(ParserDropIndex, TrailingGarbageAfterValidStatementIgnored) {
    // Mirrors ParserErrorEdge.TrailingGarbageAfterValidStatementIgnored for
    // DROP TABLE: DROP INDEX carries a real argument (the index name), so it
    // follows the general grammar's tolerance for unrelated trailing noise
    // after the first statement's terminating SEMICOLON, rather than the
    // stricter "nothing may follow" rule used by the no-argument
    // transaction-control statements (BEGIN/COMMIT/ROLLBACK).
    auto stmt = parse_sql("DROP INDEX idx_id; this is not valid sql at all !!!");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::DropIndex);
    auto& drop = static_cast<DropIndexStatement&>(*stmt);
    EXPECT_EQ(drop.index_name, "idx_id");
}

TEST(ParserDropIndexError, MissingIndexKeywordThrows) {
    expect_parse_error("DROP idx_id;");
}

TEST(ParserDropIndexError, MissingIndexNameThrows) {
    expect_parse_error("DROP INDEX;");
}

TEST(ParserDropError, NeitherTableNorIndexThrows) {
    expect_parse_error("DROP nonsense;");
}

// ===========================================================================
// CREATE INDEX statements
// ===========================================================================

TEST(ParserCreateIndex, BasicCreateIndex) {
    auto stmt = parse_sql("CREATE INDEX idx1 ON t (col);");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::CreateIndex);
    auto& ci = static_cast<CreateIndexStatement&>(*stmt);
    EXPECT_EQ(ci.index_name, "idx1");
    EXPECT_EQ(ci.table, "t");
    EXPECT_EQ(ci.column, "col");
}

TEST(ParserCreateIndexError, MissingOnThrows) {
    expect_parse_error("CREATE INDEX idx1 t (col);");
}

// ===========================================================================
// Transaction control statements
// ===========================================================================

TEST(ParserBegin, BasicBeginWithSemicolon) {
    auto stmt = parse_sql("BEGIN;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Begin);
}

TEST(ParserBegin, BasicBeginWithoutSemicolon) {
    // Trailing ';' is optional for every statement type in this grammar
    // (see e.g. ParserSelect tests and parse_select()'s try_consume(SEMICOLON)).
    auto stmt = parse_sql("BEGIN");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Begin);
}

TEST(ParserCommit, BasicCommitWithSemicolon) {
    auto stmt = parse_sql("COMMIT;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Commit);
}

TEST(ParserCommit, BasicCommitWithoutSemicolon) {
    auto stmt = parse_sql("COMMIT");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Commit);
}

TEST(ParserRollback, BasicRollbackWithSemicolon) {
    auto stmt = parse_sql("ROLLBACK;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Rollback);
}

TEST(ParserRollback, BasicRollbackWithoutSemicolon) {
    auto stmt = parse_sql("ROLLBACK");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Rollback);
}

TEST(ParserBegin, BeginTransactionWithSemicolon) {
    // BEGIN TRANSACTION is a synonym for bare BEGIN - TRANSACTION is
    // optional after BEGIN, but when present it must still parse to the
    // same BeginStatement node.
    auto stmt = parse_sql("BEGIN TRANSACTION;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Begin);
}

TEST(ParserBegin, StartTransactionWithSemicolon) {
    // START TRANSACTION is the third synonym - TRANSACTION is mandatory
    // after START (there is no bare "START" statement).
    auto stmt = parse_sql("START TRANSACTION;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Begin);
}

TEST(ParserBegin, StartTransactionWithoutSemicolon) {
    auto stmt = parse_sql("START TRANSACTION");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Begin);
}

TEST(ParserTransactionControlError, BareStartWithoutTransactionThrows) {
    // Unlike BEGIN, START's TRANSACTION keyword is mandatory - "START;"
    // alone is not a valid statement.
    expect_parse_error("START;");
}

TEST(ParserSavepoint, BasicSavepointWithSemicolon) {
    auto stmt = parse_sql("SAVEPOINT sp1;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Savepoint);
    EXPECT_EQ(static_cast<SavepointStatement&>(*stmt).name, "sp1");
}

TEST(ParserSavepoint, BasicSavepointWithoutSemicolon) {
    auto stmt = parse_sql("SAVEPOINT sp1");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Savepoint);
    EXPECT_EQ(static_cast<SavepointStatement&>(*stmt).name, "sp1");
}

TEST(ParserReleaseSavepoint, BasicReleaseSavepointWithSemicolon) {
    auto stmt = parse_sql("RELEASE SAVEPOINT sp1;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::ReleaseSavepoint);
    EXPECT_EQ(static_cast<ReleaseSavepointStatement&>(*stmt).name, "sp1");
}

TEST(ParserReleaseSavepoint, BasicReleaseSavepointWithoutSemicolon) {
    auto stmt = parse_sql("RELEASE SAVEPOINT sp1");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::ReleaseSavepoint);
    EXPECT_EQ(static_cast<ReleaseSavepointStatement&>(*stmt).name, "sp1");
}

TEST(ParserRollbackToSavepoint, BasicRollbackToSavepointWithSemicolon) {
    auto stmt = parse_sql("ROLLBACK TO SAVEPOINT sp1;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::RollbackToSavepoint);
    EXPECT_EQ(static_cast<RollbackToSavepointStatement&>(*stmt).name, "sp1");
}

TEST(ParserRollbackToSavepoint, BasicRollbackToSavepointWithoutSemicolon) {
    auto stmt = parse_sql("ROLLBACK TO SAVEPOINT sp1");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::RollbackToSavepoint);
    EXPECT_EQ(static_cast<RollbackToSavepointStatement&>(*stmt).name, "sp1");
}

TEST(ParserRollback, PlainRollbackStillProducesRollbackStatement) {
    // ROLLBACK (no "TO SAVEPOINT" suffix) must still produce the plain
    // RollbackStatement node, not RollbackToSavepointStatement, even though
    // parse_rollback() now returns unique_ptr<Stmt>.
    auto stmt = parse_sql("ROLLBACK;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_EQ(stmt->kind(), StmtKind::Rollback);
}

TEST(ParserTransactionControlError, SavepointWithoutNameThrows) {
    expect_parse_error("SAVEPOINT;");
}

TEST(ParserTransactionControlError, ReleaseWithoutSavepointKeywordThrows) {
    // RELEASE requires the mandatory SAVEPOINT keyword before the name.
    expect_parse_error("RELEASE sp1;");
}

TEST(ParserTransactionControlError, RollbackToWithoutSavepointKeywordThrows) {
    // ROLLBACK TO requires the mandatory SAVEPOINT keyword before the name.
    expect_parse_error("ROLLBACK TO sp1;");
}

TEST(ParserTransactionControlError, BeginWithTrailingGarbageThrows) {
    // Unlike a fully-parsed statement followed by a SECOND statement
    // (which parse() simply never visits — see
    // ParserErrorEdge.TrailingGarbageAfterValidStatementIgnored), trailing
    // tokens directly after BEGIN with no separating SEMICOLON are part of
    // the same statement attempt and must be rejected.
    expect_parse_error("BEGIN extra_garbage;");
}

TEST(ParserTransactionControlError, CommitWithTrailingGarbageThrows) {
    expect_parse_error("COMMIT extra_garbage;");
}

TEST(ParserTransactionControlError, RollbackWithTrailingGarbageThrows) {
    expect_parse_error("ROLLBACK extra_garbage;");
}

// ===========================================================================
// Error / edge cases
// ===========================================================================

TEST(ParserErrorEdge, InvalidLeadingTokenThrows) {
    expect_parse_error("FOOBAR something;");
}

TEST(ParserErrorEdge, ParseErrorCarriesLineAndColumn) {
    // Line 1 is a valid, complete statement; line 2 starts with an
    // identifier where a keyword is required, so the error must be
    // reported on line 2, not line 1.
    const std::string sql =
        "SELECT * FROM t;\n"
        "GARBAGE TOKENS HERE;";

    Tokenizer tokenizer;
    Parser parser;

    // The first parse() call only consumes the first statement and must
    // succeed without throwing.
    auto tokens_first = tokenizer.tokenize("SELECT * FROM t;");
    EXPECT_NO_THROW(parser.parse(tokens_first));

    // Tokenizing and parsing the second line in isolation must fail with a
    // ParseError positioned at line 1 (since it is tokenized standalone).
    auto tokens_second = tokenizer.tokenize("GARBAGE TOKENS HERE;");
    try {
        parser.parse(tokens_second);
        FAIL() << "expected ParseError to be thrown";
    } catch (const ParseError& e) {
        EXPECT_EQ(e.line, 1u);
        EXPECT_GE(e.col, 1u);
    }

    // Now verify line tracking across an actual multi-line buffer: the
    // invalid token sits on line 2, so the reported error line must be 2.
    auto tokens_multiline = tokenizer.tokenize(sql);
    // tokens_multiline still represents both lines concatenated; since
    // parser.parse() only consumes the first statement (up to and
    // including its trailing semicolon), parsing succeeds here and the
    // leftover "GARBAGE..." tokens are simply never visited. To exercise
    // the line/col reporting for the second statement specifically, we
    // tokenize it standalone with its original surrounding newline so the
    // tokenizer's line counter reflects line 2.
    auto tokens_line2_only = tokenizer.tokenize("\nGARBAGE TOKENS HERE;");
    try {
        parser.parse(tokens_line2_only);
        FAIL() << "expected ParseError to be thrown";
    } catch (const ParseError& e) {
        EXPECT_EQ(e.line, 2u);
    }
}

TEST(ParserErrorEdge, TwoStatementsOnlyFirstIsParsed) {
    // parser.parse() must stop after the first statement's trailing
    // semicolon and must not throw because of the second, malformed
    // statement that follows in the same token stream.
    auto stmt = parse_sql("SELECT * FROM t; DROP TABLE;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Select);
    auto& sel = static_cast<SelectStatement&>(*stmt);
    EXPECT_EQ(sel.table, "t");
}

TEST(ParserErrorEdge, TwoValidStatementsFirstOneReturned) {
    auto stmt = parse_sql("INSERT INTO t VALUES (1); DELETE FROM t;");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::Insert);
    auto& ins = static_cast<InsertStatement&>(*stmt);
    EXPECT_EQ(ins.table, "t");
}

TEST(ParserErrorEdge, TrailingGarbageAfterValidStatementIgnored) {
    // A semicolon-terminated valid statement followed by unrelated noise
    // must still parse successfully, since parse() stops at the first
    // SEMICOLON (or EOF) and never inspects what comes after.
    auto stmt = parse_sql("DROP TABLE t; this is not valid sql at all !!!");
    ASSERT_NE(stmt, nullptr);
    ASSERT_EQ(stmt->kind(), StmtKind::DropTable);
}

TEST(ParserErrorEdge, UnknownTypeKeywordInColumnDefThrows) {
    expect_parse_error("CREATE TABLE t (id NOTATYPE);");
}

}  // namespace minidb
