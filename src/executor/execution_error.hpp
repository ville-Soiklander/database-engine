#pragma once
#include <stdexcept>
#include <string>

namespace minidb {

/**
 * @brief Exception thrown by the Executor for runtime execution failures.
 *
 * Unlike ParseError/PlanError, these failures are only discoverable while
 * actually running a plan against real data (e.g. a type mismatch between
 * two values being compared, or the Catalog rejecting a CREATE TABLE
 * because the buffer pool is full). Message-only — there is no
 * line/col or AST position to report at this stage.
 */
class ExecutionError : public std::runtime_error {
public:
    /** @param message Human-readable description of the execution failure. */
    explicit ExecutionError(const std::string& message);
};

}  // namespace minidb
