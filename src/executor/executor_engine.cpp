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

ExecutorEngine::ExecutorEngine(Catalog* catalog, BufferPoolManager* bpm)
    : ctx_{catalog, bpm} {}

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

std::vector<Tuple> ExecutorEngine::execute(const std::string& sql) {
    Tokenizer tokenizer;
    std::vector<Token> tokens = tokenizer.tokenize(sql);
    Parser parser;
    std::unique_ptr<Stmt> stmt = parser.parse(tokens);
    if (stmt == nullptr) {
        return {};
    }
    Planner planner(ctx_.catalog);
    std::unique_ptr<PlanNode> plan = planner.plan(*stmt);
    Optimizer optimizer(ctx_.catalog);
    plan = optimizer.optimize(std::move(plan));

    std::unique_ptr<Executor> exec = create_executor(plan.get());
    exec->init();
    std::vector<Tuple> results;
    Tuple t;
    while (exec->next(&t)) {
        results.push_back(t);
    }
    return results;
}

}  // namespace minidb
