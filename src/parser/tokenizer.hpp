#pragma once

#include <cstdint>
#include <string>
#include <vector>

/**
 * @file tokenizer.hpp
 * @brief SQL tokenizer — first stage of the MiniDB SQL execution pipeline.
 *
 * Converts a raw SQL string into a flat sequence of typed Token objects.
 * The output is consumed by the Parser (Module 7) to build an Abstract
 * Syntax Tree (AST).
 *
 * Design contract:
 * - Tokenizer::tokenize() never throws. Unrecognised input produces INVALID
 *   tokens so the Parser can emit user-friendly error messages with
 *   line/column context.
 * - The returned vector always ends with exactly one EOF_TOKEN.
 * - Keywords are matched case-insensitively; identifiers preserve the
 *   original casing written in the SQL string.
 *
 * The keyword-to-TokenType lookup table lives entirely in tokenizer.cpp and
 * is not exposed through this header.
 */

namespace minidb {

// ---------------------------------------------------------------------------
// TokenType
// ---------------------------------------------------------------------------

/**
 * @brief Discriminator for every distinct lexical unit in the SQL subset
 *        supported by MiniDB.
 *
 * Naming conventions:
 * - SQL keywords whose spelling collides with C++ reserved words or macros
 *   carry a @c _KW suffix (e.g. NULL_KW, TRUE_KW, INT_KW).
 * - SQL type keywords carry a @c _KW suffix to prevent confusion with the
 *   TypeId enum values defined in @c common/type_id.hpp (e.g.
 *   TypeId::INTEGER vs. INTEGER_KW). The Parser maps type keyword tokens to
 *   the corresponding TypeId when building the AST.
 * - EOF_TOKEN carries a trailing suffix to avoid the POSIX macro @c EOF.
 */
enum class TokenType {
    // ------------------------------------------------------------------
    // DML keywords
    // ------------------------------------------------------------------

    SELECT,   ///< SELECT
    FROM,     ///< FROM
    WHERE,    ///< WHERE
    INSERT,   ///< INSERT
    INTO,     ///< INTO
    VALUES,   ///< VALUES
    UPDATE,   ///< UPDATE
    SET,      ///< SET
    DELETE,   ///< DELETE

    // ------------------------------------------------------------------
    // Transaction control keywords
    // ------------------------------------------------------------------

    BEGIN,       ///< BEGIN
    COMMIT,      ///< COMMIT
    ROLLBACK,    ///< ROLLBACK
    TRANSACTION, ///< TRANSACTION (BEGIN/START TRANSACTION)
    START,       ///< START (START TRANSACTION)
    SAVEPOINT,   ///< SAVEPOINT
    RELEASE,     ///< RELEASE (RELEASE SAVEPOINT)
    TO,          ///< TO (ROLLBACK TO SAVEPOINT)

    // ------------------------------------------------------------------
    // DDL keywords
    // ------------------------------------------------------------------

    CREATE,   ///< CREATE
    TABLE,    ///< TABLE
    DROP,     ///< DROP
    INDEX,    ///< INDEX
    ON,       ///< ON
    JOIN,     ///< JOIN
    INNER,    ///< INNER (INNER JOIN)
    LEFT,     ///< LEFT (LEFT [OUTER] JOIN)
    OUTER,    ///< OUTER (LEFT OUTER JOIN)
    AS,       ///< AS (table alias)

    // ------------------------------------------------------------------
    // Clause keywords
    // ------------------------------------------------------------------

    ORDER,    ///< ORDER
    BY,       ///< BY
    GROUP,    ///< GROUP (GROUP BY)
    HAVING,   ///< HAVING
    ASC,      ///< ASC
    DESC,     ///< DESC
    LIMIT,    ///< LIMIT
    OFFSET,   ///< OFFSET
    DISTINCT, ///< DISTINCT

    // ------------------------------------------------------------------
    // Aggregate function keywords
    // ------------------------------------------------------------------

    COUNT_KW, ///< COUNT — carries a _KW suffix to avoid confusion with AggregateFunc::Count.
    SUM_KW,   ///< SUM   — carries a _KW suffix to avoid confusion with AggregateFunc::Sum.
    AVG_KW,   ///< AVG   — carries a _KW suffix to avoid confusion with AggregateFunc::Avg.
    MIN_KW,   ///< MIN   — carries a _KW suffix to avoid confusion with AggregateFunc::Min.
    MAX_KW,   ///< MAX   — carries a _KW suffix to avoid confusion with AggregateFunc::Max.

    // ------------------------------------------------------------------
    // Logical operators (keyword tokens)
    // ------------------------------------------------------------------

    AND,      ///< AND
    OR,       ///< OR
    NOT,      ///< NOT
    IS,       ///< IS
    LIKE,     ///< LIKE

    // ------------------------------------------------------------------
    // NULL and boolean literals represented as keyword tokens.
    // WHY _KW suffix: NULL, TRUE, and FALSE are C/C++ macros or reserved
    // words; using a suffix prevents collisions in translation units that
    // include this header alongside standard headers.
    // ------------------------------------------------------------------

    NULL_KW,    ///< NULL
    TRUE_KW,    ///< TRUE
    FALSE_KW,   ///< FALSE

    // ------------------------------------------------------------------
    // Column constraint keywords
    // ------------------------------------------------------------------

    PRIMARY,    ///< PRIMARY
    KEY,        ///< KEY
    UNIQUE,     ///< UNIQUE
    DEFAULT,    ///< DEFAULT
    REFERENCES, ///< REFERENCES
    CHECK,      ///< CHECK
    CONSTRAINT, ///< CONSTRAINT

    // ------------------------------------------------------------------
    // SQL type keywords.
    // WHY _KW suffix: avoids name collision with TypeId enum values
    // (TypeId::INTEGER, TypeId::FLOAT, etc.) defined in
    // common/type_id.hpp, which is included by many headers in the
    // storage and catalog layers.
    // ------------------------------------------------------------------

    INT_KW,       ///< INT
    INTEGER_KW,   ///< INTEGER
    BIGINT_KW,    ///< BIGINT
    FLOAT_KW,     ///< FLOAT
    DOUBLE_KW,    ///< DOUBLE
    VARCHAR_KW,   ///< VARCHAR
    BOOLEAN_KW,   ///< BOOLEAN
    BOOL_KW,      ///< BOOL
    TIMESTAMP_KW, ///< TIMESTAMP

    // ------------------------------------------------------------------
    // Literals
    // ------------------------------------------------------------------

    /**
     * A sequence of one or more decimal digits (e.g. @c 42).
     * The Token::value field holds the raw digit string.
     * A leading minus sign is a separate MINUS token — the parser
     * is responsible for combining them into a negative integer literal.
     */
    INTEGER_LITERAL,

    /**
     * A decimal number that contains a dot (e.g. @c 3.14).
     * A leading digit before the dot is required; @c .5 produces INVALID.
     * The Token::value field holds the raw text including the dot.
     */
    FLOAT_LITERAL,

    /**
     * A single-quoted string (e.g. @c 'hello').
     * Token::value contains the content WITHOUT the surrounding quotes.
     * Escape sequences inside the string are not processed; the content
     * is copied verbatim from the source.
     * An unterminated string literal (no closing single quote before
     * end-of-input) produces an INVALID token.
     */
    STRING_LITERAL,

    // ------------------------------------------------------------------
    // Identifiers
    // ------------------------------------------------------------------

    /**
     * An unquoted name for a table, column, alias, or index.
     * Token::value preserves the original casing from the SQL source.
     */
    IDENTIFIER,

    // ------------------------------------------------------------------
    // Arithmetic operators
    // ------------------------------------------------------------------

    PLUS,   ///< +
    MINUS,  ///< -
    SLASH,  ///< /

    // ------------------------------------------------------------------
    // Comparison operators and wildcard
    // ------------------------------------------------------------------

    STAR,   ///< * — used both as SELECT-all wildcard and multiplication
    EQ,     ///< =
    NEQ,    ///< <> or !=  (both tokenize to NEQ)
    LT,     ///< <
    GT,     ///< >
    LEQ,    ///< <=
    GEQ,    ///< >=

    // ------------------------------------------------------------------
    // Punctuation
    // ------------------------------------------------------------------

    COMMA,     ///< ,
    SEMICOLON, ///< ;
    LPAREN,    ///< (
    RPAREN,    ///< )
    DOT,       ///< .

    // ------------------------------------------------------------------
    // Special
    // ------------------------------------------------------------------

    /**
     * Sentinel appended at the end of every token stream.
     * Token::value is empty; line/col point one position past the last
     * character of the input.
     * WHY EOF_TOKEN suffix: the POSIX macro EOF (defined as -1 in
     * <cstdio>) would conflict with a plain EOF enumerator.
     */
    EOF_TOKEN,

    /**
     * Produced for any character the tokenizer cannot classify.
     * Token::value is a one-character string containing the raw
     * unrecognised character. Tokenization continues after the bad
     * character so the caller receives all valid tokens as well.
     * An unterminated block comment or string literal also generates
     * INVALID tokens.
     */
    INVALID
};

// ---------------------------------------------------------------------------
// Token
// ---------------------------------------------------------------------------

/**
 * @brief A single lexical unit produced by the Tokenizer.
 *
 * Every piece of text in a SQL string is represented as one Token.
 * The @c type field identifies the category; @c value carries additional
 * text when needed (see individual TokenType enumerator documentation for
 * what @c value contains for each type).
 *
 * Token objects are cheap to copy (small string + two uint32_t fields),
 * making it practical to store the entire token stream in a
 * @c std::vector<Token>.
 */
struct Token {
    /**
     * @brief The category of this lexical unit.
     *
     * Consumers should branch on @c type first and then inspect @c value
     * only when the type requires it (e.g. IDENTIFIER, INTEGER_LITERAL,
     * STRING_LITERAL).
     */
    TokenType type;

    /**
     * @brief The textual content associated with this token.
     *
     * - Keywords: canonical uppercase spelling (e.g. "SELECT", "WHERE").
     * - IDENTIFIER: the original casing from the SQL source.
     * - INTEGER_LITERAL / FLOAT_LITERAL: the raw digit string from source.
     * - STRING_LITERAL: content between single quotes, WITHOUT the quotes.
     * - INVALID: the unrecognised character as a one-character string.
     * - All other types (punctuation, operators, EOF_TOKEN): empty string.
     */
    std::string value;

    /**
     * @brief 1-based line number in the original SQL string.
     *
     * Line 1 is the first line. A newline character (@c '\n') increments
     * the line counter; the column resets to 1 on the next character.
     */
    uint32_t line;

    /**
     * @brief 1-based column offset within the line.
     *
     * Column 1 is the first character on the line. This is a byte offset,
     * not a Unicode code-point offset — MiniDB assumes ASCII/UTF-8 input
     * where SQL identifiers and keywords are all ASCII.
     */
    uint32_t col;
};

// ---------------------------------------------------------------------------
// Tokenizer
// ---------------------------------------------------------------------------

/**
 * @brief Stateless SQL tokenizer.
 *
 * Converts a raw SQL string into a flat @c std::vector<Token>. The class
 * holds no mutable state; a single Tokenizer instance may be called from
 * multiple threads simultaneously (each call operates on its own local
 * state).
 *
 * Usage example:
 * @code
 *   minidb::Tokenizer tok;
 *   auto tokens = tok.tokenize("SELECT id FROM users WHERE id = 42;");
 *   for (const auto& t : tokens) {
 *       // process each token ...
 *   }
 *   // tokens.back().type == TokenType::EOF_TOKEN
 * @endcode
 *
 * The keyword-to-TokenType lookup table is implemented in tokenizer.cpp and
 * is not part of this public interface.
 */
class Tokenizer {
public:
    /**
     * @brief Tokenizes a SQL string into a flat vector of tokens.
     *
     * Tokenization rules:
     * - Keywords are case-insensitive: "SELECT", "select", and "Select"
     *   all produce TokenType::SELECT with value "SELECT".
     * - IDENTIFIER value: the original case as written in @p sql
     *   (e.g. "myTable" stays "myTable").
     * - STRING_LITERAL value: the content between single quotes, WITHOUT
     *   the surrounding quote characters. Escape sequences are not
     *   processed — content is copied verbatim from the source. An
     *   unterminated string literal (no closing @c ' before end-of-input)
     *   produces an INVALID token.
     * - INTEGER_LITERAL value: the raw digit string (e.g. "42"). A
     *   leading minus sign is tokenized as a separate MINUS token; the
     *   Parser is responsible for combining them.
     * - FLOAT_LITERAL value: the raw text including the decimal point
     *   (e.g. "3.14"). A leading digit before the dot is required;
     *   ".5" is not recognised and produces an INVALID token for '.'.
     * - Whitespace (space @c ' ', tab @c '\t', carriage return @c '\r',
     *   newline @c '\n') is skipped silently. Newlines advance the line
     *   counter.
     * - SQL line comments (@c -- to end of line) are skipped silently.
     * - Block comments (@c /\* ... *\/) are skipped silently when
     *   properly closed. An unterminated block comment (no closing @c *\/
     *   before end-of-input) produces INVALID tokens for the remaining
     *   characters.
     * - @c != is recognised as NEQ, equivalent to @c <>.
     * - Unrecognised characters produce a single INVALID token whose
     *   @c value is the character as a one-character string.
     *   Tokenization continues after the bad character.
     * - The returned vector always ends with exactly one EOF_TOKEN whose
     *   @c value is empty and whose @c line / @c col point one position
     *   past the last character of @p sql.
     * - This method never throws. Error conditions produce INVALID tokens
     *   rather than exceptions, so callers do not need try/catch blocks
     *   around the tokenization step.
     *
     * @param sql  The SQL string to tokenize. May be empty, in which case
     *             the returned vector contains exactly one EOF_TOKEN.
     * @return     A vector of Token objects representing the entire input,
     *             always terminated by exactly one EOF_TOKEN.
     */
    std::vector<Token> tokenize(const std::string& sql) const;
};

}  // namespace minidb
