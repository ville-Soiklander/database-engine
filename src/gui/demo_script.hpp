#pragma once

#include <string>
#include <vector>

/**
 * @file demo_script.hpp
 * @brief The fixed, ordered list of steps shown by the GUI's guided demo.
 *
 * Pure data, built from docs/kayttoohje.md's examples (Finnish user guide)
 * 1:1 - same table/data setup, same verified-working SQL - so the GUI's
 * guided demo and the written user guide never drift apart. Whoever
 * updates one should check the other still matches.
 */

namespace minidb {

/**
 * @brief One step of the guided demo walkthrough: a human-readable
 *        Finnish explanation plus the exact SQL statement(s) to run for it.
 */
struct DemoStep {
    /** @brief Short Finnish title shown as this step's heading (e.g. "Taulujen luonti"). */
    std::string title;

    /** @brief Longer Finnish explanation of what this step demonstrates and why. */
    std::string description;

    /**
     * @brief One or more complete SQL statements to run for this step, in
     *        order, each WITHOUT a trailing newline or semicolon
     *        requirement (DbSession::run_sql() accepts a statement with or
     *        without a trailing ';').
     *
     * A step with more than one statement (e.g. several INSERTs, or a
     * BEGIN/INSERT/ROLLACK sequence) runs every statement in order; the
     * GUI displays each statement's own QueryResult underneath it (not
     * just the last one), so e.g. a setup step with 4 INSERTs shows 4
     * small "OK" confirmations, and the demo's ROLLBACK step visibly shows
     * the INSERT "succeeding" and the immediately following SELECT still
     * not containing that row.
     */
    std::vector<std::string> statements;
};

/**
 * @brief Returns the fixed, ordered list of guided-demo steps.
 *
 * Pure data - no I/O, no DbSession dependency - so it is trivially unit
 * testable (step count, non-empty fields, SQL syntactic sanity) without a
 * real database. Each DemoStep is independent of the others only in
 * STRUCTURE; the actual statements assume every PRIOR step in the
 * returned vector has already been run, in order, against the same
 * DbSession (e.g. the SELECT/JOIN steps assume the CREATE TABLE/INSERT
 * steps earlier in the vector already ran) - the GUI is responsible for
 * running steps strictly in order against one shared DbSession, never out
 * of order or against a fresh session per step.
 *
 * @return The demo steps in display/execution order: schema setup
 *         (CREATE TABLE), data setup (INSERT), SELECT with WHERE/ORDER BY/
 *         LIMIT, INNER JOIN, LEFT OUTER JOIN, GROUP BY + HAVING +
 *         aggregates, UPDATE, DELETE, a BEGIN/INSERT/ROLLBACK transaction
 *         example, CREATE INDEX - matching docs/kayttoohje.md section by
 *         section.
 */
std::vector<DemoStep> build_demo_script();

}  // namespace minidb
