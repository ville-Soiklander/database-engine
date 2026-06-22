/**
 * @file main.cpp
 * @brief Process entry point for MiniDB's interactive REPL / CLI (Module 11).
 *
 * Thin wrapper: parses the optional database file path from argv and hands
 * off to REPL::run() for the entire interactive session. No other logic
 * belongs here - all behavior is implemented and documented in
 * shell/repl.hpp/.cpp.
 */

#include <iostream>

#include "shell/repl.hpp"

/**
 * @brief Opens a MiniDB database file and runs the interactive REPL.
 *
 * @param argc Argument count.
 * @param argv Argument vector. `argv[1]`, if present, is the path to the
 *        database file to open (created if it does not already exist).
 *        Defaults to "minidb.db" in the current working directory if no
 *        argument is given.
 *
 * WHY a relative default rather than a hardcoded absolute path: no
 * user-specific or machine-specific path may be embedded in source per
 * this project's security conventions - the database file path is always
 * supplied by the caller (or defaults to a relative path resolved against
 * the current working directory at runtime).
 *
 * @return 0 on a normal exit (EOF or `.quit`/`.exit`).
 */
int main(int argc, char** argv) {
    const std::string db_path = (argc > 1) ? argv[1] : "minidb.db";

    minidb::REPL repl(db_path);
    repl.run();

    return 0;
}
