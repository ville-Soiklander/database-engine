#pragma once
#include <stdexcept>
#include <string>

namespace minidb {

/**
 * @brief Exception thrown by Planner/Optimizer for semantic errors.
 *
 * Unlike ParseError (Module 7), PlanError carries no line/col — by the
 * time a Stmt reaches the Planner, the original token positions have
 * already been discarded by the AST. Typical causes: referencing a table
 * or column that does not exist in the Catalog, or an INSERT whose value
 * count does not match its column count.
 */
class PlanError : public std::runtime_error {
public:
    /**
     * @brief Constructs a PlanError with a message.
     *
     * @param message Human-readable description of the semantic error
     *        (e.g. "table 'users' does not exist").
     */
    explicit PlanError(const std::string& message);
};

}  // namespace minidb
