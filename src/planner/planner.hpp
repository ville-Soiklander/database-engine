#pragma once
#include <memory>

#include "catalog/catalog.hpp"
#include "parser/ast.hpp"
#include "planner/plan_error.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Converts an AST Stmt into an (unoptimized) physical plan tree.
 *
 * Planner performs semantic resolution against the Catalog (table exists?
 * column exists?) and raises PlanError for any failure, so the future
 * Executor never has to handle "table not found" at execution time — by
 * the time a PlanNode tree exists, all names have already been validated.
 *
 * Planner deliberately does NOT optimize: for a SELECT with a WHERE
 * clause it always emits a separate FilterPlanNode above a SeqScanPlanNode
 * (never an IndexScanPlanNode, and never a SeqScanPlanNode with an
 * embedded predicate). The Optimizer (see optimizer.hpp) is solely
 * responsible for those rewrites. This separation keeps Planner's output
 * simple and easy to test independently of any optimization rule.
 *
 * ## Physical operator order for SELECT
 *
 * SeqScan -> [Filter] -> [Sort] -> [Projection] -> [Limit]
 *
 * Each bracketed stage is only present if the corresponding SQL clause
 * (WHERE / ORDER BY / explicit column list / LIMIT) was specified.
 */
class Planner {
public:
    /**
     * @brief Constructs a Planner bound to a Catalog for name resolution.
     *
     * @param catalog Pointer to the Catalog used to resolve table/column
     *        names. Not owned; must outlive this Planner.
     */
    explicit Planner(Catalog* catalog);

    /**
     * @brief Converts @p stmt into a physical plan tree.
     *
     * @param stmt The statement to plan (any concrete Stmt subclass).
     *
     * @return The root of the resulting (unoptimized) plan tree.
     *
     * @throws PlanError if @p stmt references a table or column that does
     *         not exist in the Catalog, or if an INSERT's explicit value
     *         count does not match its column count, or if a CREATE TABLE
     *         statement declares two columns with the same name.
     */
    std::unique_ptr<PlanNode> plan(const Stmt& stmt);

private:
    /**
     * @brief The Catalog used to resolve table/column names.
     *
     * Not owned by this Planner; must outlive it. See the constructor's
     * documentation.
     */
    Catalog* catalog_;

    /**
     * @brief Builds the plan tree for a SELECT statement.
     *
     * Emits, innermost to outermost: a SeqScanPlanNode over @p stmt's
     * table, then (if present) a FilterPlanNode for the WHERE clause,
     * then (if present) a SortPlanNode for ORDER BY, then (unless
     * @p stmt is `SELECT *`) a ProjectionPlanNode for the explicit column
     * list, then (if present) a LimitPlanNode for LIMIT/OFFSET.
     *
     * @param stmt The SELECT statement to plan.
     *
     * @return The root of the resulting plan subtree.
     *
     * @throws PlanError if @p stmt's table does not exist, or if any
     *         referenced column (in the column list, WHERE clause, or
     *         ORDER BY clause) does not exist in the table's schema.
     */
    std::unique_ptr<PlanNode> plan_select(const SelectStatement& stmt);

    /**
     * @brief Builds the plan tree for an INSERT statement.
     *
     * Resolves the target column list (the explicit list in @p stmt, or
     * the full table schema in declaration order if @p stmt's column
     * list was omitted) and produces a single InsertPlanNode leaf.
     *
     * @param stmt The INSERT statement to plan.
     *
     * @return The resulting InsertPlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, if any
     *         explicit column name does not exist in the table's schema,
     *         or if the number of values does not match the number of
     *         resolved columns.
     */
    std::unique_ptr<PlanNode> plan_insert(const InsertStatement& stmt);

    /**
     * @brief Builds the plan tree for an UPDATE statement.
     *
     * Produces a single UpdatePlanNode leaf carrying @p stmt's
     * assignments and WHERE clause.
     *
     * @param stmt The UPDATE statement to plan.
     *
     * @return The resulting UpdatePlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, or if any
     *         assigned column or any column referenced in the WHERE
     *         clause does not exist in the table's schema.
     */
    std::unique_ptr<PlanNode> plan_update(const UpdateStatement& stmt);

    /**
     * @brief Builds the plan tree for a DELETE statement.
     *
     * Produces a single DeletePlanNode leaf carrying @p stmt's WHERE
     * clause.
     *
     * @param stmt The DELETE statement to plan.
     *
     * @return The resulting DeletePlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, or if any
     *         column referenced in the WHERE clause does not exist in
     *         the table's schema.
     */
    std::unique_ptr<PlanNode> plan_delete(const DeleteStatement& stmt);

    /**
     * @brief Builds the plan tree for a CREATE TABLE statement.
     *
     * Produces a single CreateTablePlanNode leaf carrying @p stmt's
     * column definitions.
     *
     * @param stmt The CREATE TABLE statement to plan.
     *
     * @return The resulting CreateTablePlanNode, as a PlanNode root.
     *
     * @throws PlanError if a table named @p stmt's table already exists
     *         in the Catalog, or if @p stmt declares two columns with the
     *         same name.
     */
    std::unique_ptr<PlanNode> plan_create_table(const CreateTableStatement& stmt);

    /**
     * @brief Builds the plan tree for a CREATE INDEX statement.
     *
     * Produces a single CreateIndexPlanNode leaf carrying @p stmt's
     * index name, table name, and column name.
     *
     * @param stmt The CREATE INDEX statement to plan.
     *
     * @return The resulting CreateIndexPlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, or if
     *         @p stmt's column does not exist in the table's schema.
     */
    std::unique_ptr<PlanNode> plan_create_index(const CreateIndexStatement& stmt);

    /**
     * @brief Builds the plan tree for a DROP TABLE statement.
     *
     * Produces a single DropTablePlanNode leaf carrying @p stmt's table
     * name.
     *
     * @param stmt The DROP TABLE statement to plan.
     *
     * @return The resulting DropTablePlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist.
     */
    std::unique_ptr<PlanNode> plan_drop_table(const DropTableStatement& stmt);

    /**
     * @brief Builds the plan tree for a DROP INDEX statement.
     *
     * Produces a single DropIndexPlanNode leaf carrying @p stmt's index
     * name. Unlike plan_drop_table(), this does not validate the index's
     * existence against the Catalog - Catalog::drop_index() is already
     * documented as a silent no-op for a missing index (consistent with
     * DROP TABLE semantics elsewhere in this codebase), so there is no
     * Catalog-lookup failure mode to surface as a PlanError here.
     *
     * @param stmt The DROP INDEX statement to plan.
     *
     * @return The resulting DropIndexPlanNode, as a PlanNode root.
     */
    std::unique_ptr<PlanNode> plan_drop_index(const DropIndexStatement& stmt);

    /**
     * @brief Looks up @p table_name in the Catalog or throws PlanError.
     *
     * Centralizes the "table not found" check so every plan_* method can
     * call this instead of repeating the nullptr check + error message.
     *
     * @param table_name Name of the table to resolve.
     *
     * @return A non-owning pointer to the table's TableInfo. Valid for as
     *         long as the Catalog itself (see Catalog::get_table).
     *
     * @throws PlanError if no table named @p table_name exists.
     */
    TableInfo* resolve_table(const std::string& table_name) const;

    /**
     * @brief Verifies that @p column_name exists in @p schema, or throws.
     *
     * @param schema The schema to search.
     * @param column_name Name of the column that must exist in @p schema.
     * @param table_name Name of the table @p schema belongs to, used only
     *        to produce a clear error message.
     *
     * @throws PlanError if no column named @p column_name exists in
     *         @p schema.
     */
    void check_column_exists(const Schema& schema, const std::string& column_name,
                              const std::string& table_name) const;

    /**
     * @brief Builds the output Schema for a Projection over @p column_names.
     *
     * Copies each named column's Column entry (in @p column_names order)
     * from @p full_schema into a new Schema.
     *
     * @param full_schema The schema to copy columns from (typically the
     *        scanned table's full schema).
     * @param column_names Names of the columns to include, in projection
     *        order.
     * @param table_name Name of the table @p full_schema belongs to, used
     *        only to produce a clear error message.
     *
     * @return A new Schema containing exactly the columns named in
     *         @p column_names, in that order.
     *
     * @throws PlanError if any name in @p column_names is not a column of
     *         @p full_schema (via check_column_exists).
     */
    Schema build_projection_schema(const Schema& full_schema,
                                    const std::vector<std::string>& column_names,
                                    const std::string& table_name) const;
};

}  // namespace minidb
