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
// Concrete statement types
// ===========================================================================

/**
 * @brief AST node for a SELECT statement.
 *
 * Represents: SELECT [DISTINCT] (* | col [, col] ... | agg_call [, agg_call] ...) FROM table
 *             [WHERE expr]
 *             [ORDER BY col [ASC|DESC] [, ...]]
 *             [LIMIT n [OFFSET m]]
 *
 * If select_star is true, the columns vector is empty and all columns of the
 * table are projected. If select_star is false and aggregates is empty,
 * columns contains the explicit list of column names in the order they
 * appear in the SQL. If aggregates is non-empty, this is an aggregate
 * query - see the aggregates field's own docs for what that implies and
 * what is and is not currently allowed alongside it.
 */
struct SelectStatement : Stmt {
    /**
     * @brief Whether DISTINCT was specified.
     *
     * When true, the executor must deduplicate result rows before returning
     * them to the caller.
     */
    bool distinct;

    /**
     * @brief Whether the projection is SELECT *.
     *
     * When true, columns is empty and all columns are projected.
     * When false, columns contains the explicit column list (unless this is
     * an aggregate query - see the aggregates field).
     */
    bool select_star;

    /**
     * @brief Explicit column list for non-star SELECT.
     *
     * Non-empty only when select_star is false AND aggregates is empty. The
     * names preserve the original casing written in the SQL source.
     */
    std::vector<std::string> columns;

    /**
     * @brief Aggregate function calls in the select list, in the order they
     *        appear in the SQL (e.g. `SELECT COUNT(*), AVG(salary) FROM t`
     *        produces two entries here).
     *
     * Empty for an ordinary (non-aggregate) query - the overwhelmingly
     * common case, handled entirely by select_star/columns exactly as
     * before this field existed. Non-empty marks this as an aggregate
     * query, which the Parser allows syntactically but the Planner
     * currently restricts further (no GROUP BY clause exists yet - that is
     * a future phase):
     *
     *  - select_star must be false and columns must be empty: a query
     *    cannot mix aggregate and plain-column select-list items without a
     *    GROUP BY to make the plain columns well-defined. The Parser does
     *    NOT enforce this (it would happily parse `SELECT dept, COUNT(*)
     *    FROM t`) - Planner::plan_select() raises PlanError for this case.
     *  - order_by must be empty and limit/offset must both be -1: with no
     *    GROUP BY, an aggregate query always produces exactly one result
     *    row, for which ORDER BY/LIMIT/OFFSET are meaningless. Planner::
     *    plan_select() raises PlanError if any of these are present
     *    alongside a non-empty aggregates list, rather than silently
     *    accepting and ignoring them.
     *
     * Both restrictions are expected to be relaxed once GROUP BY support
     * exists.
     */
    std::vector<std::unique_ptr<AggregateExpr>> aggregates;

    /** @brief Name of the table to read from. */
    std::string table;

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
    int64_t limit;

    /**
     * @brief Number of rows to skip before returning results, or -1 if absent.
     *
     * The value -1 means "no offset" (equivalent to OFFSET 0).  Used in
     * conjunction with limit to implement keyset or offset-based pagination.
     */
    int64_t offset;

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
