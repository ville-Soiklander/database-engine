#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "parser/ast.hpp"
#include "parser/parse_error.hpp"
#include "parser/tokenizer.hpp"

/**
 * @file parser.hpp
 * @brief Recursive-descent SQL parser that converts a token stream to an AST.
 *
 * ## Overview
 *
 * The Parser (Module 7) sits immediately after the Tokenizer (Module 6) in
 * the MiniDB SQL execution pipeline.  It consumes the flat vector of Token
 * objects produced by Tokenizer::tokenize() and returns a heap-allocated Stmt
 * node representing the first complete SQL statement found in the stream.
 *
 * ## Expression grammar (BNF)
 *
 * @code
 * expr       = or_expr
 * or_expr    = and_expr  ( OR  and_expr  )*
 * and_expr   = not_expr  ( AND not_expr  )*
 * not_expr   = NOT not_expr
 *            | comparison
 * comparison = term ( op term )?
 * op         = '=' | '<>' | '!=' | '<' | '>' | '<=' | '>='
 * term       = '(' expr ')'
 *            | integer_literal
 *            | float_literal
 *            | string_literal
 *            | TRUE | FALSE | NULL
 *            | '-' integer_literal      (unary minus → negative int)
 *            | '-' float_literal        (unary minus → negative float)
 *            | IDENTIFIER ['.' IDENTIFIER]   (column ref, optional table prefix)
 * @endcode
 *
 * ## Statement grammar (informal)
 *
 * @code
 * statement = select_stmt
 *           | insert_stmt
 *           | update_stmt
 *           | delete_stmt
 *           | create_stmt
 *           | drop_stmt
 *
 * select_stmt = SELECT [DISTINCT] select_list FROM IDENTIFIER
 *               [WHERE expr]
 *               [ORDER BY order_list]
 *               [LIMIT integer [OFFSET integer]]
 *               [';']
 *
 * select_list = '*' | IDENTIFIER (',' IDENTIFIER)*
 *
 * insert_stmt = INSERT INTO IDENTIFIER ['(' column_list ')']
 *               VALUES '(' expr_list ')'
 *               [';']
 *
 * update_stmt = UPDATE IDENTIFIER SET assignment (',' assignment)*
 *               [WHERE expr] [';']
 *
 * delete_stmt = DELETE FROM IDENTIFIER [WHERE expr] [';']
 *
 * create_stmt = CREATE TABLE IDENTIFIER '(' column_def_list ')' [';']
 *             | CREATE INDEX IDENTIFIER ON IDENTIFIER '(' IDENTIFIER ')' [';']
 *
 * drop_stmt   = DROP TABLE IDENTIFIER [';']
 *
 * column_def  = IDENTIFIER type_kw ['(' integer ')']
 *               [NOT NULL] [PRIMARY KEY]
 *
 * type_kw     = INT | INTEGER | BIGINT | FLOAT | DOUBLE
 *             | VARCHAR | BOOLEAN | BOOL | TIMESTAMP
 *
 * assignment  = IDENTIFIER '=' expr
 *
 * order_list  = IDENTIFIER [ASC | DESC] (',' IDENTIFIER [ASC | DESC])*
 *
 * column_list = IDENTIFIER (',' IDENTIFIER)*
 *
 * expr_list   = expr (',' expr)*
 * @endcode
 *
 * ## Error handling
 *
 * The parser throws ParseError on any syntax violation.  ParseError carries
 * the line and column of the offending token so that a REPL or CLI can
 * display user-friendly diagnostics.  The caller catches ParseError; no
 * partial AST node is ever returned.
 *
 * ## Thread safety
 *
 * Parser holds mutable state (pos_ and tokens_) that is reset at the
 * beginning of each parse() call.  A single Parser instance must NOT be
 * called concurrently from multiple threads.  It IS safe to call parse()
 * sequentially on the same instance for multiple SQL statements.
 *
 * ## Usage example
 *
 * @code
 *   minidb::Tokenizer tokenizer;
 *   minidb::Parser    parser;
 *
 *   auto tokens = tokenizer.tokenize("SELECT * FROM users WHERE id = 1;");
 *   try {
 *       auto stmt = parser.parse(tokens);
 *       if (stmt && stmt->kind() == minidb::StmtKind::Select) {
 *           auto& sel = static_cast<minidb::SelectStatement&>(*stmt);
 *           // sel.table == "users", sel.select_star == true
 *       }
 *   } catch (const minidb::ParseError& e) {
 *       std::cerr << "Parse error at line " << e.line
 *                 << " col " << e.col << ": " << e.what() << "\n";
 *   }
 * @endcode
 */

namespace minidb {

/**
 * @brief Recursive-descent SQL parser for MiniDB's SQL subset.
 *
 * Converts a flat token stream (produced by Tokenizer) into a typed
 * Statement AST node.  The parser is stateless between calls: each call to
 * parse() resets pos_ and tokens_ before beginning, making Parser safe to
 * reuse across multiple SQL statements.
 *
 * See the @file docblock for the full BNF grammar and usage examples.
 */
class Parser {
public:
    /**
     * @brief Parses the first complete SQL statement from @p tokens.
     *
     * Consumes tokens starting at the beginning of @p tokens.  A trailing
     * SEMICOLON token is consumed if present.  Parsing stops at the first
     * EOF_TOKEN, which must exist — Tokenizer::tokenize() always appends one.
     *
     * If the token stream begins immediately with an EOF_TOKEN (i.e. the
     * input was empty or contained only whitespace/comments), nullptr is
     * returned to indicate an empty statement rather than throwing.
     *
     * @param tokens  Token stream from Tokenizer::tokenize().  Must end with
     *                at least one EOF_TOKEN token.
     *
     * @return A heap-allocated Stmt node, or nullptr if @p tokens contains
     *         only an EOF_TOKEN (empty / whitespace-only input).  The return
     *         value is never nullptr for non-empty SQL input.
     *
     * @throws ParseError if the token stream contains a syntax error, such as
     *         an unexpected token, a missing required keyword, or a
     *         malformed column definition.
     */
    std::unique_ptr<Stmt> parse(const std::vector<Token>& tokens);

private:
    // -----------------------------------------------------------------------
    // Parser state for the current parse() call
    // -----------------------------------------------------------------------

    /**
     * @brief Current index into *tokens_.
     *
     * Reset to 0 at the start of each parse() call.  Incremented by
     * consume_any() and by the typed consume() overloads.
     */
    std::size_t pos_{0};

    /**
     * @brief Non-owning pointer to the token vector for the current parse() call.
     *
     * Points into the vector passed by the caller; the caller retains
     * ownership.  Set to nullptr between calls.
     */
    const std::vector<Token>* tokens_{nullptr};

    // -----------------------------------------------------------------------
    // Low-level token access helpers
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the current token without consuming it.
     *
     * The current position (pos_) is not advanced.  Safe to call at any
     * point, including when pos_ points at the terminal EOF_TOKEN.
     *
     * @return Const reference to the token at index pos_ in *tokens_.
     */
    const Token& peek() const;

    /**
     * @brief Returns the type of the current token without consuming it.
     *
     * Convenience wrapper around peek().type so call sites avoid the
     * two-level member access.
     *
     * @return The TokenType of the token at the current position.
     */
    TokenType peek_type() const;

    /**
     * @brief Consumes the current token and returns it, asserting its type.
     *
     * Advances pos_ by one.  If the current token's type does not match
     * @p expected, throws ParseError at the current token's position.
     *
     * @param expected  The required token type.
     *
     * @return Const reference to the consumed token (before advancing pos_).
     *
     * @throws ParseError if peek_type() != @p expected.
     */
    const Token& consume(TokenType expected);

    /**
     * @brief Consumes the current token unconditionally and returns it.
     *
     * Advances pos_ by one without any type check.  Used when the caller
     * has already verified the token type via peek() or a switch statement.
     *
     * @return Const reference to the token at the position before advancing.
     */
    const Token& consume_any();

    /**
     * @brief Conditionally consumes the current token if it matches @p type.
     *
     * Advances pos_ by one only when the current token's type equals @p type.
     * Does nothing if the types differ.
     *
     * @param type  The token type to match.
     *
     * @return true if a token was consumed (types matched); false otherwise.
     */
    bool try_consume(TokenType type);

    /**
     * @brief Consumes an IDENTIFIER token and returns its string value.
     *
     * Convenience wrapper that calls consume(TokenType::IDENTIFIER) and
     * returns the consumed token's value field.
     *
     * @return The identifier string as written in the SQL source.
     *
     * @throws ParseError if the current token is not TokenType::IDENTIFIER.
     */
    std::string consume_identifier();

    /**
     * @brief Consumes an INTEGER_LITERAL token and returns its value as int64_t.
     *
     * Parses the token's value string with std::stoll.  The parser is
     * responsible for detecting overflow and emitting a ParseError if the
     * literal exceeds the int64_t range.
     *
     * @return The integer literal value as a signed 64-bit integer.
     *
     * @throws ParseError if the current token is not TokenType::INTEGER_LITERAL.
     */
    int64_t consume_integer_literal();

    /**
     * @brief Throws a ParseError positioned at the current token.
     *
     * Extracts the line and column from peek() and constructs a ParseError
     * with @p msg as the message.  Declared [[noreturn]] so the compiler
     * knows this path never returns, enabling better warnings (e.g. for
     * switch statements with a throw_error default case).
     *
     * @param msg  Human-readable description of what was expected.
     *
     * @throws ParseError always.
     */
    [[noreturn]] void throw_error(const std::string& msg) const;

    // -----------------------------------------------------------------------
    // Top-level statement parsers
    // -----------------------------------------------------------------------

    /**
     * @brief Parses a SELECT statement starting after the SELECT keyword.
     *
     * Handles the DISTINCT modifier, the projection list (star, or an
     * order-preserving mix of column names and aggregate function calls
     * via parse_select_list() - see its docs), FROM clause (the table
     * name, then an optional alias via parse_optional_table_alias() -
     * see its docs - into `table_alias`), zero or more JOIN clauses (one
     * per parse_join_clause() call, looped for as long as the current
     * token is JOIN, INNER, or LEFT - see parse_join_clause()'s docs for
     * the exact grammar each starts - appended to `joins` in order),
     * optional WHERE clause, optional GROUP BY clause (GROUP BY consumed
     * directly here, via a comma-separated list of qualified-or-
     * unqualified column names - each one via parse_qualified_column_name(),
     * NOT parse_column_name_list(), since a GROUP BY item may now carry a
     * table qualifier - e.g. `GROUP BY d.name` - while parse_column_name_list()
     * is also used by CREATE TABLE's column list and INSERT's optional
     * column list, neither of which should ever accept a qualifier; GROUP
     * BY items are still always plain column references, never aggregate
     * calls), optional HAVING clause
     * (consumed directly here as HAVING followed by a single parse_expr()
     * call - reuses the general expression parser, NOT
     * parse_column_name_list()/parse_select_list(), since a HAVING
     * expression is a full boolean expression, not a list. Because
     * parse_term() now recognizes aggregate-call syntax in any expression
     * position - see its own docs - this single parse_expr() call is
     * already sufficient to parse e.g. `HAVING COUNT(*) > 5` with no
     * special-casing here), optional ORDER BY clause, and optional LIMIT /
     * OFFSET clause.
     *
     * Whether the resulting combination of select_items/group_by/
     * having_clause/order_by/limit/offset is actually semantically valid
     * (e.g. mixing a plain column with an aggregate when group_by is
     * empty, a GROUP BY column item that isn't itself a grouping key, or a
     * HAVING clause on a query with neither GROUP BY nor any aggregate in
     * select_items) is NOT checked here - that is Planner::plan_select()'s
     * job (a semantic check, not a syntax one), so this method can parse
     * e.g. `SELECT dept, COUNT(*) FROM t ORDER BY dept` or `SELECT name
     * FROM t HAVING age > 5` without complaint even though the Planner
     * will later reject both.
     *
     * @return Heap-allocated SelectStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<SelectStatement> parse_select();

    /**
     * @brief Parses an optional table alias: `[AS] IDENTIFIER`, or nothing.
     *
     * Used identically by parse_select() (for the FROM table) and
     * parse_join_clause() (for a joined table) - both need the exact same
     * "AS alias | bare alias | no alias at all" grammar.
     *
     * Whether an alias follows is unambiguous at the token level with no
     * lookahead tricks needed: if the current token is AS, an alias
     * (consumed after it) is mandatory; otherwise, if the current token is
     * a bare IDENTIFIER, it IS the alias (every SQL keyword that could
     * legally follow a table name here - JOIN, INNER, WHERE, GROUP, ORDER,
     * LIMIT, or end of statement - tokenizes to its OWN dedicated
     * TokenType, never IDENTIFIER, so an IDENTIFIER in this position can
     * never be mistaken for the start of the next clause); otherwise
     * (anything else - JOIN, WHERE, SEMICOLON, EOF_TOKEN, ...) there is no
     * alias at all.
     *
     * @return The alias, or an empty string if none was written.
     *
     * @throws ParseError if the current token is AS but no IDENTIFIER
     *         follows it.
     */
    std::string parse_optional_table_alias();

    /**
     * @brief Parses one JOIN clause:
     *        `(([INNER] JOIN) | (LEFT [OUTER] JOIN)) table_name
     *        [parse_optional_table_alias()] ON expr`.
     *
     * Assumes the current token is already known to start a JOIN clause
     * (JOIN; INNER followed by JOIN; or LEFT, optionally followed by
     * OUTER, followed by JOIN) - callers (parse_select()'s loop) must
     * peek and check this first; this method does not peek for that
     * initial check, but DOES consume every keyword token that actually
     * begins the clause. `JoinClause::kind` is `JoinKind::Inner` for a
     * bare `JOIN` or `INNER JOIN` (synonyms), or `JoinKind::LeftOuter`
     * for `LEFT JOIN` or `LEFT OUTER JOIN` (also synonyms - OUTER is
     * always optional after LEFT, mirroring how INNER is always optional
     * before a plain JOIN).
     *
     * @return The parsed JoinClause, with a non-null on_condition.
     *
     * @throws ParseError if the table name, ON keyword, or the ON
     *         condition expression is missing.
     */
    JoinClause parse_join_clause();

    /**
     * @brief Parses a SELECT statement's non-star projection list into
     *        @p out_items, starting at the first item (the caller has
     *        already ruled out a leading STAR token).
     *
     * Parses one or more comma-separated items, in order. Each item is
     * either:
     *  - A qualified-or-unqualified column reference - IDENTIFIER ['.'
     *    IDENTIFIER], via parse_qualified_column_name() (Phase 4c-1b+;
     *    before JOINs existed this was always unqualified, but the
     *    grammar itself never restricted it) - appended to @p out_items
     *    as a `SelectItem{SelectItemKind::Column, table_name, name,
     *    nullptr}`.
     *  - An aggregate function call, recognized by peeking for one of
     *    COUNT_KW/SUM_KW/AVG_KW/MIN_KW/MAX_KW and, if found, delegating
     *    the actual call syntax to parse_aggregate_call() (shared with
     *    parse_term(), which recognizes the exact same call syntax in any
     *    general expression position, e.g. inside a HAVING clause) -
     *    appended to @p out_items as a
     *    `SelectItem{SelectItemKind::Aggregate, "", "", aggregate_expr}`.
     *
     * @param out_items Appended to, in order, for each item parsed. Must
     *        be empty on entry (this method does not clear it).
     *
     * @throws ParseError on any syntax violation, including STAR appearing
     *         as an aggregate argument for anything other than COUNT_KW.
     */
    void parse_select_list(std::vector<SelectItem>& out_items);

    /**
     * @brief Parses one qualified-or-unqualified column name:
     *        `IDENTIFIER ['.' IDENTIFIER]`.
     *
     * Shared by parse_select_list() (a Column item), the GROUP BY list
     * (parsed inline in parse_select() - see its docs), and
     * parse_order_by_list() - the three SELECT-statement positions where
     * a column name may optionally carry a table qualifier but is never
     * itself a general expression (unlike WHERE/ON/HAVING, parsed via
     * parse_term(), which builds a ColumnRefExpr using this exact same
     * grammar but through its own, separate logic - not reused here, to
     * avoid coupling this lighter-weight, list-only helper to full
     * expression parsing).
     *
     * @param out_table_name  Set to the text before the dot, or cleared
     *        to "" if no dot was present.
     * @param out_column_name Set to the column name (the text after the
     *        dot, or the sole identifier if unqualified).
     *
     * @throws ParseError if the current token is not an IDENTIFIER, or if
     *         a DOT is present but not followed by another IDENTIFIER.
     */
    void parse_qualified_column_name(std::string& out_table_name, std::string& out_column_name);

    /**
     * @brief Parses one aggregate function call, assuming the current
     *        token is already known to be COUNT_KW/SUM_KW/AVG_KW/MIN_KW/
     *        or MAX_KW (callers - parse_select_list() and parse_term() -
     *        must peek and check this first; this method does not peek).
     *
     * Grammar: (COUNT_KW|SUM_KW|AVG_KW|MIN_KW|MAX_KW) LPAREN
     * (STAR | [DISTINCT] parse_expr()) RPAREN. STAR is only legal directly
     * after COUNT_KW (producing `is_count_star = true`, `argument =
     * nullptr`); every other function requires a single argument
     * expression. Extracted as its own method (rather than living solely
     * inside parse_select_list(), as it did before HAVING needed the same
     * syntax in a general expression position) so parse_select_list() and
     * parse_term() share exactly one implementation of this grammar.
     *
     * @return Heap-allocated AggregateExpr node.
     *
     * @throws ParseError if LPAREN is missing, if STAR is used with any
     *         function other than COUNT_KW, if the argument expression or
     *         RPAREN is missing.
     */
    std::unique_ptr<AggregateExpr> parse_aggregate_call();

    /**
     * @brief Parses an INSERT statement starting after the INSERT keyword.
     *
     * Consumes INTO, the table name, an optional parenthesised column list,
     * the VALUES keyword, and the parenthesised expression list.
     *
     * @return Heap-allocated InsertStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<InsertStatement> parse_insert();

    /**
     * @brief Parses an UPDATE statement starting after the UPDATE keyword.
     *
     * Consumes the table name, SET keyword, one or more comma-separated
     * assignments, and an optional WHERE clause.
     *
     * @return Heap-allocated UpdateStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<UpdateStatement> parse_update();

    /**
     * @brief Parses a DELETE statement starting after the DELETE keyword.
     *
     * Consumes the FROM keyword, the table name, and an optional WHERE clause.
     *
     * @return Heap-allocated DeleteStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<DeleteStatement> parse_delete();

    /**
     * @brief Parses a CREATE statement, dispatching on the next keyword.
     *
     * Consumes the keyword after CREATE to determine whether to call
     * parse_create_table() (TABLE keyword) or parse_create_index()
     * (INDEX keyword).  Throws ParseError for any other keyword.
     *
     * @return Heap-allocated CreateTableStatement or CreateIndexStatement node.
     *
     * @throws ParseError if the keyword after CREATE is neither TABLE nor INDEX.
     */
    std::unique_ptr<Stmt> parse_create();

    /**
     * @brief Parses a CREATE TABLE statement starting after "CREATE TABLE".
     *
     * Consumes the table name and a parenthesised, comma-separated list of
     * column definitions.  Each definition is parsed by parse_column_def().
     *
     * @return Heap-allocated CreateTableStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<CreateTableStatement> parse_create_table();

    /**
     * @brief Parses a CREATE INDEX statement starting after "CREATE INDEX".
     *
     * Consumes the index name, ON keyword, table name, and the
     * parenthesised single column name.
     *
     * @return Heap-allocated CreateIndexStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<CreateIndexStatement> parse_create_index();

    /**
     * @brief Parses a DROP statement, dispatching on the next keyword.
     *
     * Consumes the DROP keyword, then the keyword after it to determine
     * whether to call parse_drop_table() (TABLE keyword) or
     * parse_drop_index() (INDEX keyword). Mirrors parse_create()'s
     * dispatch pattern exactly.
     *
     * @return Heap-allocated DropTableStatement or DropIndexStatement node.
     *
     * @throws ParseError if the keyword after DROP is neither TABLE nor INDEX.
     */
    std::unique_ptr<Stmt> parse_drop();

    /**
     * @brief Parses a DROP TABLE statement starting after the DROP keyword.
     *
     * Consumes the TABLE keyword and the table name.
     *
     * @return Heap-allocated DropTableStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<DropTableStatement> parse_drop_table();

    /**
     * @brief Parses a DROP INDEX statement starting after the DROP keyword.
     *
     * Consumes the INDEX keyword and the index name.
     *
     * @return Heap-allocated DropIndexStatement node.
     *
     * @throws ParseError on any syntax violation.
     */
    std::unique_ptr<DropIndexStatement> parse_drop_index();

    /**
     * @brief Parses a BEGIN/START statement starting after the BEGIN or
     *        START keyword.
     *
     * Represents: BEGIN, BEGIN TRANSACTION, or START TRANSACTION - all
     * three produce an identical BeginStatement node (see its docs for why
     * these are pure synonyms). If the current token (right after BEGIN)
     * is TRANSACTION, consumes it; if the statement started with START,
     * TRANSACTION is mandatory (there is no bare "START" form). Only an
     * optional trailing SEMICOLON is permitted after that, before
     * end-of-statement.
     *
     * @return Heap-allocated BeginStatement node. Carries no data.
     *
     * @throws ParseError if any unexpected token follows, or if START is
     *         not followed by TRANSACTION.
     */
    std::unique_ptr<BeginStatement> parse_begin();

    /**
     * @brief Parses a COMMIT statement starting after the COMMIT keyword.
     *
     * Represents: COMMIT
     *
     * No table name or other tokens may follow; only an optional trailing
     * SEMICOLON is permitted before end-of-statement.
     *
     * @return Heap-allocated CommitStatement node. Carries no data.
     *
     * @throws ParseError if any unexpected token follows COMMIT.
     */
    std::unique_ptr<CommitStatement> parse_commit();

    /**
     * @brief Parses a ROLLBACK statement starting after the ROLLBACK keyword.
     *
     * Represents: ROLLBACK, or ROLLBACK TO SAVEPOINT name.
     *
     * If the token right after ROLLBACK is TO, this is the savepoint form:
     * consumes TO, then the mandatory SAVEPOINT keyword, then an IDENTIFIER
     * (the savepoint name), and returns a RollbackToSavepointStatement.
     * Otherwise, no further tokens may follow except an optional trailing
     * SEMICOLON, and a plain RollbackStatement is returned.
     *
     * @return Heap-allocated RollbackStatement or RollbackToSavepointStatement node.
     *
     * @throws ParseError if any unexpected token follows ROLLBACK (or
     *         ROLLBACK TO), or if TO is not followed by SAVEPOINT + an
     *         identifier.
     */
    std::unique_ptr<Stmt> parse_rollback();

    /**
     * @brief Parses a SAVEPOINT statement starting after the SAVEPOINT keyword.
     *
     * Represents: SAVEPOINT name
     *
     * Consumes a single IDENTIFIER (the savepoint name); only an optional
     * trailing SEMICOLON is permitted after that.
     *
     * @return Heap-allocated SavepointStatement node.
     *
     * @throws ParseError if no IDENTIFIER follows SAVEPOINT, or if any
     *         unexpected token follows the name.
     */
    std::unique_ptr<SavepointStatement> parse_savepoint();

    /**
     * @brief Parses a RELEASE statement starting after the RELEASE keyword.
     *
     * Represents: RELEASE SAVEPOINT name
     *
     * Consumes the mandatory SAVEPOINT keyword, then a single IDENTIFIER
     * (the savepoint name); only an optional trailing SEMICOLON is
     * permitted after that.
     *
     * @return Heap-allocated ReleaseSavepointStatement node.
     *
     * @throws ParseError if RELEASE is not followed by SAVEPOINT + an
     *         identifier, or if any unexpected token follows the name.
     */
    std::unique_ptr<ReleaseSavepointStatement> parse_release_savepoint();

    // -----------------------------------------------------------------------
    // Clause and definition parsers
    // -----------------------------------------------------------------------

    /**
     * @brief Parses a comma-separated list of column name identifiers.
     *
     * Expects the current token to be an IDENTIFIER.  Continues consuming
     * COMMA + IDENTIFIER pairs until no COMMA follows.  Used for the
     * optional column list in INSERT and for the SELECT projection list.
     *
     * @return Vector of column name strings in order of appearance.
     *
     * @throws ParseError if any expected IDENTIFIER is missing.
     */
    std::vector<std::string> parse_column_name_list();

    /**
     * @brief Parses a single column definition for CREATE TABLE.
     *
     * Parses: IDENTIFIER type_kw ['(' integer ')'] [NOT NULL] [PRIMARY KEY]
     *
     * Sets ColumnDef::nullable to false if NOT NULL is present (default true),
     * and sets ColumnDef::primary_key to true if PRIMARY KEY is present
     * (default false).
     *
     * @return Populated ColumnDef struct.
     *
     * @throws ParseError if the column name or type keyword is missing or
     *         if VARCHAR is not followed by a parenthesised length.
     */
    ColumnDef parse_column_def();

    /**
     * @brief Parses a SQL type keyword and maps it to a TypeId.
     *
     * Consumes one of the type keyword tokens (INT_KW, INTEGER_KW, BIGINT_KW,
     * FLOAT_KW, DOUBLE_KW, VARCHAR_KW, BOOLEAN_KW, BOOL_KW, TIMESTAMP_KW)
     * and returns the corresponding TypeId enumerator.
     *
     * | Token        | TypeId            |
     * |--------------|-------------------|
     * | INT_KW       | TypeId::INTEGER   |
     * | INTEGER_KW   | TypeId::INTEGER   |
     * | BIGINT_KW    | TypeId::BIGINT    |
     * | FLOAT_KW     | TypeId::FLOAT     |
     * | DOUBLE_KW    | TypeId::DOUBLE    |
     * | VARCHAR_KW   | TypeId::VARCHAR   |
     * | BOOLEAN_KW   | TypeId::BOOLEAN   |
     * | BOOL_KW      | TypeId::BOOLEAN   |
     * | TIMESTAMP_KW | TypeId::TIMESTAMP |
     *
     * @return The TypeId corresponding to the consumed keyword.
     *
     * @throws ParseError if the current token is not a recognised type keyword.
     */
    TypeId parse_type_id();

    /**
     * @brief Parses a single SET assignment: IDENTIFIER '=' expr.
     *
     * Used by parse_update() to consume each comma-separated assignment
     * in the SET clause.
     *
     * @return Populated Assignment struct (move-only due to unique_ptr<Expr>).
     *
     * @throws ParseError if the IDENTIFIER or '=' is missing, or if the
     *         value expression is syntactically invalid.
     */
    Assignment parse_assignment();

    /**
     * @brief Parses a comma-separated ORDER BY column list.
     *
     * Each element is: IDENTIFIER ['.' IDENTIFIER] [ASC | DESC] - the
     * column name itself is parsed via parse_qualified_column_name() (see
     * its docs; Phase 4c-1b+ allows an optional table qualifier here, e.g.
     * `ORDER BY e.id`). The direction defaults to ascending (true) if
     * omitted.
     *
     * @return Vector of OrderByClause structs in order of appearance.
     *
     * @throws ParseError if an expected column name identifier is missing.
     */
    std::vector<OrderByClause> parse_order_by_list();

    // -----------------------------------------------------------------------
    // Expression parsers (recursive descent, Pratt-style precedence)
    // -----------------------------------------------------------------------

    /**
     * @brief Entry point for expression parsing; delegates to parse_or_expr().
     *
     * All callers that need to parse an expression (WHERE clause, SET value,
     * VALUES element) call this method, which handles the lowest-precedence
     * operator level (OR) and recurses upward through the grammar.
     *
     * @return Heap-allocated Expr node representing the full expression.
     *
     * @throws ParseError if no valid expression can be parsed at the current
     *         position.
     */
    std::unique_ptr<Expr> parse_expr();

    /**
     * @brief Parses an OR expression: and_expr (OR and_expr)*.
     *
     * OR has the lowest precedence of any operator in the MiniDB grammar.
     * Produces a left-associative chain of BinaryExpr(BinaryOp::Or) nodes
     * when multiple OR operators are present.
     *
     * @return Heap-allocated Expr node (BinaryExpr or whatever parse_and_expr returns).
     *
     * @throws ParseError if parse_and_expr() fails.
     */
    std::unique_ptr<Expr> parse_or_expr();

    /**
     * @brief Parses an AND expression: not_expr (AND not_expr)*.
     *
     * AND has higher precedence than OR.  Produces a left-associative chain
     * of BinaryExpr(BinaryOp::And) nodes when multiple AND operators appear.
     *
     * @return Heap-allocated Expr node.
     *
     * @throws ParseError if parse_not_expr() fails.
     */
    std::unique_ptr<Expr> parse_and_expr();

    /**
     * @brief Parses a NOT expression: NOT not_expr | comparison.
     *
     * NOT has higher precedence than AND.  When NOT is present, wraps the
     * following not_expr in a UnaryExpr(UnaryOp::Not).  Multiple successive
     * NOT keywords are handled by recursion (right-associative).
     *
     * @return Heap-allocated Expr node.
     *
     * @throws ParseError if parse_comparison() fails.
     */
    std::unique_ptr<Expr> parse_not_expr();

    /**
     * @brief Parses a comparison: term [op term].
     *
     * Comparison operators (=, <>, !=, <, >, <=, >=) have higher precedence
     * than NOT.  At most one comparison operator is consumed; chained
     * comparisons (a < b < c) must use explicit AND.
     *
     * @return Heap-allocated Expr node (BinaryExpr if an operator is present,
     *         otherwise whatever parse_term() returns).
     *
     * @throws ParseError if parse_term() fails.
     */
    std::unique_ptr<Expr> parse_comparison();

    /**
     * @brief Parses a primary (leaf) expression: literals, column refs,
     *        an aggregate function call, or a parenthesised sub-expression.
     *
     * Handles:
     * - '(' expr ')' — grouped sub-expression
     * - integer_literal, float_literal, string_literal
     * - TRUE_KW, FALSE_KW — boolean literals
     * - NULL_KW — SQL NULL literal
     * - '-' integer_literal / '-' float_literal — unary minus (negative literal)
     * - IDENTIFIER ['.' IDENTIFIER] — column reference with optional table prefix
     * - COUNT_KW/SUM_KW/AVG_KW/MIN_KW/MAX_KW — an aggregate function call,
     *   delegated to parse_aggregate_call() (shared with
     *   parse_select_list(), which recognizes the identical call syntax at
     *   the top-level SELECT-list position). This makes an aggregate call
     *   syntactically legal in ANY expression position this parser reaches
     *   - not just HAVING (the motivating case: `HAVING COUNT(*) > 5`
     *   requires it), but also e.g. WHERE, an UPDATE SET value, or an
     *   INSERT VALUES entry. Whether an aggregate appearing in one of
     *   those OTHER positions is actually meaningful is NOT checked by the
     *   Parser at all (this method has no notion of which clause is
     *   currently being parsed) - Planner::plan_select() raises PlanError
     *   if `where_clause` contains any AggregateExpr (a WHERE predicate
     *   runs per-row, before any aggregation could have happened), and the
     *   executor pipeline for SET/VALUES has no path that would ever
     *   resolve one either (ExprEvaluator::evaluate() throws on
     *   ExprKind::Aggregate unless constructed with the HAVING-specific
     *   3-argument constructor - see its docs), so an aggregate written in
     *   one of those positions still reliably fails, just one stage later
     *   than a dedicated syntax check would catch it.
     *
     * WHY fold unary minus into LiteralExpr here rather than using UnaryExpr:
     * the executor only needs to evaluate the value, not reconstruct the sign.
     * Storing a negative Value directly avoids an extra allocation and an
     * extra dispatch step at execution time.
     *
     * @return Heap-allocated Expr node.
     *
     * @throws ParseError if none of the above patterns match the current
     *         token, or if parse_aggregate_call() throws.
     */
    std::unique_ptr<Expr> parse_term();
};

}  // namespace minidb
