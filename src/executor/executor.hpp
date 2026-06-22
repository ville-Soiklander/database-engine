#pragma once
#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "storage/tuple.hpp"

namespace minidb {

/**
 * @brief Shared dependencies every Executor needs to read/write real data.
 *
 * Bundled into one struct so every concrete Executor's constructor only
 * needs a single ExecutorContext* parameter instead of separately
 * threading a Catalog* and a BufferPoolManager* through the whole
 * executor tree.
 */
struct ExecutorContext {
    /** Used to resolve table/index names to TableInfo/IndexInfo. Not owned. */
    Catalog* catalog;
    /** Used to construct TableHeap instances and fetch/unpin pages. Not owned. */
    BufferPoolManager* bpm;
};

/**
 * @brief Abstract base for all pull-based (Volcano-model) query executors.
 *
 * Each PlanNode produced by the Planner/Optimizer (Module 8) maps to one
 * Executor subclass. A caller drives an Executor with the standard
 * three-call protocol: construct it, call init() exactly once, then call
 * next() repeatedly until it returns false.
 *
 * For row-producing executors (SeqScan, IndexScan, Filter, Projection,
 * Sort, Limit), next() fills in *tuple and returns true for each row, and
 * returns false once exhausted. For DML/DDL executors (Insert, Update,
 * Delete, CreateTable, CreateIndex, DropTable), next() performs the
 * entire statement's side effect on its first call, never populates
 * *tuple, and always returns false (there is no result row set to pull) —
 * see plan_node.hpp's own documentation of why those PlanNode types have
 * an empty output_schema.
 */
class Executor {
public:
    /**
     * @brief Prepares this executor (and, transitively, its children) to
     *        produce rows. Must be called exactly once before next().
     */
    virtual void init() = 0;

    /**
     * @brief Produces the next row, or signals exhaustion.
     *
     * @param tuple Out-parameter. Populated with the next row's data on a
     *        true return; left unmodified (or not populated) on a false
     *        return. Must not be nullptr.
     *
     * @return true if *tuple was populated with a new row; false once no
     *         more rows remain (or, for DML/DDL executors, once the
     *         statement's side effect has already been performed).
     */
    virtual bool next(Tuple* tuple) = 0;

    /**
     * @brief The schema of the rows this executor produces via next().
     *
     * @return A reference to the Schema describing each populated Tuple's
     *         column layout. For DML/DDL executors this is an empty
     *         Schema (matching their PlanNode's output_schema).
     */
    virtual const Schema& output_schema() const = 0;

    virtual ~Executor() = default;
};

}  // namespace minidb
