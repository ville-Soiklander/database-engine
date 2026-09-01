#include "parser/parser.hpp"

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

/**
 * @file parser.cpp
 * @brief Implementation of the recursive-descent SQL parser (Module 7).
 *
 * See parser.hpp for the full BNF grammar and the high-level design notes.
 * This file implements every private helper declared in the Parser class as
 * well as the ParseError constructor declared in parse_error.hpp.
 */

namespace minidb {

// ===========================================================================
// ParseError
// ===========================================================================

/**
 * @brief Constructs a ParseError with a message and source location.
 *
 * Delegates to std::runtime_error(message) for the what() text, then stores
 * the line and column of the offending token.
 */
ParseError::ParseError(const std::string& message, uint32_t line, uint32_t col)
    : std::runtime_error(message), line(line), col(col) {}

// ===========================================================================
// Parser::parse — entry point
// ===========================================================================

std::unique_ptr<Stmt> Parser::parse(const std::vector<Token>& tokens) {
    // Reset mutable state so the same Parser instance can be reused safely
    // for multiple, independent parse() calls.
    pos_ = 0;
    tokens_ = &tokens;

    // Empty / whitespace-only input tokenizes to a single EOF_TOKEN — this is
    // not an error, it simply means "no statement here".
    if (peek_type() == TokenType::EOF_TOKEN) {
        return nullptr;
    }

    switch (peek_type()) {
        case TokenType::SELECT:
            return parse_select();
        case TokenType::INSERT:
            return parse_insert();
        case TokenType::UPDATE:
            return parse_update();
        case TokenType::DELETE:
            return parse_delete();
        case TokenType::CREATE:
            // parse_create() already returns unique_ptr<Stmt> because it
            // dispatches between two distinct concrete statement types.
            return parse_create();
        case TokenType::DROP:
            return parse_drop();
        case TokenType::BEGIN:
        case TokenType::START:
            // START TRANSACTION is a pure synonym for BEGIN [TRANSACTION] -
            // parse_begin() itself peeks at whether it was entered via BEGIN
            // or START to apply the right TRANSACTION-keyword rule. Both
            // keywords fall through to the same handler.
            return parse_begin();
        case TokenType::COMMIT:
            return parse_commit();
        case TokenType::ROLLBACK:
            return parse_rollback();
        case TokenType::SAVEPOINT:
            return parse_savepoint();
        case TokenType::RELEASE:
            return parse_release_savepoint();
        default:
            throw_error("expected a SQL statement (SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, BEGIN, START, COMMIT, ROLLBACK, SAVEPOINT, or RELEASE)");
    }
}

// ===========================================================================
// Low-level token access helpers
// ===========================================================================

const Token& Parser::peek() const {
    return (*tokens_)[pos_];
}

TokenType Parser::peek_type() const {
    return peek().type;
}

const Token& Parser::consume(TokenType expected) {
    if (peek_type() != expected) {
        // WHY include both expected/actual as integers rather than a name
        // table: TokenType has no built-in to-string helper and adding one
        // would expand the surface area of this module beyond what's
        // required; the numeric values are still sufficient to pinpoint the
        // mismatch when combined with the line/col carried by ParseError.
        throw_error("unexpected token (expected token type " +
                    std::to_string(static_cast<int>(expected)) +
                    ", got " +
                    std::to_string(static_cast<int>(peek_type())) + ")");
    }
    // Capture a reference into *tokens_ BEFORE advancing pos_. This is safe
    // because tokens_ is non-owning and outlives this call (the caller of
    // parse() owns the vector for the whole parse).
    const Token& tok = (*tokens_)[pos_];
    ++pos_;
    return tok;
}

const Token& Parser::consume_any() {
    const Token& tok = (*tokens_)[pos_];
    ++pos_;
    return tok;
}

bool Parser::try_consume(TokenType type) {
    if (peek_type() == type) {
        consume_any();
        return true;
    }
    return false;
}

std::string Parser::consume_identifier() {
    return consume(TokenType::IDENTIFIER).value;
}

int64_t Parser::consume_integer_literal() {
    const Token& tok = consume(TokenType::INTEGER_LITERAL);
    try {
        return std::stoll(tok.value);
    } catch (const std::out_of_range&) {
        throw_error("integer literal out of range");
    } catch (const std::invalid_argument&) {
        throw_error("integer literal out of range");
    }
    // Unreachable: throw_error() is [[noreturn]], but the compiler cannot
    // always prove that through the catch blocks above on every toolchain.
    throw_error("integer literal out of range");
}

void Parser::throw_error(const std::string& msg) const {
    const Token& t = peek();
    throw ParseError(msg, t.line, t.col);
}

// ===========================================================================
// Top-level statement parsers
// ===========================================================================

std::unique_ptr<SelectStatement> Parser::parse_select() {
    consume(TokenType::SELECT);

    auto stmt = std::make_unique<SelectStatement>();
    stmt->distinct = try_consume(TokenType::DISTINCT);

    if (peek_type() == TokenType::STAR) {
        consume_any();
        stmt->select_star = true;
    } else {
        stmt->select_star = false;
        parse_select_list(stmt->select_items);
    }

    consume(TokenType::FROM);
    stmt->table = consume_identifier();
    stmt->table_alias = parse_optional_table_alias();

    // Zero or more JOIN clauses, in source order. JOIN/INNER/LEFT are the
    // only TokenTypes that can start one (LEFT for LEFT [OUTER] JOIN,
    // Phase 4c-2a+) - any other token here ends the FROM/JOIN chain (WHERE,
    // GROUP, ORDER, HAVING, LIMIT, SEMICOLON, EOF_TOKEN, ...).
    while (peek_type() == TokenType::JOIN || peek_type() == TokenType::INNER || peek_type() == TokenType::LEFT) {
        stmt->joins.push_back(parse_join_clause());
    }

    stmt->where_clause = try_consume(TokenType::WHERE) ? parse_expr() : nullptr;

    // GROUP BY items are always plain-or-qualified column references (never
    // aggregate calls), parsed via parse_qualified_column_name() so a GROUP
    // BY item may carry a table qualifier (e.g. `GROUP BY d.name`, Phase
    // 4c-1b+) - NOT via parse_column_name_list(), which is also used by
    // CREATE TABLE's column list and INSERT's optional column list, neither
    // of which should ever accept a qualifier.
    if (try_consume(TokenType::GROUP)) {
        consume(TokenType::BY);
        while (true) {
            GroupByItem item;
            parse_qualified_column_name(item.table_name, item.column_name);
            stmt->group_by.push_back(std::move(item));
            if (!try_consume(TokenType::COMMA)) {
                break;
            }
        }
    }

    // HAVING is parsed via the general expression entry point (parse_expr()),
    // not a dedicated list parser, since it is a single boolean expression,
    // not a comma-separated list. parse_term() (reached through parse_expr's
    // descent) now recognizes aggregate-call syntax in any expression
    // position, so `HAVING COUNT(*) > 5` is already handled with no special
    // casing here - see parse_term()'s docs.
    stmt->having_clause = try_consume(TokenType::HAVING) ? parse_expr() : nullptr;

    if (try_consume(TokenType::ORDER)) {
        consume(TokenType::BY);
        stmt->order_by = parse_order_by_list();
    }

    // -1 is the sentinel meaning "clause absent" for both limit and offset.
    stmt->limit = -1;
    stmt->offset = -1;
    if (try_consume(TokenType::LIMIT)) {
        stmt->limit = consume_integer_literal();
        if (try_consume(TokenType::OFFSET)) {
            stmt->offset = consume_integer_literal();
        }
    }

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::string Parser::parse_optional_table_alias() {
    if (try_consume(TokenType::AS)) {
        // AS mandates a following alias - no fallback to "no alias" once AS
        // has been consumed.
        return consume_identifier();
    }
    if (peek_type() == TokenType::IDENTIFIER) {
        // Bare alias, e.g. "FROM employees e" - safe to treat as an alias
        // unconditionally, since every clause keyword that could legally
        // follow a table name here tokenizes to its own dedicated TokenType,
        // never IDENTIFIER (see this method's docs in parser.hpp).
        return consume_identifier();
    }
    return std::string();
}

JoinClause Parser::parse_join_clause() {
    // Caller has already peeked and confirmed the current token is JOIN,
    // INNER, or LEFT. LEFT [OUTER] JOIN takes its own branch (OUTER is
    // always optional after LEFT, mirroring how INNER is always optional
    // before a bare JOIN); otherwise consume the optional INNER (a no-op if
    // not present) followed by the mandatory JOIN, exactly as before.
    JoinClause clause;
    if (try_consume(TokenType::LEFT)) {
        clause.kind = JoinKind::LeftOuter;
        try_consume(TokenType::OUTER);
        consume(TokenType::JOIN);
    } else {
        try_consume(TokenType::INNER);
        consume(TokenType::JOIN);
        clause.kind = JoinKind::Inner;
    }

    clause.table_name = consume_identifier();
    clause.table_alias = parse_optional_table_alias();

    consume(TokenType::ON);
    clause.on_condition = parse_expr();

    return clause;
}

void Parser::parse_select_list(std::vector<SelectItem>& out_items) {
    // Loop body parses exactly one comma-separated item per iteration; the
    // outer while (try_consume(COMMA)) drives repetition, matching the style
    // of parse_column_name_list() and parse_order_by_list() above. Each item
    // is appended directly to out_items, in order, so a plain column and an
    // aggregate call can freely interleave in the resulting list exactly as
    // they appeared in the SQL source.
    while (true) {
        bool is_aggregate_call = false;
        switch (peek_type()) {
            case TokenType::COUNT_KW:
            case TokenType::SUM_KW:
            case TokenType::AVG_KW:
            case TokenType::MIN_KW:
            case TokenType::MAX_KW:
                is_aggregate_call = true;
                break;
            default:
                is_aggregate_call = false;
                break;
        }

        if (is_aggregate_call) {
            SelectItem item;
            item.item_kind = SelectItemKind::Aggregate;
            item.aggregate = parse_aggregate_call();
            out_items.push_back(std::move(item));
        } else {
            // Plain projection item: a qualified-or-unqualified column
            // reference (Phase 4c-1b+), via the helper shared with the
            // GROUP BY list and parse_order_by_list() - see
            // parse_qualified_column_name()'s docs.
            SelectItem item;
            item.item_kind = SelectItemKind::Column;
            parse_qualified_column_name(item.table_name, item.column_name);
            out_items.push_back(std::move(item));
        }

        if (!try_consume(TokenType::COMMA)) {
            break;
        }
    }
}

void Parser::parse_qualified_column_name(std::string& out_table_name, std::string& out_column_name) {
    // First identifier is provisionally the column name; if a DOT follows,
    // it is actually the table qualifier and the SECOND identifier is the
    // real column name - mirrors parse_term()'s IDENTIFIER ['.' IDENTIFIER]
    // handling for a ColumnRefExpr, just without building an Expr node.
    std::string first = consume_identifier();
    if (try_consume(TokenType::DOT)) {
        out_table_name = std::move(first);
        out_column_name = consume_identifier();
    } else {
        out_table_name.clear();
        out_column_name = std::move(first);
    }
}

std::unique_ptr<AggregateExpr> Parser::parse_aggregate_call() {
    // Caller has already peeked and confirmed the current token is one of
    // these five - consume_any() here, not consume(), since there is no
    // single expected TokenType to assert against.
    AggregateFunc func{};
    switch (peek_type()) {
        case TokenType::COUNT_KW: func = AggregateFunc::Count; break;
        case TokenType::SUM_KW:   func = AggregateFunc::Sum;   break;
        case TokenType::AVG_KW:   func = AggregateFunc::Avg;   break;
        case TokenType::MIN_KW:   func = AggregateFunc::Min;   break;
        case TokenType::MAX_KW:   func = AggregateFunc::Max;   break;
        default:
            // Unreachable given the documented precondition, but kept so
            // this switch stays exhaustive against every TokenType case
            // label listed above without falling through to undefined
            // `func`.
            throw_error("expected an aggregate function keyword (COUNT, SUM, AVG, MIN, or MAX)");
    }
    consume_any();  // the COUNT_KW/SUM_KW/AVG_KW/MIN_KW/MAX_KW token
    consume(TokenType::LPAREN);

    if (peek_type() == TokenType::STAR) {
        // STAR is only legal directly after COUNT - SUM(*)/AVG(*)/MIN(*)/
        // MAX(*) are not valid SQL.
        if (func != AggregateFunc::Count) {
            throw_error("* is only valid as an argument to COUNT");
        }
        consume_any();
        consume(TokenType::RPAREN);
        return std::make_unique<AggregateExpr>(AggregateFunc::Count, /*count_star=*/true, /*dist=*/false, nullptr);
    }

    bool dist = try_consume(TokenType::DISTINCT);
    std::unique_ptr<Expr> arg = parse_expr();
    consume(TokenType::RPAREN);
    return std::make_unique<AggregateExpr>(func, /*count_star=*/false, dist, std::move(arg));
}

std::unique_ptr<InsertStatement> Parser::parse_insert() {
    consume(TokenType::INSERT);
    consume(TokenType::INTO);

    auto stmt = std::make_unique<InsertStatement>();
    stmt->table = consume_identifier();

    // Optional explicit column list: INSERT INTO t (a, b) VALUES (...)
    if (try_consume(TokenType::LPAREN)) {
        stmt->columns = parse_column_name_list();
        consume(TokenType::RPAREN);
    }

    consume(TokenType::VALUES);
    consume(TokenType::LPAREN);
    stmt->values.push_back(parse_expr());
    while (try_consume(TokenType::COMMA)) {
        stmt->values.push_back(parse_expr());
    }
    consume(TokenType::RPAREN);

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<UpdateStatement> Parser::parse_update() {
    consume(TokenType::UPDATE);

    auto stmt = std::make_unique<UpdateStatement>();
    stmt->table = consume_identifier();
    consume(TokenType::SET);

    stmt->assignments.push_back(parse_assignment());
    while (try_consume(TokenType::COMMA)) {
        stmt->assignments.push_back(parse_assignment());
    }

    stmt->where_clause = try_consume(TokenType::WHERE) ? parse_expr() : nullptr;

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<DeleteStatement> Parser::parse_delete() {
    consume(TokenType::DELETE);
    consume(TokenType::FROM);

    auto stmt = std::make_unique<DeleteStatement>();
    stmt->table = consume_identifier();

    stmt->where_clause = try_consume(TokenType::WHERE) ? parse_expr() : nullptr;

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<Stmt> Parser::parse_create() {
    consume(TokenType::CREATE);

    if (peek_type() == TokenType::TABLE) {
        return parse_create_table();
    }
    if (peek_type() == TokenType::INDEX) {
        return parse_create_index();
    }
    throw_error("expected TABLE or INDEX after CREATE");
}

std::unique_ptr<CreateTableStatement> Parser::parse_create_table() {
    consume(TokenType::TABLE);

    auto stmt = std::make_unique<CreateTableStatement>();
    stmt->table = consume_identifier();

    consume(TokenType::LPAREN);
    stmt->columns.push_back(parse_column_def());
    while (try_consume(TokenType::COMMA)) {
        stmt->columns.push_back(parse_column_def());
    }
    consume(TokenType::RPAREN);

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<CreateIndexStatement> Parser::parse_create_index() {
    consume(TokenType::INDEX);

    auto stmt = std::make_unique<CreateIndexStatement>();
    stmt->index_name = consume_identifier();

    consume(TokenType::ON);
    stmt->table = consume_identifier();

    consume(TokenType::LPAREN);
    stmt->column = consume_identifier();
    consume(TokenType::RPAREN);

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<Stmt> Parser::parse_drop() {
    // parse() dispatches on peek_type() WITHOUT consuming, so every
    // statement parser is responsible for consuming its own leading
    // keyword(s) — DROP here, mirroring SELECT/INSERT/UPDATE/DELETE/CREATE.
    consume(TokenType::DROP);

    if (peek_type() == TokenType::TABLE) {
        return parse_drop_table();
    }
    if (peek_type() == TokenType::INDEX) {
        return parse_drop_index();
    }
    throw_error("expected TABLE or INDEX after DROP");
}

std::unique_ptr<DropTableStatement> Parser::parse_drop_table() {
    consume(TokenType::TABLE);

    auto stmt = std::make_unique<DropTableStatement>();
    stmt->table = consume_identifier();

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<DropIndexStatement> Parser::parse_drop_index() {
    consume(TokenType::INDEX);

    auto stmt = std::make_unique<DropIndexStatement>();
    stmt->index_name = consume_identifier();

    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<BeginStatement> Parser::parse_begin() {
    // Entered with the current token being either BEGIN or START - peek
    // first so the right TRANSACTION rule (optional vs. mandatory) below
    // can be applied for the spelling actually used.
    const bool started_with_start = (peek_type() == TokenType::START);
    if (started_with_start) {
        consume(TokenType::START);
        // START's only valid form is START TRANSACTION - there is no bare
        // "START" statement, so TRANSACTION is mandatory here.
        consume(TokenType::TRANSACTION);
    } else {
        consume(TokenType::BEGIN);
        // BEGIN TRANSACTION and bare BEGIN are synonyms - TRANSACTION is
        // optional after BEGIN.
        try_consume(TokenType::TRANSACTION);
    }

    // Transaction-control statements carry no data and accept no trailing
    // tokens other than an optional SEMICOLON — reject anything else (e.g.
    // "BEGIN extra_garbage;") explicitly rather than silently ignoring it,
    // unlike the trailing-garbage-after-semicolon tolerance documented for
    // multi-statement buffers elsewhere in this file.
    if (peek_type() != TokenType::SEMICOLON && peek_type() != TokenType::EOF_TOKEN) {
        throw_error("expected end of statement after BEGIN/START TRANSACTION");
    }

    try_consume(TokenType::SEMICOLON);
    return std::make_unique<BeginStatement>();
}

std::unique_ptr<CommitStatement> Parser::parse_commit() {
    consume(TokenType::COMMIT);

    if (peek_type() != TokenType::SEMICOLON && peek_type() != TokenType::EOF_TOKEN) {
        throw_error("expected end of statement after COMMIT");
    }

    try_consume(TokenType::SEMICOLON);
    return std::make_unique<CommitStatement>();
}

std::unique_ptr<Stmt> Parser::parse_rollback() {
    consume(TokenType::ROLLBACK);

    if (try_consume(TokenType::TO)) {
        // ROLLBACK TO SAVEPOINT name - the savepoint-targeting form, which
        // never ends the transaction (see RollbackToSavepointStatement's
        // docs in ast.hpp).
        consume(TokenType::SAVEPOINT);
        auto stmt = std::make_unique<RollbackToSavepointStatement>();
        stmt->name = consume_identifier();

        if (peek_type() != TokenType::SEMICOLON && peek_type() != TokenType::EOF_TOKEN) {
            throw_error("expected end of statement after ROLLBACK TO SAVEPOINT name");
        }
        try_consume(TokenType::SEMICOLON);
        return stmt;
    }

    if (peek_type() != TokenType::SEMICOLON && peek_type() != TokenType::EOF_TOKEN) {
        throw_error("expected end of statement after ROLLBACK");
    }

    try_consume(TokenType::SEMICOLON);
    return std::make_unique<RollbackStatement>();
}

std::unique_ptr<SavepointStatement> Parser::parse_savepoint() {
    consume(TokenType::SAVEPOINT);

    auto stmt = std::make_unique<SavepointStatement>();
    stmt->name = consume_identifier();

    if (peek_type() != TokenType::SEMICOLON && peek_type() != TokenType::EOF_TOKEN) {
        throw_error("expected end of statement after SAVEPOINT name");
    }
    try_consume(TokenType::SEMICOLON);
    return stmt;
}

std::unique_ptr<ReleaseSavepointStatement> Parser::parse_release_savepoint() {
    consume(TokenType::RELEASE);
    consume(TokenType::SAVEPOINT);

    auto stmt = std::make_unique<ReleaseSavepointStatement>();
    stmt->name = consume_identifier();

    if (peek_type() != TokenType::SEMICOLON && peek_type() != TokenType::EOF_TOKEN) {
        throw_error("expected end of statement after RELEASE SAVEPOINT name");
    }
    try_consume(TokenType::SEMICOLON);
    return stmt;
}

// ===========================================================================
// Clause and definition parsers
// ===========================================================================

std::vector<std::string> Parser::parse_column_name_list() {
    std::vector<std::string> cols;
    cols.push_back(consume_identifier());
    while (try_consume(TokenType::COMMA)) {
        cols.push_back(consume_identifier());
    }
    return cols;
}

ColumnDef Parser::parse_column_def() {
    std::string name = consume_identifier();
    TypeId type = parse_type_id();

    uint32_t length = 0;
    if (type == TypeId::VARCHAR) {
        consume(TokenType::LPAREN);
        length = static_cast<uint32_t>(consume_integer_literal());
        consume(TokenType::RPAREN);
    }

    bool nullable = true;
    bool primary_key = false;

    // Column constraints may appear in any combination and (per the grammar
    // notes) any order; loop until none of the recognised constraint
    // keywords match the current token.
    while (peek_type() == TokenType::NOT || peek_type() == TokenType::PRIMARY ||
           peek_type() == TokenType::UNIQUE) {
        if (try_consume(TokenType::NOT)) {
            consume(TokenType::NULL_KW);
            nullable = false;
        } else if (try_consume(TokenType::PRIMARY)) {
            consume(TokenType::KEY);
            primary_key = true;
        } else if (try_consume(TokenType::UNIQUE)) {
            // Accepted but not represented in ColumnDef in this phase —
            // Phase 2 does not enforce uniqueness constraints beyond the
            // implicit primary key, so the keyword is simply consumed.
        }
    }

    // ColumnDef is a plain aggregate (no unique_ptr members, no
    // user-declared constructor), so brace-initialisation is safe here.
    return ColumnDef{name, type, length, nullable, primary_key};
}

TypeId Parser::parse_type_id() {
    switch (peek_type()) {
        case TokenType::INT_KW:
        case TokenType::INTEGER_KW:
            // INT and INTEGER are synonyms for the same type.
            consume_any();
            return TypeId::INTEGER;
        case TokenType::BIGINT_KW:
            consume_any();
            return TypeId::BIGINT;
        case TokenType::FLOAT_KW:
            consume_any();
            return TypeId::FLOAT;
        case TokenType::DOUBLE_KW:
            consume_any();
            return TypeId::DOUBLE;
        case TokenType::VARCHAR_KW:
            consume_any();
            return TypeId::VARCHAR;
        case TokenType::BOOLEAN_KW:
        case TokenType::BOOL_KW:
            // BOOLEAN and BOOL are synonyms for the same type.
            consume_any();
            return TypeId::BOOLEAN;
        case TokenType::TIMESTAMP_KW:
            consume_any();
            return TypeId::TIMESTAMP;
        default:
            throw_error("expected a type keyword (INT, BIGINT, FLOAT, DOUBLE, VARCHAR, BOOLEAN, TIMESTAMP)");
    }
}

Assignment Parser::parse_assignment() {
    std::string col = consume_identifier();
    consume(TokenType::EQ);
    std::unique_ptr<Expr> val = parse_expr();
    // Assignment is move-only (owns a unique_ptr<Expr>); use the explicit
    // 2-arg constructor rather than brace-init to make the move obvious.
    return Assignment(std::move(col), std::move(val));
}

std::vector<OrderByClause> Parser::parse_order_by_list() {
    std::vector<OrderByClause> items;

    while (true) {
        std::string table_name;
        std::string col;
        parse_qualified_column_name(table_name, col);
        bool ascending = true;
        if (try_consume(TokenType::DESC)) {
            ascending = false;
        } else {
            try_consume(TokenType::ASC);
        }
        items.push_back(OrderByClause{std::move(table_name), std::move(col), ascending});

        if (!try_consume(TokenType::COMMA)) {
            break;
        }
    }

    return items;
}

// ===========================================================================
// Expression parsers (recursive descent, precedence low -> high:
// OR, AND, NOT, comparison, term)
// ===========================================================================

std::unique_ptr<Expr> Parser::parse_expr() {
    return parse_or_expr();
}

std::unique_ptr<Expr> Parser::parse_or_expr() {
    std::unique_ptr<Expr> left = parse_and_expr();
    while (try_consume(TokenType::OR)) {
        std::unique_ptr<Expr> right = parse_and_expr();
        left = std::make_unique<BinaryExpr>(std::move(left), BinaryOp::Or, std::move(right));
    }
    return left;
}

std::unique_ptr<Expr> Parser::parse_and_expr() {
    std::unique_ptr<Expr> left = parse_not_expr();
    while (try_consume(TokenType::AND)) {
        std::unique_ptr<Expr> right = parse_not_expr();
        left = std::make_unique<BinaryExpr>(std::move(left), BinaryOp::And, std::move(right));
    }
    return left;
}

std::unique_ptr<Expr> Parser::parse_not_expr() {
    if (try_consume(TokenType::NOT)) {
        // Right-associative: NOT NOT x parses as NOT (NOT x) via recursion.
        return std::make_unique<UnaryExpr>(UnaryOp::Not, parse_not_expr());
    }
    return parse_comparison();
}

std::unique_ptr<Expr> Parser::parse_comparison() {
    std::unique_ptr<Expr> left = parse_term();

    BinaryOp op{};
    switch (peek_type()) {
        case TokenType::EQ:
            op = BinaryOp::Eq;
            break;
        case TokenType::NEQ:
            op = BinaryOp::Neq;
            break;
        case TokenType::LT:
            op = BinaryOp::Lt;
            break;
        case TokenType::GT:
            op = BinaryOp::Gt;
            break;
        case TokenType::LEQ:
            op = BinaryOp::Leq;
            break;
        case TokenType::GEQ:
            op = BinaryOp::Geq;
            break;
        default:
            // No comparison operator present — just the bare term. Chained
            // comparisons (a < b < c) are not supported; callers must use
            // explicit AND, matching the grammar in parser.hpp.
            return left;
    }

    consume_any();
    std::unique_ptr<Expr> right = parse_term();
    return std::make_unique<BinaryExpr>(std::move(left), op, std::move(right));
}

std::unique_ptr<Expr> Parser::parse_term() {
    if (try_consume(TokenType::LPAREN)) {
        std::unique_ptr<Expr> e = parse_expr();
        consume(TokenType::RPAREN);
        return e;
    }

    if (peek_type() == TokenType::INTEGER_LITERAL) {
        const Token& tok = consume_any();
        int64_t n = 0;
        try {
            n = std::stoll(tok.value);
        } catch (const std::out_of_range&) {
            throw_error("integer literal out of range");
        } catch (const std::invalid_argument&) {
            throw_error("integer literal out of range");
        }
        // Promote to BIGINT only when the literal does not fit in int32_t;
        // this keeps small literals using the more common INTEGER type
        // while still supporting large literals without overflow.
        if (n >= static_cast<int64_t>(std::numeric_limits<int32_t>::min()) &&
            n <= static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
            return std::make_unique<LiteralExpr>(Value(static_cast<int32_t>(n)));
        }
        return std::make_unique<LiteralExpr>(Value(n, TypeId::BIGINT));
    }

    if (peek_type() == TokenType::FLOAT_LITERAL) {
        const Token& tok = consume_any();
        double d = 0.0;
        try {
            d = std::stod(tok.value);
        } catch (const std::out_of_range&) {
            throw_error("float literal out of range");
        } catch (const std::invalid_argument&) {
            throw_error("float literal out of range");
        }
        return std::make_unique<LiteralExpr>(Value(static_cast<double>(d)));
    }

    if (peek_type() == TokenType::STRING_LITERAL) {
        // Tokenizer::tokenize() already strips the surrounding single quotes
        // from STRING_LITERAL's value field (see tokenizer.hpp), so the raw
        // value can be used directly.
        const Token& tok = consume_any();
        return std::make_unique<LiteralExpr>(Value(tok.value));
    }

    if (try_consume(TokenType::TRUE_KW)) {
        return std::make_unique<LiteralExpr>(Value(true));
    }

    if (try_consume(TokenType::FALSE_KW)) {
        return std::make_unique<LiteralExpr>(Value(false));
    }

    if (try_consume(TokenType::NULL_KW)) {
        // Default-constructed Value() is the SQL NULL representation
        // (type INVALID, is_null() == true) per value.hpp.
        return std::make_unique<LiteralExpr>(Value());
    }

    if (try_consume(TokenType::MINUS)) {
        // Unary minus folds directly into a negative LiteralExpr rather than
        // a UnaryExpr — see the WHY note on Parser::parse_term() in
        // parser.hpp: the executor only ever needs the final value.
        if (peek_type() == TokenType::INTEGER_LITERAL) {
            const Token& tok = consume_any();
            int64_t n = 0;
            try {
                n = std::stoll(tok.value);
            } catch (const std::out_of_range&) {
                throw_error("integer literal out of range");
            } catch (const std::invalid_argument&) {
                throw_error("integer literal out of range");
            }
            n = -n;
            if (n >= static_cast<int64_t>(std::numeric_limits<int32_t>::min()) &&
                n <= static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
                return std::make_unique<LiteralExpr>(Value(static_cast<int32_t>(n)));
            }
            return std::make_unique<LiteralExpr>(Value(n, TypeId::BIGINT));
        }
        if (peek_type() == TokenType::FLOAT_LITERAL) {
            const Token& tok = consume_any();
            double d = 0.0;
            try {
                d = std::stod(tok.value);
            } catch (const std::out_of_range&) {
                throw_error("float literal out of range");
            } catch (const std::invalid_argument&) {
                throw_error("float literal out of range");
            }
            return std::make_unique<LiteralExpr>(Value(static_cast<double>(-d)));
        }
        throw_error("expected a number after unary minus");
    }

    if (peek_type() == TokenType::IDENTIFIER) {
        std::string name = consume_identifier();
        if (try_consume(TokenType::DOT)) {
            std::string col = consume_identifier();
            return std::make_unique<ColumnRefExpr>(name, col);
        }
        return std::make_unique<ColumnRefExpr>(std::string(), name);
    }

    // An aggregate function call is syntactically legal in ANY expression
    // position this parser reaches - not just the top-level SELECT list
    // (parse_select_list()) - so that e.g. `HAVING COUNT(*) > 5` parses via
    // this same general expression descent. Whether an aggregate appearing
    // somewhere other than the SELECT list or HAVING is actually meaningful
    // is left for the Planner/Executor to reject - see this method's own
    // docs in parser.hpp.
    switch (peek_type()) {
        case TokenType::COUNT_KW:
        case TokenType::SUM_KW:
        case TokenType::AVG_KW:
        case TokenType::MIN_KW:
        case TokenType::MAX_KW:
            return parse_aggregate_call();
        default:
            break;
    }

    throw_error("expected an expression (literal, column reference, aggregate function call, or parenthesised sub-expression)");
}

}  // namespace minidb
