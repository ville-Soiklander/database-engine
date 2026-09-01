#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "common/type_id.hpp"
#include "storage/value.hpp"

/**
 * @file ast.hpp
 * @brief Abstract Syntax Tree (AST) node types for MiniDB's SQL subset.
 *
 * The AST is the output of the Parser (Module 7) and the input to the query
 * planner and executor.  It is organised into two separate class hierarchies:
 *
 * ## Expression hierarchy (Expr)
 *
 * All expression nodes derive from Expr and represent sub-expressions that
 * can appear in WHERE clauses, SET assignments, and VALUES lists:
 *
 * | Concrete type   | ExprKind      | Description                         |
 * |-----------------|---------------|-------------------------------------|
 * | LiteralExpr     | Literal       | Integer, float, string, bool, NULL  |
 * | ColumnRefExpr   | ColumnRef     | Table.column or plain column name   |
 * | BinaryExpr      | Binary        | left op right (comparison or logic) |
 * | UnaryExpr       | Unary         | NOT operand                         |
 *
 * ## Statement hierarchy (Stmt)
 *
 * All statement nodes derive from Stmt and correspond to a single DML or DDL
 * statement parsed from a SQL string:
 *
 * | Concrete type          | StmtKind    | SQL form                          |
 * |------------------------|-------------|-----------------------------------|
 * | SelectStatement        | Select      | SELECT ... FROM ...               |
 * | InsertStatement        | Insert      | INSERT INTO ...                   |
 * | UpdateStatement        | Update      | UPDATE ... SET ...                |
 * | DeleteStatement        | Delete      | DELETE FROM ...                   |
 * | CreateTableStatement   | CreateTable | CREATE TABLE ... (...)            |
 * | DropTableStatement     | DropTable   | DROP TABLE ...                    |
 * | CreateIndexStatement   | CreateIndex | CREATE INDEX ... ON ... (...)     |
 * | DropIndexStatement     | DropIndex   | DROP INDEX ...                    |
 * | BeginStatement              | Begin              | BEGIN [TRANSACTION] / START TRANSACTION |
 * | CommitStatement             | Commit             | COMMIT                            |
 * | RollbackStatement           | Rollback           | ROLLBACK                          |
 * | SavepointStatement          | Savepoint          | SAVEPOINT name                    |
 * | ReleaseSavepointStatement   | ReleaseSavepoint   | RELEASE SAVEPOINT name            |
 * | RollbackToSavepointStatement| RollbackToSavepoint| ROLLBACK TO SAVEPOINT name        |
 *
 * ## Dispatch pattern
 *
 * Callers inspect the discriminator first, then static_cast to the concrete
 * type.  This avoids the overhead of RTTI and dynamic_cast in hot paths:
 *
 * @code
 *   std::unique_ptr<Stmt> stmt = parser.parse(tokens);
 *   if (stmt->kind() == StmtKind::Select) {
 *       auto& sel = static_cast<SelectStatement&>(*stmt);
 *       // access sel.table, sel.where_clause, etc.
 *   }
 * @endcode
 *
 * WHY kind() + static_cast over dynamic_cast: O(1) virtual dispatch on an
 * integer discriminator versus a walk of the type-info hierarchy.  Each
 * concrete node type appears at most once in any one dispatch chain, so the
 * constant factor is negligible and branch prediction is reliable.
 *
 * WHY unique_ptr<Expr> children: every AST node has exactly one owner
 * (the tree itself).  unique_ptr communicates this ownership clearly and
 * handles deep-delete of the whole tree when the root goes out of scope.
 */

namespace minidb {

// ===========================================================================
// Expression discriminator
// ===========================================================================

/**
 * @brief Discriminator for Expr subclasses.
 *
 * Used in place of RTTI / dynamic_cast to identify the concrete subtype of
 * an Expr pointer.  The executor and planner switch on this value and then
 * static_cast to the appropriate concrete type.
 */
enum class ExprKind {
    Literal,   ///< LiteralExpr  — a constant value (int, float, string, bool, NULL).
    ColumnRef, ///< ColumnRefExpr — a reference to a table column.
    Binary,    ///< BinaryExpr   — a binary operation (comparison or logic).
    Unary,     ///< UnaryExpr    — a unary operation (currently only NOT).
    Aggregate  ///< AggregateExpr — an aggregate function call (COUNT/SUM/AVG/MIN/MAX), select-list only.
};

// ===========================================================================
// Expr base
// ===========================================================================

/**
 * @brief Abstract base for all SQL expression nodes.
 *
 * Expressions appear in WHERE clauses, SET assignments, and VALUES lists.
 * All concrete subclasses override kind() and carry their data as public
 * fields so the executor and planner can access them directly after a kind()
 * dispatch without any additional accessor overhead.
 *
 * WHY virtual destructor: the AST is stored via unique_ptr<Expr>; without a
 * virtual destructor the concrete subclass destructor would not be called
 * when the base pointer is deleted, causing undefined behaviour.
 */
struct Expr {
    /**
     * @brief Returns the ExprKind discriminator for this node.
     *
     * @return The ExprKind value that identifies the concrete subclass.
     */
    virtual ExprKind kind() const = 0;

    /** @brief Virtual destructor — required for correct deletion via base pointer. */
    virtual ~Expr() = default;
};

// ===========================================================================
// Literal expression
// ===========================================================================

/**
 * @brief A literal (constant) SQL value: integer, float, string, boolean, or NULL.
 *
 * The wrapped Value's TypeId determines the runtime type:
 *
 * | TypeId          | C++ type | SQL example    |
 * |-----------------|----------|----------------|
 * | TypeId::INTEGER | int32_t  | 42             |
 * | TypeId::BIGINT  | int64_t  | large numbers (parser may promote) |
 * | TypeId::DOUBLE  | double   | 3.14           |
 * | TypeId::VARCHAR | string   | 'hello'        |
 * | TypeId::BOOLEAN | bool     | TRUE / FALSE   |
 * | TypeId::INVALID | n/a      | SQL NULL       |
 *
 * The parser is responsible for combining a leading MINUS token with a
 * following INTEGER_LITERAL or FLOAT_LITERAL token into a single negative
 * LiteralExpr rather than a UnaryExpr wrapping a positive literal.
 */
struct LiteralExpr : Expr {
    /** @brief The constant value represented by this literal node. */
    Value value;

    /**
     * @brief Returns ExprKind::Literal.
     *
     * @return ExprKind::Literal.
     */
    ExprKind kind() const override { return ExprKind::Literal; }

    /**
     * @brief Constructs a LiteralExpr from a Value.
     *
     * @param v  The constant value.  Moved into the node to avoid copying.
     */
    explicit LiteralExpr(Value v) : value(std::move(v)) {}
};

// ===========================================================================
// Column reference expression
// ===========================================================================

/**
 * @brief A reference to a column, optionally qualified with a table name.
 *
 * In the query executor, ColumnRefExpr nodes are resolved against the current
 * row's tuple using the column name (and optionally the table name to
 * disambiguate joins in future phases).
 *
 * Examples:
 *   - "id"   → table_name = "", column_name = "id"
 *   - "t.id" → table_name = "t", column_name = "id"
 */
struct ColumnRefExpr : Expr {
    /**
     * @brief Qualifier table name, or empty string if no qualifier was written.
     *
     * Corresponds to the part before the dot in "table.column" syntax.
     * If no table qualifier is present, this field is an empty string.
     */
    std::string table_name;

    /**
     * @brief The column name as written in the SQL source.
     *
     * Preserves the original casing from the SQL string, matching the
     * behaviour of Tokenizer for IDENTIFIER tokens.
     */
    std::string column_name;

    /**
     * @brief Returns ExprKind::ColumnRef.
     *
     * @return ExprKind::ColumnRef.
     */
    ExprKind kind() const override { return ExprKind::ColumnRef; }

    /**
     * @brief Constructs a ColumnRefExpr with an optional table qualifier.
     *
     * @param tbl  Table qualifier (may be empty).
     * @param col  Column name (must not be empty).
     */
    ColumnRefExpr(std::string tbl, std::string col)
        : table_name(std::move(tbl)), column_name(std::move(col)) {}
};

// ===========================================================================
// Binary expression
// ===========================================================================

/**
 * @brief Operator for a BinaryExpr node.
 *
 * Covers both comparison operators (used to compare two terms) and logical
 * operators (used to combine two boolean sub-expressions).
 */
enum class BinaryOp {
    Eq,  ///< =   (equality comparison)
    Neq, ///< <> or != (inequality comparison)
    Lt,  ///< <   (less-than comparison)
    Gt,  ///< >   (greater-than comparison)
    Leq, ///< <=  (less-than-or-equal comparison)
    Geq, ///< >=  (greater-than-or-equal comparison)
    And, ///< AND (logical conjunction)
    Or   ///< OR  (logical disjunction)
};

/**
 * @brief A binary expression: left op right.
 *
 * Covers comparison operators (=, <>, <, >, <=, >=) and logical operators
 * (AND, OR).  The two operands are heap-allocated and owned by unique_ptr so
 * that the expression tree can be of arbitrary depth without stack overflow
 * risk during construction.
 *
 * WHY unique_ptr children: each child has exactly one parent, so unique_ptr
 * models the ownership precisely and enables automatic deep-delete when the
 * root expression is destroyed.
 */
struct BinaryExpr : Expr {
    /** @brief Left-hand operand. */
    std::unique_ptr<Expr> left;

    /** @brief The binary operator applied to left and right. */
    BinaryOp op;

    /** @brief Right-hand operand. */
    std::unique_ptr<Expr> right;

    /**
     * @brief Returns ExprKind::Binary.
     *
     * @return ExprKind::Binary.
     */
    ExprKind kind() const override { return ExprKind::Binary; }

    /**
     * @brief Constructs a BinaryExpr from two sub-expressions and an operator.
     *
     * @param l  Left-hand operand.  Ownership is transferred to this node.
     * @param o  Binary operator.
     * @param r  Right-hand operand.  Ownership is transferred to this node.
     */
    BinaryExpr(std::unique_ptr<Expr> l, BinaryOp o, std::unique_ptr<Expr> r)
        : left(std::move(l)), op(o), right(std::move(r)) {}
};

// ===========================================================================
// Unary expression
// ===========================================================================

/**
 * @brief Operator for a UnaryExpr node.
 *
 * Currently only NOT is supported; arithmetic negation of literals is folded
 * into LiteralExpr by the parser rather than represented as UnaryExpr.
 */
enum class UnaryOp {
    Not ///< NOT (logical negation of a boolean sub-expression)
};

/**
 * @brief A unary expression: op operand.
 *
 * Currently the only supported unary operator is NOT, which negates a
 * boolean sub-expression in a WHERE clause.
 */
struct UnaryExpr : Expr {
    /** @brief The unary operator applied to the operand. */
    UnaryOp op;

    /** @brief The single operand sub-expression. */
    std::unique_ptr<Expr> operand;

    /**
     * @brief Returns ExprKind::Unary.
     *
     * @return ExprKind::Unary.
     */
    ExprKind kind() const override { return ExprKind::Unary; }

    /**
     * @brief Constructs a UnaryExpr from an operator and a sub-expression.
     *
     * @param o  Unary operator.
     * @param e  Operand sub-expression.  Ownership is transferred to this node.
     */
    UnaryExpr(UnaryOp o, std::unique_ptr<Expr> e)
        : op(o), operand(std::move(e)) {}
};

// ===========================================================================
// Aggregate function expression
// ===========================================================================

/**
 * @brief Identifies which aggregate function an AggregateExpr applies.
 */
enum class AggregateFunc {
    Count, ///< COUNT(*) or COUNT([DISTINCT] expr) — number of rows / distinct values.
    Sum,   ///< SUM([DISTINCT] expr) — sum of a numeric expression across rows.
    Avg,   ///< AVG([DISTINCT] expr) — arithmetic mean of a numeric expression across rows.
    Min,   ///< MIN(expr) — smallest value of a comparable expression across rows. DISTINCT has no effect (ignored by the parser).
    Max    ///< MAX(expr) — largest value of a comparable expression across rows. DISTINCT has no effect (ignored by the parser).
};

/**
 * @brief An aggregate function call: COUNT(*), or FUNC([DISTINCT] argument).
 *
 * Only ever appears directly in a SELECT statement's select list (see
 * SelectStatement::aggregates) — never nested inside a WHERE clause, SET
 * assignment, or as the argument to another AggregateExpr (the parser never
 * constructs one in those positions). This is enforced purely by where the
 * parser looks for aggregate-function syntax, not by any flag on this node
 * itself.
 *
 * Two distinct shapes:
 *  - COUNT(*): `is_count_star == true`, `argument == nullptr`, `distinct ==
 *    false` (DISTINCT * is not valid SQL and the parser rejects it).
 *  - Every other case (including COUNT(col)): `is_count_star == false`,
 *    `argument` is the expression to aggregate (most commonly a
 *    ColumnRefExpr, but the parser accepts any expression here, exactly as
 *    WHERE clauses do), and `distinct` is true iff the DISTINCT keyword
 *    preceded the argument.
 *
 * WHY argument is a general Expr rather than restricted to ColumnRefExpr:
 * reuses the exact same ExprEvaluator::evaluate() path WHERE clauses
 * already use (see executor/expr_evaluator.hpp) — an AggregateExecutor
 * evaluates `argument` against each child row exactly like FilterExecutor
 * evaluates a predicate, with no special-casing needed for "is this a bare
 * column or a more complex expression".
 */
struct AggregateExpr : Expr {
    /** @brief Which aggregate function this call invokes. */
    AggregateFunc func;

    /**
     * @brief True only for the special COUNT(*) form.
     *
     * When true, `argument` is nullptr and `distinct` is false - every row
     * from the child counts, with no per-row expression evaluation at all.
     * Always false for every other AggregateFunc value and for COUNT(col)/
     * COUNT(DISTINCT col).
     */
    bool is_count_star = false;

    /**
     * @brief True iff DISTINCT preceded the argument (e.g. COUNT(DISTINCT col)).
     *
     * Always false when is_count_star is true. Meaningful for Count/Sum/Avg
     * (changes which values are accumulated); the parser accepts but the
     * planner/executor ignore it for Min/Max (DISTINCT cannot change a
     * minimum or maximum).
     */
    bool distinct = false;

    /**
     * @brief The expression to aggregate, or nullptr iff is_count_star.
     *
     * Evaluated once per child row via ExprEvaluator, exactly like a WHERE
     * clause predicate.
     */
    std::unique_ptr<Expr> argument;

    /**
     * @brief Returns ExprKind::Aggregate.
     *
     * @return ExprKind::Aggregate.
     */
    ExprKind kind() const override { return ExprKind::Aggregate; }

    /**
     * @brief Constructs an AggregateExpr.
     *
     * @param f Which aggregate function this call invokes.
     * @param count_star True for the special COUNT(*) form; @p arg must be
     *        nullptr and @p dist must be false when this is true.
     * @param dist True iff DISTINCT preceded the argument.
     * @param arg The expression to aggregate; nullptr iff @p count_star is true.
     */
    AggregateExpr(AggregateFunc f, bool count_star, bool dist, std::unique_ptr<Expr> arg)
        : func(f), is_count_star(count_star), distinct(dist), argument(std::move(arg)) {}
};

// ===========================================================================
// Statement discriminator
// ===========================================================================

/**
 * @brief Discriminator for Stmt subclasses.
 *
 * Callers inspect this value first and then static_cast to the concrete
 * statement type.  This avoids RTTI overhead in the query planner and
 * executor hot paths.
 */
enum class StmtKind {
    Select,      ///< SelectStatement      — SELECT ... FROM ...
    Insert,      ///< InsertStatement      — INSERT INTO ...
    Update,      ///< UpdateStatement      — UPDATE ... SET ...
    Delete,      ///< DeleteStatement      — DELETE FROM ...
    CreateTable, ///< CreateTableStatement — CREATE TABLE ...
    DropTable,   ///< DropTableStatement   — DROP TABLE ...
    CreateIndex, ///< CreateIndexStatement — CREATE INDEX ...
    DropIndex,   ///< DropIndexStatement   — DROP INDEX ...
    Begin,               ///< BeginStatement              — BEGIN [TRANSACTION] / START TRANSACTION
    Commit,              ///< CommitStatement             — COMMIT
    Rollback,            ///< RollbackStatement            — ROLLBACK
    Savepoint,           ///< SavepointStatement           — SAVEPOINT name
    ReleaseSavepoint,    ///< ReleaseSavepointStatement    — RELEASE SAVEPOINT name
    RollbackToSavepoint  ///< RollbackToSavepointStatement — ROLLBACK TO SAVEPOINT name
};

// ===========================================================================
// Stmt base
// ===========================================================================

/**
 * @brief Abstract base for all SQL statement nodes.
 *
 * Each concrete subclass corresponds to exactly one DML or DDL statement
 * type.  The dispatcher pattern is: inspect kind(), then static_cast to the
 * concrete type.  See the @file docblock for an extended example.
 *
 * WHY virtual destructor: statements are stored and transferred via
 * unique_ptr<Stmt>; correct destruction of the concrete subclass requires a
 * virtual destructor in the base.
 */
struct Stmt {
    /**
     * @brief Returns the StmtKind discriminator for this statement node.
     *
     * @return The StmtKind value that identifies the concrete subclass.
     */
    virtual StmtKind kind() const = 0;

    /** @brief Virtual destructor — required for correct deletion via base pointer. */
    virtual ~Stmt() = default;
};

// ===========================================================================
// Helper types used by statement nodes
// ===========================================================================

/**
 * @brief Column definition as it appears in a CREATE TABLE statement.
 *
 * Mirrors the Catalog's Column struct but is intentionally self-contained so
 * that the parser module does not depend on the Catalog module.  The executor
 * converts ColumnDef into a Catalog Column when executing a CREATE TABLE
 * statement.
 *
 * WHY duplicate: keeping the parser independent of the catalog layer allows
 * the parser to be unit-tested and compiled without the catalog and storage
 * layers, reducing build times and coupling.
 */
struct ColumnDef {
    /** @brief Column name as written in the SQL source. */
    std::string name;

    /** @brief Data type of the column (mapped from a SQL type keyword). */
    TypeId type;

    /**
     * @brief For VARCHAR(n): maximum byte length of stored strings.
     *
     * Must be greater than zero for TypeId::VARCHAR.  For all other fixed-size
     * types (INTEGER, BIGINT, DOUBLE, etc.) this field is 0; the serialised
     * width is implied by the type.
     */
    uint32_t length;

    /**
     * @brief Whether the column may contain SQL NULL values.
     *
     * Defaults to true (NULL allowed) unless the NOT NULL constraint is
     * specified in the column definition.
     */
    bool nullable;

    /**
     * @brief Whether this column is the table's primary key.
     *
     * Defaults to false.  Only one column per table may be the primary key.
     */
    bool primary_key;
};

/**
 * @brief A single column reference in an ORDER BY clause.
 *
 * The executor resolves the column name against the table schema to determine
 * the sort key, then applies the direction flag.
 */
struct OrderByClause {
    /**
     * @brief Optional table qualifier for `column`, from `table.column`
     *        syntax (Phase 4c-1b+). Empty if unqualified - the only form
     *        that existed before JOIN, and still the overwhelmingly common
     *        case for a non-join query. Parsed by Parser::
     *        parse_qualified_column_name() and resolved the same way
     *        ColumnRefExpr::table_name is - see Planner::plan_select()'s
     *        docs and ExprEvaluator::evaluate_column_ref()'s resolution
     *        algorithm, which this field's resolution mirrors.
     */
    std::string table_name;

    /** @brief Name of the column to sort by. */
    std::string column;

    /**
     * @brief Sort direction.
     *
     * true = ASC (ascending, the SQL default); false = DESC (descending).
     */
    bool ascending;
};

/**
 * @brief A single SET assignment in an UPDATE statement: column_name = value_expr.
 *
 * Assignment is move-only because it owns a unique_ptr<Expr> for the right-hand
 * side value expression.  std::vector<Assignment> handles this correctly via
 * move semantics when the vector grows or is stored in the UpdateStatement.
 *
 * WHY move-only: unique_ptr cannot be copied; deleting copy operations makes
 * the constraint explicit at the type level so the compiler catches accidental
 * copies at call sites rather than producing a cryptic link error.
 */
struct Assignment {
    /** @brief Name of the column being assigned. */
    std::string column;

    /**
     * @brief The new value expression for the column.
     *
     * Ownership belongs to this Assignment.  The executor evaluates this
     * expression against the current row context to compute the new value.
     */
    std::unique_ptr<Expr> value;

    /**
     * @brief Constructs an Assignment from a column name and a value expression.
     *
     * @param col  Name of the column to update.
     * @param val  Value expression.  Ownership is transferred to this Assignment.
     */
    Assignment(std::string col, std::unique_ptr<Expr> val)
        : column(std::move(col)), value(std::move(val)) {}

    /** @brief Move constructor (required because of the unique_ptr member). */
    Assignment(Assignment&&) = default;

    /** @brief Move assignment operator (required because of the unique_ptr member). */
    Assignment& operator=(Assignment&&) = default;

    /** @brief Copy constructor deleted — Assignment is move-only. */
    Assignment(const Assignment&) = delete;

    /** @brief Copy assignment deleted — Assignment is move-only. */
    Assignment& operator=(const Assignment&) = delete;
};

// ===========================================================================
// Select-list item (plain column or aggregate call)
// ===========================================================================

/**
 * @brief Discriminates which field of a SelectItem is valid.
 */
enum class SelectItemKind {
    Column,    ///< A plain column reference - column_name is valid, aggregate is nullptr.
    Aggregate  ///< An aggregate function call - aggregate is valid, column_name is empty.
};

/**
 * @brief One item in a SELECT statement's non-star projection list, in the
 *        exact order it was written in the SQL.
 *
 * Replaces what used to be two separate, non-interleaved vectors (a plain
 * `columns` list and a separate `aggregates` list) - SQL allows a plain
 * column and an aggregate call to appear in EITHER order in the same
 * SELECT list (e.g. both `SELECT dept, COUNT(*) FROM t GROUP BY dept` and
 * `SELECT COUNT(*), dept FROM t GROUP BY dept` are valid and produce
 * differently-ordered output columns), so SelectStatement::select_items is
 * a single, order-preserving vector instead.
 *
 * Two distinct shapes, discriminated by item_kind:
 *  - Column: `column_name` (and optionally `table_name`) is the column's
 *    name as written; `aggregate` is nullptr.
 *  - Aggregate: `aggregate` is the parsed function call; `column_name`
 *    and `table_name` are empty.
 */
struct SelectItem {
    /** @brief Which field of this item is valid. */
    SelectItemKind item_kind{};

    /**
     * @brief Optional table qualifier for `column_name`, from
     *        `table.column` syntax (Phase 4c-1b+). Empty if unqualified,
     *        or if item_kind == SelectItemKind::Aggregate. Parsed by
     *        Parser::parse_qualified_column_name() and resolved the same
     *        way ColumnRefExpr::table_name is - see
     *        OrderByClause::table_name's docs for the cross-reference to
     *        exactly how this is resolved.
     */
    std::string table_name;

    /** @brief The column's name, valid iff item_kind == SelectItemKind::Column. */
    std::string column_name;

    /** @brief The aggregate call, valid iff item_kind == SelectItemKind::Aggregate. */
    std::unique_ptr<AggregateExpr> aggregate;
};

/**
 * @brief A single column reference in a GROUP BY clause.
 *
 * Mirrors OrderByClause's shape (table_name + column_name) rather than a
 * bare `std::string` (the pre-4c-1b representation), for the same reason:
 * once a JOIN is present, a GROUP BY column may need a table qualifier to
 * resolve unambiguously (e.g. `GROUP BY d.name` when both joined tables
 * have a `name` column) - see SelectStatement::group_by's docs.
 */
struct GroupByItem {
    /**
     * @brief Optional table qualifier, from `table.column` syntax. Empty
     *        if unqualified. Parsed by Parser::parse_qualified_column_name()
     *        and resolved the same way ColumnRefExpr::table_name is.
     */
    std::string table_name;

    /** @brief The column name to group by. */
    std::string column_name;
};

// ===========================================================================
// JOIN clause
// ===========================================================================

/**
 * @brief Kind of JOIN a JoinClause performs.
 *
 * Inner: a row is produced only when on_condition matches at least one
 * row on the joined ("right") side - this is the only kind that existed
 * before Phase 4c-2a.
 *
 * LeftOuter (Phase 4c-2a+): every row produced by the LEFT side appears
 * in the output at least once - if on_condition matches one or more
 * right-side rows, one combined row per match is produced (identical to
 * Inner); if it matches NONE, exactly one row is still produced, with
 * every right-side column filled with a transient SQL NULL Value (never
 * persisted to disk - see JoinPlanNode's "LEFT OUTER unmatched rows"
 * docs and JoinExecutor's class docs for the exact mechanism). Whether a
 * NULL produced this way can be meaningfully compared (in a WHERE/ON/
 * HAVING/ORDER BY further up the plan tree) is governed by Phase 4c-2b's
 * three-valued logic, NOT by this phase - Phase 4c-2a only makes LEFT
 * OUTER JOIN's unmatched-row SHAPE correct (the right columns exist and
 * display as NULL); see ExprEvaluator::compare_values()/evaluate_binary()'s
 * docs for the comparison semantics layered on top in 4c-2b.
 *
 * No RIGHT OUTER or FULL OUTER JOIN exists (always expressible by
 * swapping which table is written first and using LEFT OUTER instead -
 * not added as separate syntax to keep this grammar's surface small). No
 * CROSS JOIN / comma-join / USING(...) shorthand exists at all - every
 * join in this engine is an explicit `JOIN ... ON ...`.
 */
enum class JoinKind { Inner, LeftOuter };

/**
 * @brief One JOIN clause within a SELECT's FROM list:
 *        `(([INNER] JOIN) | (LEFT [OUTER] JOIN)) table_name
 *        [[AS] table_alias] ON on_condition`.
 *
 * The ON condition is mandatory - ParseError if it is missing. See
 * SelectStatement::joins' docs for how a chain of these clauses combines
 * with the FROM table into a left-deep join tree (Phase 4c-2a+: any
 * number of clauses, freely mixing Inner and LeftOuter), and
 * SelectStatement::table_alias's docs for the "effective name" rule
 * table_alias implies.
 */
struct JoinClause {
    /** @brief Inner for a bare JOIN/INNER JOIN; LeftOuter for LEFT [OUTER] JOIN. */
    JoinKind kind{};

    /** @brief Name of the table to join in. */
    std::string table_name;

    /**
     * @brief Optional alias for table_name, from `[AS] table_alias`.
     *        Empty if no alias was written - see SelectStatement::
     *        table_alias's docs for the "effective name" rule this implies
     *        (table_alias if non-empty, else table_name itself).
     */
    std::string table_alias;

    /**
     * @brief The ON condition - a boolean expression evaluated against
     *        the COMBINED row (every column from every table joined so
     *        far, including this clause's table_name, all alias-
     *        qualified - see Planner::plan_select()'s docs for exactly
     *        how column references within this expression are resolved).
     *        Never nullptr - the Parser requires ON for every JoinClause.
     */
    std::unique_ptr<Expr> on_condition;
};

// ===========================================================================
// Concrete statement types
// ===========================================================================

/**
 * @brief AST node for a SELECT statement.
 *
 * Represents: SELECT [DISTINCT] (* | item [, item] ...)
 *             FROM table [[AS] table_alias]
 *               [JOIN table2 [[AS] alias2] ON cond2] ...
 *             [WHERE expr]
 *             [GROUP BY col [, col] ...]
 *             [HAVING expr]
 *             [ORDER BY col [ASC|DESC] [, ...]]
 *             [LIMIT n [OFFSET m]]
 *
 * where each select-list `item` is either a plain column name or an
 * aggregate function call (COUNT/SUM/AVG/MIN/MAX) - see SelectItem.
 *
 * If select_star is true, select_items is empty and all columns of the
 * table (or, for a JOIN query, every joined table, in FROM/JOIN order)
 * are projected. If select_star is false, select_items contains the
 * select list in SQL source order - see select_items' own docs for the
 * three distinct query shapes this can represent (plain projection,
 * whole-table aggregate, or grouped aggregate) and what each one currently
 * allows/forbids elsewhere in this statement.
 *
 * A JOIN query (joins non-empty) combines with any of those three shapes
 * orthogonally - e.g. a grouped aggregate over a 2-table join is valid
 * (`SELECT e.dept, COUNT(*) FROM employees e JOIN departments d ON ...
 * GROUP BY e.dept`) - the FROM/JOIN chain is resolved first, entirely
 * independently of which of the three SELECT-list shapes follows it.
 */
struct SelectStatement : Stmt {
    /**
     * @brief Whether DISTINCT was specified.
     *
     * When true, the executor must deduplicate result rows before returning
     * them to the caller.
     */
    bool distinct = false;

    /**
     * @brief Whether the projection is SELECT *.
     *
     * When true, select_items is empty and all columns are projected.
     * When false, select_items contains the explicit select list.
     */
    bool select_star = false;

    /**
     * @brief The select list, in SQL source order. Empty iff select_star is true.
     *
     * Three distinct shapes, all syntactically legal (the Parser does not
     * disambiguate between them - see Planner::plan_select()'s dispatch,
     * which inspects this field together with group_by):
     *
     *  - **Plain projection** (the overwhelmingly common case): every item
     *    is SelectItemKind::Column, and group_by is empty. Handled by the
     *    pre-existing ordinary SELECT path, unchanged since before
     *    aggregates existed.
     *  - **Whole-table aggregate**: every item is SelectItemKind::Aggregate,
     *    and group_by is empty. The query always produces exactly one
     *    result row. Handled by Planner::plan_select_aggregate(). Planner
     *    raises PlanError if order_by is non-empty or limit/offset is not
     *    -1 (meaningless against a single row), and raises PlanError for
     *    any SelectItemKind::Column item (a plain column has no defined
     *    value without a GROUP BY).
     *  - **Grouped aggregate**: group_by is non-empty; items may freely mix
     *    SelectItemKind::Column and SelectItemKind::Aggregate in any order.
     *    The query produces one result row per distinct combination of
     *    group_by column values present in the (filtered) input - zero
     *    rows if the filtered input itself is empty (unlike the
     *    whole-table aggregate case, which always produces exactly one row
     *    even for zero input rows - there is no "the one group" to fall
     *    back to here). Handled by Planner::plan_select_group_by(), which
     *    raises PlanError if any SelectItemKind::Column item's column_name
     *    does not appear in group_by (every plain output column must be a
     *    grouping key - SQL's standard rule), or if select_star is true.
     *    ORDER BY/LIMIT/OFFSET ARE allowed here (unlike the whole-table
     *    case) since multiple result rows are now meaningfully orderable/
     *    limitable.
     */
    std::vector<SelectItem> select_items;

    /**
     * @brief GROUP BY columns, in SQL source order. Empty if no GROUP BY
     *        clause was written.
     *
     * Non-empty marks this as a "grouped aggregate" query - see
     * select_items' docs for what that implies. Each item is resolved
     * against the FROM/JOIN subtree's combined schema by Planner::
     * plan_select_group_by() (via check_column_resolves_or_throw(), which
     * honors each item's optional table_name qualifier exactly like a
     * WHERE/ON clause's ColumnRefExpr does), which raises PlanError if any
     * item does not resolve to exactly one column.
     */
    std::vector<GroupByItem> group_by;

    /**
     * @brief HAVING clause filter expression, or nullptr if absent.
     *
     * Unlike where_clause, this expression tree MAY contain AggregateExpr
     * nodes anywhere a sub-expression is expected (e.g. `HAVING COUNT(*) >
     * 5`) - Parser::parse_term() recognizes aggregate-call syntax in any
     * expression position, not just the top-level select list (see
     * parse_select_list() vs. parse_term()'s docs), specifically so this
     * field can hold them. An aggregate referenced here does NOT need to
     * already appear in select_items - `SELECT dept FROM t GROUP BY dept
     * HAVING COUNT(*) > 5` is valid even though COUNT(*) is never
     * projected - see Planner::plan_select_group_by()/
     * plan_select_aggregate()'s docs for how each aggregate referenced
     * here is computed and matched back to this same expression tree at
     * execution time (by node pointer identity, via
     * ExprEvaluator's optional aggregate-value side table).
     *
     * Only valid (Planner-checked, not Parser-checked) when this is a
     * whole-table aggregate or grouped aggregate query (select_items
     * contains at least one Aggregate item, or group_by is non-empty) -
     * Planner::plan_select() raises PlanError for a non-null having_clause
     * on the ordinary (ungrouped, non-aggregate) SELECT path, since
     * HAVING has no defined meaning there.
     *
     * For a whole-table aggregate query specifically (group_by empty),
     * a having_clause that evaluates to false makes the query produce
     * ZERO result rows instead of its usual exactly-one - see
     * AggregatePlanNode's updated docs for this exception to its
     * normally-always-one-row behavior.
     */
    std::unique_ptr<Expr> having_clause;

    /** @brief Name of the table to read from. */
    std::string table;

    /**
     * @brief Optional alias for `table`, from `FROM table [AS] alias`.
     *        Empty if no alias was written.
     *
     * For an ordinary, non-join query (`joins` empty), this field is
     * parsed but never needed - Planner::plan_select() has only one
     * table's columns to resolve, so no qualifier is ever required to
     * disambiguate anything (a `t.col` reference still parses, via
     * ColumnRefExpr::table_name, but is resolved by column name alone,
     * exactly as before this field existed - see
     * ExprEvaluator::evaluate_column_ref()'s docs).
     *
     * It becomes meaningful once `joins` is non-empty: every table in the
     * FROM/JOIN chain needs a name other expressions can use to
     * disambiguate a column that exists in more than one of them (e.g.
     * `e.id` vs `d.id` when both `employees` and `departments` have an
     * `id` column). The "effective name" used for this purpose is
     * `table_alias` if non-empty, else `table` itself - see
     * Planner::plan_select()'s docs for exactly how this drives column
     * resolution, and JoinClause::table_alias for the identical rule
     * applied to each joined table.
     */
    std::string table_alias;

    /**
     * @brief JOIN clauses following `table`, in SQL source order. Empty
     *        iff this is an ordinary, non-join query - the overwhelming
     *        majority of queries, and the only shape Planner::plan_select()
     *        supported before this field existed.
     *
     * `table` plus every entry here together form an ordered chain of
     * tables - Planner::plan_select() builds a LEFT-DEEP join tree from
     * them: the first JoinClause joins `table` with its own table_name;
     * the second JoinClause joins THAT pair's combined result with its
     * own table_name; and so on. See JoinPlanNode's docs (plan_node.hpp)
     * for the resulting plan shape.
     *
     * Every "effective name" (table_alias-or-table_name, per `table`'s
     * own docs) across `table` and every entry here must be distinct -
     * Planner::plan_select() raises PlanError ("duplicate table alias")
     * otherwise. A SELF-JOIN (the same real table name appearing more
     * than once) is allowed as long as their effective names differ
     * (e.g. `FROM employees e1 JOIN employees e2 ON ...`).
     */
    std::vector<JoinClause> joins;

    /**
     * @brief WHERE clause filter expression, or nullptr if absent.
     *
     * When non-null, the executor evaluates this expression for each row
     * and includes only rows for which the expression yields true.
     */
    std::unique_ptr<Expr> where_clause;

    /**
     * @brief ORDER BY sort keys, in the order they appear in the SQL.
     *
     * Empty if no ORDER BY clause was specified.  The executor applies
     * the sort keys left-to-right (primary key first).
     */
    std::vector<OrderByClause> order_by;

    /**
     * @brief Maximum number of rows to return, or -1 if no LIMIT clause.
     *
     * The value -1 means "no limit"; any non-negative value caps the result
     * set.  Combined with offset, this supports pagination.
     */
    int64_t limit = -1;

    /**
     * @brief Number of rows to skip before returning results, or -1 if absent.
     *
     * The value -1 means "no offset" (equivalent to OFFSET 0).  Used in
     * conjunction with limit to implement keyset or offset-based pagination.
     */
    int64_t offset = -1;

    /**
     * @brief Returns StmtKind::Select.
     *
     * @return StmtKind::Select.
     */
    StmtKind kind() const override { return StmtKind::Select; }
};

/**
 * @brief AST node for an INSERT statement.
 *
 * Represents: INSERT INTO table [(col [, col] ...)] VALUES (val [, val] ...)
 *
 * If the optional column list is omitted in the SQL, the columns vector is
 * empty and the executor assigns values to columns in schema order.
 */
struct InsertStatement : Stmt {
    /** @brief Name of the target table. */
    std::string table;

    /**
     * @brief Explicit column list, or empty if no column list was written.
     *
     * When non-empty, values are assigned to columns by position: values[i]
     * goes into columns[i].  When empty, values are assigned to columns in
     * the table's schema order.
     */
    std::vector<std::string> columns;

    /**
     * @brief Value expressions, one per column (in the order listed in SQL).
     *
     * Each element is evaluated by the executor to produce the actual value
     * to insert.  In practice these are LiteralExpr nodes for simple INSERT
     * statements, but the grammar permits any expression.
     */
    std::vector<std::unique_ptr<Expr>> values;

    /**
     * @brief Returns StmtKind::Insert.
     *
     * @return StmtKind::Insert.
     */
    StmtKind kind() const override { return StmtKind::Insert; }
};

/**
 * @brief AST node for an UPDATE statement.
 *
 * Represents: UPDATE table SET col = val [, col = val ...] [WHERE expr]
 *
 * The executor evaluates each assignment's value expression against the
 * current row, applies the WHERE filter, and writes back the modified rows.
 */
struct UpdateStatement : Stmt {
    /** @brief Name of the table to update. */
    std::string table;

    /**
     * @brief List of column assignments to apply, in SQL source order.
     *
     * Must contain at least one assignment (guaranteed by the parser).
     * Each assignment is move-only due to its unique_ptr<Expr> value.
     */
    std::vector<Assignment> assignments;

    /**
     * @brief WHERE clause filter expression, or nullptr if absent.
     *
     * When nullptr, all rows in the table are updated.
     * When non-null, only rows for which the expression yields true are updated.
     */
    std::unique_ptr<Expr> where_clause;

    /**
     * @brief Returns StmtKind::Update.
     *
     * @return StmtKind::Update.
     */
    StmtKind kind() const override { return StmtKind::Update; }
};

/**
 * @brief AST node for a DELETE statement.
 *
 * Represents: DELETE FROM table [WHERE expr]
 *
 * Without a WHERE clause, all rows in the table are deleted.
 */
struct DeleteStatement : Stmt {
    /** @brief Name of the table to delete rows from. */
    std::string table;

    /**
     * @brief WHERE clause filter expression, or nullptr if absent.
     *
     * When nullptr, all rows are deleted.
     * When non-null, only rows for which the expression yields true are deleted.
     */
    std::unique_ptr<Expr> where_clause;

    /**
     * @brief Returns StmtKind::Delete.
     *
     * @return StmtKind::Delete.
     */
    StmtKind kind() const override { return StmtKind::Delete; }
};

/**
 * @brief AST node for a CREATE TABLE statement.
 *
 * Represents: CREATE TABLE table (col_def [, col_def] ...)
 *
 * The executor forwards the column definitions to the Catalog to register
 * the new table schema and allocate an initial page for the table heap.
 */
struct CreateTableStatement : Stmt {
    /** @brief Name of the table to create. */
    std::string table;

    /**
     * @brief Ordered list of column definitions.
     *
     * Must contain at least one definition (guaranteed by the parser).
     * Column order determines the physical layout in stored tuples.
     */
    std::vector<ColumnDef> columns;

    /**
     * @brief Returns StmtKind::CreateTable.
     *
     * @return StmtKind::CreateTable.
     */
    StmtKind kind() const override { return StmtKind::CreateTable; }
};

/**
 * @brief AST node for a DROP TABLE statement.
 *
 * Represents: DROP TABLE table
 *
 * The executor removes the table's schema from the Catalog and frees all
 * pages belonging to the table heap.
 */
struct DropTableStatement : Stmt {
    /** @brief Name of the table to drop. */
    std::string table;

    /**
     * @brief Returns StmtKind::DropTable.
     *
     * @return StmtKind::DropTable.
     */
    StmtKind kind() const override { return StmtKind::DropTable; }
};

/**
 * @brief AST node for a CREATE INDEX statement.
 *
 * Represents: CREATE INDEX index_name ON table (column)
 *
 * The executor creates a B+Tree index on the specified column by calling
 * Catalog::create_index().  Only single-column indexes are supported in
 * this phase.
 */
struct CreateIndexStatement : Stmt {
    /** @brief Name to assign to the new index. */
    std::string index_name;

    /** @brief Name of the table on which the index is created. */
    std::string table;

    /**
     * @brief Name of the single column being indexed.
     *
     * Only single-column indexes are supported in Phase 2.
     * Multi-column composite indexes are reserved for a later phase.
     */
    std::string column;

    /**
     * @brief Returns StmtKind::CreateIndex.
     *
     * @return StmtKind::CreateIndex.
     */
    StmtKind kind() const override { return StmtKind::CreateIndex; }
};

/**
 * @brief AST node for a DROP INDEX statement.
 *
 * Represents: DROP INDEX index_name
 *
 * The executor removes the index's metadata from the Catalog and destroys
 * its in-memory BPlusTree by calling Catalog::drop_index(). Unlike DROP
 * TABLE, this never references a table name directly - an index name alone
 * is enough to look it up (the Catalog enforces unique index names across
 * the whole database, not just per table).
 */
struct DropIndexStatement : Stmt {
    /** @brief Name of the index to drop. */
    std::string index_name;

    /**
     * @brief Returns StmtKind::DropIndex.
     *
     * @return StmtKind::DropIndex.
     */
    StmtKind kind() const override { return StmtKind::DropIndex; }
};

// ===========================================================================
// Transaction control statements
// ===========================================================================

/**
 * @brief AST node for a BEGIN statement.
 *
 * Represents: BEGIN, BEGIN TRANSACTION, or START TRANSACTION (all three are
 * synonyms with identical effect - the optional TRANSACTION keyword and the
 * START/BEGIN choice carry no semantic difference, so Parser::parse_begin()
 * folds all three spellings into this same node).
 *
 * Carries no data of its own - ExecutorEngine::run() (Module 9) recognizes
 * this StmtKind immediately after parsing. If no explicit transaction is
 * already open, it starts a new one via TransactionManager, bypassing the
 * Planner/Optimizer/Executor pipeline entirely (a transaction-control
 * statement does not reference any table, so there is nothing to plan). If
 * an explicit transaction is ALREADY open, this is a *nested* BEGIN -
 * ExecutorEngine::handle_begin() pushes an unnamed (implicit) savepoint
 * onto that Transaction instead of erroring, so the next bare COMMIT/
 * ROLLBACK closes just this nested level rather than the whole transaction.
 * See executor_engine.hpp's class-level docs for the full explicit-
 * transaction lifecycle this enables, and Transaction::push_savepoint()'s
 * docs for the implicit-savepoint mechanics.
 */
struct BeginStatement : Stmt {
    /**
     * @brief Returns StmtKind::Begin.
     *
     * @return StmtKind::Begin.
     */
    StmtKind kind() const override { return StmtKind::Begin; }
};

/**
 * @brief AST node for a COMMIT statement.
 *
 * Represents: COMMIT
 *
 * Carries no data of its own - ExecutorEngine::run() recognizes this
 * StmtKind. If the currently-open explicit Transaction has an *implicit*
 * (unnamed) savepoint on top of its savepoint stack - i.e. this COMMIT is
 * closing a nested BEGIN rather than the outermost one - it only pops that
 * savepoint, leaving the real Transaction open. Otherwise it commits the
 * Transaction for real (an error if none is open), bypassing the Planner/
 * Optimizer/Executor pipeline. See executor_engine.hpp's
 * ExecutorEngine::handle_commit() docs for the full decision rule,
 * including why a *named* savepoint on top does NOT trigger the nested-pop
 * behavior (matching standard SQL: SAVEPOINT never changes what a bare
 * COMMIT/ROLLBACK does - only ROLLBACK TO SAVEPOINT/RELEASE SAVEPOINT,
 * which target a savepoint by explicit name, do).
 */
struct CommitStatement : Stmt {
    /**
     * @brief Returns StmtKind::Commit.
     *
     * @return StmtKind::Commit.
     */
    StmtKind kind() const override { return StmtKind::Commit; }
};

/**
 * @brief AST node for a ROLLBACK statement (whole-transaction form).
 *
 * Represents: ROLLBACK
 *
 * Carries no data of its own. Mirrors CommitStatement's nested-vs-outermost
 * decision rule (see its docs): if the currently-open explicit Transaction
 * has an implicit savepoint on top, this only undoes writes back to that
 * savepoint and pops it; otherwise it undoes every write the Transaction
 * made (an error if none is open) and aborts it - see
 * executor_engine.hpp's class-level docs for why this undo logic lives
 * there rather than in TransactionManager::abort().
 *
 * Distinct from RollbackToSavepointStatement ("ROLLBACK TO SAVEPOINT
 * name"), which always targets a specific *named* savepoint regardless of
 * nesting and never ends the transaction.
 */
struct RollbackStatement : Stmt {
    /**
     * @brief Returns StmtKind::Rollback.
     *
     * @return StmtKind::Rollback.
     */
    StmtKind kind() const override { return StmtKind::Rollback; }
};

/**
 * @brief AST node for a SAVEPOINT statement.
 *
 * Represents: SAVEPOINT name
 *
 * ExecutorEngine::handle_savepoint() pushes a new, *named* savepoint onto
 * the currently-open explicit Transaction's savepoint stack (an error if no
 * explicit transaction is open). If a savepoint with this name already
 * exists, the new one shadows it - ROLLBACK TO SAVEPOINT/RELEASE SAVEPOINT
 * always target the MOST RECENTLY pushed savepoint with a given name,
 * matching SQLite's behavior. Does not itself change any data.
 */
struct SavepointStatement : Stmt {
    /** Name of the savepoint to create. Never empty (the parser requires an identifier). */
    std::string name;

    /**
     * @brief Returns StmtKind::Savepoint.
     *
     * @return StmtKind::Savepoint.
     */
    StmtKind kind() const override { return StmtKind::Savepoint; }
};

/**
 * @brief AST node for a RELEASE SAVEPOINT statement.
 *
 * Represents: RELEASE SAVEPOINT name
 *
 * ExecutorEngine::handle_release_savepoint() discards the named savepoint
 * AND every savepoint pushed after it (matching standard SQL: releasing an
 * outer savepoint also releases everything nested inside it), without
 * undoing any data - the writes made since that savepoint remain part of
 * the enclosing transaction. An error if no explicit transaction is open,
 * or if no savepoint with this name exists.
 */
struct ReleaseSavepointStatement : Stmt {
    /** Name of the savepoint to release. Never empty (the parser requires an identifier). */
    std::string name;

    /**
     * @brief Returns StmtKind::ReleaseSavepoint.
     *
     * @return StmtKind::ReleaseSavepoint.
     */
    StmtKind kind() const override { return StmtKind::ReleaseSavepoint; }
};

/**
 * @brief AST node for a ROLLBACK TO SAVEPOINT statement.
 *
 * Represents: ROLLBACK TO SAVEPOINT name
 *
 * ExecutorEngine::handle_rollback_to_savepoint() undoes every write made
 * since the named savepoint was created (in reverse order, reusing the
 * same per-record undo logic as a whole-transaction ROLLBACK) and discards
 * every savepoint pushed after it - but, unlike RELEASE SAVEPOINT, keeps
 * the named savepoint itself active, so it can be rolled back to again
 * later. Does not end the transaction and does not release any locks. An
 * error if no explicit transaction is open, or if no savepoint with this
 * name exists.
 */
struct RollbackToSavepointStatement : Stmt {
    /** Name of the savepoint to roll back to. Never empty (the parser requires an identifier). */
    std::string name;

    /**
     * @brief Returns StmtKind::RollbackToSavepoint.
     *
     * @return StmtKind::RollbackToSavepoint.
     */
    StmtKind kind() const override { return StmtKind::RollbackToSavepoint; }
};

}  // namespace minidb
