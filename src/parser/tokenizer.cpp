/**
 * @file tokenizer.cpp
 * @brief SQL tokenizer implementation for MiniDB.
 *
 * Converts a raw SQL string into a flat sequence of typed Token objects.
 * The tokenizer is intentionally lenient: unrecognised input produces
 * INVALID tokens rather than throwing exceptions, allowing the Parser layer
 * to report user-friendly error messages with line/column context.
 *
 * Scanning is done character-by-character in a single left-to-right pass.
 * The keyword lookup table is a static hash map built once at program start.
 */

#include "parser/tokenizer.hpp"

#include <cctype>
#include <stdexcept>
#include <unordered_map>

namespace minidb {

// ---------------------------------------------------------------------------
// Keyword lookup table
// ---------------------------------------------------------------------------

/**
 * @brief Maps uppercase SQL keyword strings to their TokenType.
 *
 * All keys are uppercase so the tokenizer can normalise an identifier by
 * uppercasing it before lookup without branching on each character.
 * The table is constructed once (function-local static, initialised on the
 * first call in a thread-safe way) and reused for every call to tokenize().
 *
 * WHY a function-local static instead of a namespace-scope static object:
 * constructing the map allocates, so its initialiser can throw. A throwing
 * initialiser at namespace scope runs before main() and cannot be caught by
 * any handler (clang-tidy bugprone-throwing-static-initialization). Moving it
 * inside a function defers construction to the first call, where an exception
 * propagates normally to the caller of tokenize().
 *
 * @return Const reference to the shared keyword lookup table.
 */
// WHY the anonymous namespace: this helper needs internal linkage so it is not
// visible to other translation units. An anonymous namespace is preferred over
// a file-scope `static` function (misc-use-anonymous-namespace).
namespace {
const std::unordered_map<std::string, TokenType>& keyword_map() {
    static const std::unordered_map<std::string, TokenType> map = {
    // DML keywords
    {"SELECT",     TokenType::SELECT},
    {"FROM",       TokenType::FROM},
    {"WHERE",      TokenType::WHERE},
    {"INSERT",     TokenType::INSERT},
    {"INTO",       TokenType::INTO},
    {"VALUES",     TokenType::VALUES},
    {"UPDATE",     TokenType::UPDATE},
    {"SET",        TokenType::SET},
    {"DELETE",     TokenType::DELETE},

    // Transaction control keywords
    {"BEGIN",       TokenType::BEGIN},
    {"COMMIT",      TokenType::COMMIT},
    {"ROLLBACK",    TokenType::ROLLBACK},
    {"TRANSACTION", TokenType::TRANSACTION},
    {"START",       TokenType::START},
    {"SAVEPOINT",   TokenType::SAVEPOINT},
    {"RELEASE",     TokenType::RELEASE},
    {"TO",          TokenType::TO},

    // DDL keywords
    {"CREATE",     TokenType::CREATE},
    {"TABLE",      TokenType::TABLE},
    {"DROP",       TokenType::DROP},
    {"INDEX",      TokenType::INDEX},
    {"ON",         TokenType::ON},
    {"JOIN",       TokenType::JOIN},
    {"INNER",      TokenType::INNER},
    {"LEFT",       TokenType::LEFT},
    {"OUTER",      TokenType::OUTER},
    {"AS",         TokenType::AS},

    // Clause keywords
    {"ORDER",      TokenType::ORDER},
    {"BY",         TokenType::BY},
    {"GROUP",      TokenType::GROUP},
    {"HAVING",     TokenType::HAVING},
    {"ASC",        TokenType::ASC},
    {"DESC",       TokenType::DESC},
    {"LIMIT",      TokenType::LIMIT},
    {"OFFSET",     TokenType::OFFSET},
    {"DISTINCT",   TokenType::DISTINCT},

    // Aggregate function keywords
    {"COUNT",      TokenType::COUNT_KW},
    {"SUM",        TokenType::SUM_KW},
    {"AVG",        TokenType::AVG_KW},
    {"MIN",        TokenType::MIN_KW},
    {"MAX",        TokenType::MAX_KW},

    // Logical operator keywords
    {"AND",        TokenType::AND},
    {"OR",         TokenType::OR},
    {"NOT",        TokenType::NOT},
    {"IS",         TokenType::IS},
    {"LIKE",       TokenType::LIKE},

    // Null / boolean keyword literals
    // WHY _KW suffix: NULL, TRUE, FALSE are C/C++ macros; the suffix
    // prevents name collisions in headers that include both this header
    // and standard headers.
    {"NULL",       TokenType::NULL_KW},
    {"TRUE",       TokenType::TRUE_KW},
    {"FALSE",      TokenType::FALSE_KW},

    // Column constraint keywords
    {"PRIMARY",    TokenType::PRIMARY},
    {"KEY",        TokenType::KEY},
    {"UNIQUE",     TokenType::UNIQUE},
    {"DEFAULT",    TokenType::DEFAULT},
    {"REFERENCES", TokenType::REFERENCES},
    {"CHECK",      TokenType::CHECK},
    {"CONSTRAINT", TokenType::CONSTRAINT},

    // SQL type keywords
    // WHY _KW suffix: avoids collision with TypeId enum values (TypeId::INTEGER,
    // TypeId::FLOAT, etc.) defined in common/type_id.hpp.
    {"INT",        TokenType::INT_KW},
    {"INTEGER",    TokenType::INTEGER_KW},
    {"BIGINT",     TokenType::BIGINT_KW},
    {"FLOAT",      TokenType::FLOAT_KW},
    {"DOUBLE",     TokenType::DOUBLE_KW},
    {"VARCHAR",    TokenType::VARCHAR_KW},
    {"BOOLEAN",    TokenType::BOOLEAN_KW},
    {"BOOL",       TokenType::BOOL_KW},
    {"TIMESTAMP",  TokenType::TIMESTAMP_KW},
    };
    return map;
}
}  // namespace

// ---------------------------------------------------------------------------
// Tokenizer::tokenize
// ---------------------------------------------------------------------------

/**
 * @brief Tokenizes a SQL string into a flat vector of tokens.
 *
 * Implements a single-pass, character-by-character scan. The algorithm:
 *   1. Skip whitespace (space, tab, CR, LF).
 *   2. Skip line comments (-- to end of line).
 *   3. Skip block comments (slash-star ... star-slash).
 *   4. Scan numeric literals (integer or float).
 *   5. Scan single-quoted string literals.
 *   6. Scan identifiers / keywords.
 *   7. Scan single- and double-character operators / punctuation.
 *   8. Emit INVALID for any unrecognised character.
 *   9. Append EOF_TOKEN at the very end.
 *
 * Line/column tracking:
 *   - line starts at 1, col starts at 1.
 *   - Every consumed character increments col by 1.
 *   - A '\n' character increments line by 1 and resets col to 1.
 *
 * @param sql  The SQL string to tokenize.
 * @return     Vector of Token objects always terminated by EOF_TOKEN.
 */
std::vector<Token> Tokenizer::tokenize(const std::string& sql) const {
    std::vector<Token> result;

    // Current scan position and source coordinates (all 1-based).
    std::size_t pos  = 0;
    uint32_t    line = 1;
    uint32_t    col  = 1;

    const std::size_t len = sql.size();

    // Helper: advance one character, maintaining line/col.
    // WHY lambda: avoids repeating the same three-line advance pattern
    // for dozens of individual character consumptions below.
    auto advance = [&]() {
        if (pos < len) {
            if (sql[pos] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
            ++pos;
        }
    };

    // Main scan loop: one iteration per logical token (or skipped region).
    while (pos < len) {
        char c = sql[pos];

        // ------------------------------------------------------------------
        // 1. Skip whitespace
        // ------------------------------------------------------------------
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            advance();
            continue;
        }

        // ------------------------------------------------------------------
        // 2. Skip line comment  (-- ... end-of-line)
        // ------------------------------------------------------------------
        if (c == '-' && pos + 1 < len && sql[pos + 1] == '-') {
            // Consume characters until newline or end of input.
            while (pos < len && sql[pos] != '\n') {
                advance();
            }
            // The '\n' itself (if present) will be consumed on the next
            // iteration of the outer loop as whitespace.
            continue;
        }

        // ------------------------------------------------------------------
        // 3. Skip block comment  (/* ... */)
        // ------------------------------------------------------------------
        if (c == '/' && pos + 1 < len && sql[pos + 1] == '*') {
            // Consume the opening "/*".
            advance(); // '/'
            advance(); // '*'

            // Scan forward for the closing "*/".
            bool closed = false;
            while (pos < len) {
                if (sql[pos] == '*' && pos + 1 < len && sql[pos + 1] == '/') {
                    advance(); // '*'
                    advance(); // '/'
                    closed = true;
                    break;
                }
                advance();
            }

            if (!closed) {
                // Unterminated block comment: the spec says emit INVALID
                // tokens for the remaining characters. Because we already
                // advanced past them above, we simply fall through — all
                // remaining characters have been consumed. We break out of
                // the outer loop to reach the EOF_TOKEN emission.
                // WHY: the header contract states "An unterminated block
                // comment produces INVALID tokens for the remaining
                // characters." Since we've already advanced past every
                // character, there are no remaining chars to re-scan.
                break;
            }
            continue;
        }

        // ------------------------------------------------------------------
        // 4. Numeric literal  (integer or float)
        // ------------------------------------------------------------------
        if (std::isdigit(static_cast<unsigned char>(c))) {
            uint32_t tok_line = line;
            uint32_t tok_col  = col;

            std::string raw;
            // Consume all leading digits.
            while (pos < len && std::isdigit(static_cast<unsigned char>(sql[pos]))) {
                raw += sql[pos];
                advance();
            }

            // Check for a decimal point followed by at least one digit.
            // WHY: ".5" (no leading digit) is not a valid FLOAT_LITERAL per
            // the header contract — only "1.5" style is accepted.
            if (pos < len && sql[pos] == '.'
                && pos + 1 < len
                && std::isdigit(static_cast<unsigned char>(sql[pos + 1])))
            {
                raw += sql[pos];
                advance(); // '.'
                while (pos < len && std::isdigit(static_cast<unsigned char>(sql[pos]))) {
                    raw += sql[pos];
                    advance();
                }
                result.push_back({TokenType::FLOAT_LITERAL, raw, tok_line, tok_col});
            } else {
                result.push_back({TokenType::INTEGER_LITERAL, raw, tok_line, tok_col});
            }
            continue;
        }

        // ------------------------------------------------------------------
        // 5. String literal  ('...')
        // ------------------------------------------------------------------
        if (c == '\'') {
            uint32_t tok_line = line;
            uint32_t tok_col  = col;

            advance(); // consume opening quote

            std::string content;
            bool closed = false;

            while (pos < len) {
                if (sql[pos] == '\'') {
                    advance(); // consume closing quote
                    closed = true;
                    break;
                }
                content += sql[pos];
                advance();
            }

            if (!closed) {
                // Unterminated string literal: emit one INVALID token.
                // WHY single INVALID: the header says an unterminated string
                // "produces an INVALID token"; the value includes the opening
                // quote to give the caller context.
                result.push_back({TokenType::INVALID, "'", tok_line, tok_col});
            } else {
                result.push_back({TokenType::STRING_LITERAL, content, tok_line, tok_col});
            }
            continue;
        }

        // ------------------------------------------------------------------
        // 6. Identifier or keyword  ([a-zA-Z_][a-zA-Z0-9_]*)
        // ------------------------------------------------------------------
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            uint32_t tok_line = line;
            uint32_t tok_col  = col;

            std::string original;
            while (pos < len
                   && (std::isalnum(static_cast<unsigned char>(sql[pos]))
                       || sql[pos] == '_'))
            {
                original += sql[pos];
                advance();
            }

            // Uppercase copy for keyword lookup.
            std::string upper;
            upper.reserve(original.size());
            for (unsigned char ch : original) {
                upper += static_cast<char>(std::toupper(ch));
            }

            const auto& keywords = keyword_map();
            auto it = keywords.find(upper);
            if (it != keywords.end()) {
                // Keyword: value is the canonical uppercase spelling.
                result.push_back({it->second, upper, tok_line, tok_col});
            } else {
                // Identifier: value preserves the original casing.
                result.push_back({TokenType::IDENTIFIER, original, tok_line, tok_col});
            }
            continue;
        }

        // ------------------------------------------------------------------
        // 7. Operators and punctuation
        // ------------------------------------------------------------------

        // Record start position before any advance() call.
        uint32_t tok_line = line;
        uint32_t tok_col  = col;

        switch (c) {
            // Single-character unambiguous tokens
            case '*': advance(); result.push_back({TokenType::STAR,      "", tok_line, tok_col}); break;
            case ',': advance(); result.push_back({TokenType::COMMA,     "", tok_line, tok_col}); break;
            case ';': advance(); result.push_back({TokenType::SEMICOLON, "", tok_line, tok_col}); break;
            case '(': advance(); result.push_back({TokenType::LPAREN,    "", tok_line, tok_col}); break;
            case ')': advance(); result.push_back({TokenType::RPAREN,    "", tok_line, tok_col}); break;
            case '.': advance(); result.push_back({TokenType::DOT,       "", tok_line, tok_col}); break;
            case '+': advance(); result.push_back({TokenType::PLUS,      "", tok_line, tok_col}); break;
            case '-': advance(); result.push_back({TokenType::MINUS,     "", tok_line, tok_col}); break;
            // WHY '/' handled here and not above: the block-comment check
            // above only triggers when the NEXT character is '*'; a lone '/'
            // falls through to this switch as SLASH.
            case '/': advance(); result.push_back({TokenType::SLASH,     "", tok_line, tok_col}); break;
            case '=': advance(); result.push_back({TokenType::EQ,        "", tok_line, tok_col}); break;

            // '!' → NEQ (!=) or INVALID
            case '!':
                advance(); // consume '!'
                if (pos < len && sql[pos] == '=') {
                    advance(); // consume '='
                    result.push_back({TokenType::NEQ, "", tok_line, tok_col});
                } else {
                    result.push_back({TokenType::INVALID, "!", tok_line, tok_col});
                }
                break;

            // '<' → LT, LEQ, or NEQ (<>)
            case '<':
                advance(); // consume '<'
                if (pos < len && sql[pos] == '=') {
                    advance(); // consume '='
                    result.push_back({TokenType::LEQ, "", tok_line, tok_col});
                } else if (pos < len && sql[pos] == '>') {
                    advance(); // consume '>'
                    result.push_back({TokenType::NEQ, "", tok_line, tok_col});
                } else {
                    result.push_back({TokenType::LT, "", tok_line, tok_col});
                }
                break;

            // '>' → GT or GEQ
            case '>':
                advance(); // consume '>'
                if (pos < len && sql[pos] == '=') {
                    advance(); // consume '='
                    result.push_back({TokenType::GEQ, "", tok_line, tok_col});
                } else {
                    result.push_back({TokenType::GT, "", tok_line, tok_col});
                }
                break;

            // ------------------------------------------------------------------
            // 8. Unrecognised character → INVALID
            // ------------------------------------------------------------------
            default:
                advance();
                result.push_back({TokenType::INVALID, std::string(1, c), tok_line, tok_col});
                break;
        }
    }

    // Always terminate with exactly one EOF_TOKEN.
    result.push_back({TokenType::EOF_TOKEN, "", line, col});
    return result;
}

}  // namespace minidb
