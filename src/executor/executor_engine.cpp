#include "executor/executor_engine.hpp"

#include "executor/create_index_executor.hpp"
#include "executor/create_table_executor.hpp"
#include "executor/delete_executor.hpp"
#include "executor/drop_table_executor.hpp"
#include "executor/execution_error.hpp"
#include "executor/filter_executor.hpp"
#include "executor/index_scan_executor.hpp"
#include "executor/insert_executor.hpp"
#include "executor/limit_executor.hpp"
#include "executor/projection_executor.hpp"
#include "executor/seq_scan_executor.hpp"
#include "executor/sort_executor.hpp"
#include "executor/update_executor.hpp"
#include "parser/parser.hpp"
#include "parser/tokenizer.hpp"
#include "planner/optimizer.hpp"
#include "planner/planner.hpp"

namespace minidb {

ExecutorEngine::ExecutorEngine(Catalog* catalog, BufferPoolManager* bpm, TransactionManager* txn_manager)
    : ctx_{catalog, bpm}, txn_manager_(txn_manager) {}

std::unique_ptr<Executor> ExecutorEngine::create_executor(const PlanNode* plan) {
    switch (plan->type()) {
        case PlanNodeType::SeqScan:
            return std::make_unique<SeqScanExecutor>(&ctx_, static_cast<const SeqScanPlanNode*>(plan));
        case PlanNodeType::IndexScan:
            return std::make_unique<IndexScanExecutor>(&ctx_, static_cast<const IndexScanPlanNode*>(plan));
        case PlanNodeType::Filter:
            // Recurse into the single child first so the FilterExecutor can
            // take ownership of an already-built child executor.
            return std::make_unique<FilterExecutor>(&ctx_, static_cast<const FilterPlanNode*>(plan),
                                                      create_executor(plan->children[0].get()));
        case PlanNodeType::Projection:
            return std::make_unique<ProjectionExecutor>(&ctx_, static_cast<const ProjectionPlanNode*>(plan),
                                                          create_executor(plan->children[0].get()));
        case PlanNodeType::Sort:
            return std::make_unique<SortExecutor>(&ctx_, static_cast<const SortPlanNode*>(plan),
                                                     create_executor(plan->children[0].get()));
        case PlanNodeType::Limit:
            return std::make_unique<LimitExecutor>(&ctx_, static_cast<const LimitPlanNode*>(plan),
                                                      create_executor(plan->children[0].get()));
        case PlanNodeType::Insert:
            return std::make_unique<InsertExecutor>(&ctx_, static_cast<const InsertPlanNode*>(plan));
        case PlanNodeType::Update:
            return std::make_unique<UpdateExecutor>(&ctx_, static_cast<const UpdatePlanNode*>(plan));
        case PlanNodeType::Delete:
            return std::make_unique<DeleteExecutor>(&ctx_, static_cast<const DeletePlanNode*>(plan));
        case PlanNodeType::CreateTable:
            return std::make_unique<CreateTableExecutor>(&ctx_, static_cast<const CreateTablePlanNode*>(plan));
        case PlanNodeType::CreateIndex:
            return std::make_unique<CreateIndexExecutor>(&ctx_, static_cast<const CreateIndexPlanNode*>(plan));
        case PlanNodeType::DropTable:
            return std::make_unique<DropTableExecutor>(&ctx_, static_cast<const DropTablePlanNode*>(plan));
    }
    // Unreachable if the switch above stays exhaustive against PlanNodeType;
    // kept as a defensive fallback rather than relying solely on compiler
    // warnings for an enum mismatch.
    throw ExecutionError("internal error: unknown PlanNodeType");
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::run(const std::string& sql) {
    Tokenizer tokenizer;
    std::vector<Token> tokens = tokenizer.tokenize(sql);
    Parser parser;
    std::unique_ptr<Stmt> stmt = parser.parse(tokens);
    if (stmt == nullptr) {
        return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
    }
    Planner planner(ctx_.catalog);
    std::unique_ptr<PlanNode> plan = planner.plan(*stmt);
    Optimizer optimizer(ctx_.catalog);
    plan = optimizer.optimize(std::move(plan));
    Schema result_schema = plan->output_schema;

    // WHY the transaction wraps only executor construction/iteration (not
    // tokenizing/parsing/planning above): a malformed statement should
    // never even reach begin() - there is nothing to commit or abort for
    // a statement that was rejected before producing a plan.
    Transaction* txn = nullptr;
    if (txn_manager_ != nullptr) {
        txn = txn_manager_->begin();
        ctx_.txn = txn;
        // WHY pulled from txn_manager_ rather than stored separately on
        // this class: guarantees every executor locks/logs through the
        // exact same LockManager/LogManager instance that
        // txn_manager_->commit()/abort() will later release locks through
        // and flush - there is no way for these to drift out of sync with
        // a second, independently-passed-in pointer.
        ctx_.lock_manager = txn_manager_->get_lock_manager();
        ctx_.log_manager = txn_manager_->get_log_manager();
    }

    std::vector<Tuple> results;
    try {
        std::unique_ptr<Executor> exec = create_executor(plan.get());
        exec->init();
        Tuple t;
        while (exec->next(&t)) {
            results.push_back(t);
        }
    } catch (...) {
        // See TransactionManager::abort()'s own documented limitation:
        // this releases txn's locks and logs an Abort record, but does
        // NOT undo any row mutations already performed by this statement
        // before it threw - real undo-on-abort needs a future
        // RecoveryManager-style replay of txn's write set.
        if (txn != nullptr) {
            txn_manager_->abort(txn);
            ctx_.txn = nullptr;
            ctx_.lock_manager = nullptr;
            ctx_.log_manager = nullptr;
        }
        throw;
    }

    if (txn != nullptr) {
        txn_manager_->commit(txn);
        ctx_.txn = nullptr;
        ctx_.lock_manager = nullptr;
        ctx_.log_manager = nullptr;
    }
    return {std::move(results), std::move(result_schema)};
}

std::vector<Tuple> ExecutorEngine::execute(const std::string& sql) {
    return run(sql).first;
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::execute_with_schema(const std::string& sql) {
    return run(sql);
}

}  // namespace minidb
