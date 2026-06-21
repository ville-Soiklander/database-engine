#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

/**
 * @file parse_error.hpp
 * @brief Exception type for SQL parse errors, carrying source location.
 *
 * ParseError is thrown by the Parser whenever the token stream does not
 * conform to the supported SQL grammar.  It extends std::runtime_error so
 * that callers can catch it generically via std::exception if they choose,
 * while still being able to downcast to ParseError to retrieve the precise
 * location of the offending token.
 *
 * Typical usage by a REPL or CLI:
 * @code
 *   try {
 *       auto stmt = parser.parse(tokens);
 *   } catch (const minidb::ParseError& e) {
 *       std::cerr << "Syntax error at line " << e.line
 *                 << " col " << e.col << ": " << e.what() << "\n";
 *   }
 * @endcode
 */

namespace minidb {

/**
 * @brief Exception thrown by Parser when the token stream is syntactically invalid.
 *
 * Carries the human-readable error message (via std::runtime_error::what())
 * plus the line and column number of the offending token, so that a REPL or
 * CLI can produce user-friendly error messages like:
 *   "Syntax error at line 1 col 12: expected '(' after table name"
 *
 * The constructor that initialises the std::runtime_error base and assigns
 * the line/col fields is defined in parser.cpp, keeping this header
 * dependency-free (no <stdexcept> implementation detail leaks).
 */
class ParseError : public std::runtime_error {
public:
    /**
     * @brief Constructs a ParseError with a message and source location.
     *
     * Delegates to std::runtime_error(message) for the what() text, then
     * stores the line and column so callers can point users at the exact
     * position in the SQL input that caused the error.
     *
     * @param message Human-readable description of the error (e.g.
     *                "expected '(' after table name").
     * @param line    1-based line number of the offending token.  Line 1
     *                is the first line of the SQL string.
     * @param col     1-based column number of the offending token.  Column 1
     *                is the first character on that line.
     */
    ParseError(const std::string& message, uint32_t line, uint32_t col);

    /** @brief 1-based line number of the offending token. */
    uint32_t line;

    /** @brief 1-based column number of the offending token. */
    uint32_t col;
};

}  // namespace minidb
