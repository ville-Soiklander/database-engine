/**
 * @file tokenizer_test.cpp
 * @brief Unit tests for the MiniDB SQL Tokenizer.
 *
 * Coverage: keywords, type keywords, literals, identifiers, operators,
 * punctuation, comments, line/column tracking, full SQL statements,
 * and edge cases including invalid input and unterminated strings.
 */

#include <gtest/gtest.h>
#include "parser/tokenizer.hpp"

namespace minidb {

// ---------------------------------------------------------------------------
// Test helper
// ---------------------------------------------------------------------------

/**
 * @brief Tokenize @p sql and strip the trailing EOF_TOKEN.
 *
 * WHY: most tests only care about the real tokens, not the sentinel.
 * Keeping the helper in the same namespace lets tests compare Token
 * structs directly without extra namespace qualifiers.
 *
 * @param sql  SQL string to tokenize.
 * @return     All tokens except the final EOF_TOKEN.
 */
// WHY the anonymous namespace: this helper needs internal linkage, and an
// anonymous namespace is preferred over file-scope `static`
// (misc-use-anonymous-namespace).
namespace {

std::vector<Token> tok(const std::string& sql) {
    Tokenizer t;
    auto tokens = t.tokenize(sql);
    if (!tokens.empty() && tokens.back().type == TokenType::EOF_TOKEN) {
        tokens.pop_back();
    }
    return tokens;
}

}  // namespace

// ---------------------------------------------------------------------------
// TokenizerEmpty
// ---------------------------------------------------------------------------

TEST(TokenizerEmpty, EmptyString) {
    // tok() strips the EOF_TOKEN, so an empty input produces an empty vector.
    EXPECT_TRUE(tok("").empty());

    // tokenize() itself must still emit exactly one EOF_TOKEN.
    Tokenizer t;
    auto tokens = t.tokenize("");
    ASSERT_EQ(tokens.size(), 1u);
    EXPECT_EQ(tokens[0].type, TokenType::EOF_TOKEN);
}

TEST(TokenizerEmpty, WhitespaceOnly) {
    // All whitespace characters must be silently skipped.
    EXPECT_TRUE(tok("   \t\n  ").empty());
}

// ---------------------------------------------------------------------------
// TokenizerKeywords
// ---------------------------------------------------------------------------

TEST(TokenizerKeywords, SelectFrom) {
    auto t = tok("SELECT FROM");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::SELECT);
    EXPECT_EQ(t[1].type, TokenType::FROM);
}

TEST(TokenizerKeywords, InsertIntoValues) {
    // Keywords must be recognised case-insensitively.
    auto t = tok("INSERT INTO values");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::INSERT);
    EXPECT_EQ(t[1].type, TokenType::INTO);
    EXPECT_EQ(t[2].type, TokenType::VALUES);
}

TEST(TokenizerKeywords, CreateTable) {
    auto t = tok("CREATE TABLE");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::CREATE);
    EXPECT_EQ(t[1].type, TokenType::TABLE);
}

TEST(TokenizerKeywords, GroupBy) {
    auto t = tok("GROUP BY");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::GROUP);
    EXPECT_EQ(t[1].type, TokenType::BY);
}

TEST(TokenizerKeywords, Having) {
    auto t = tok("HAVING");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::HAVING);
    EXPECT_EQ(t[0].value, "HAVING");
}

TEST(TokenizerKeywords, HavingIsCaseInsensitive) {
    auto t = tok("having");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::HAVING);
    EXPECT_EQ(t[0].value, "HAVING");
}

TEST(TokenizerKeywords, DropIndex) {
    auto t = tok("DROP INDEX");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::DROP);
    EXPECT_EQ(t[1].type, TokenType::INDEX);
}

TEST(TokenizerKeywords, Join) {
    auto t = tok("JOIN");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::JOIN);
    EXPECT_EQ(t[0].value, "JOIN");
}

TEST(TokenizerKeywords, JoinIsCaseInsensitive) {
    auto t = tok("join");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::JOIN);
    EXPECT_EQ(t[0].value, "JOIN");
}

TEST(TokenizerKeywords, InnerJoin) {
    auto t = tok("INNER JOIN");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::INNER);
    EXPECT_EQ(t[1].type, TokenType::JOIN);
}

TEST(TokenizerKeywords, Left) {
    auto t = tok("LEFT");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::LEFT);
    EXPECT_EQ(t[0].value, "LEFT");
}

TEST(TokenizerKeywords, LeftIsCaseInsensitive) {
    auto t = tok("left");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::LEFT);
    EXPECT_EQ(t[0].value, "LEFT");
}

TEST(TokenizerKeywords, Outer) {
    auto t = tok("OUTER");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::OUTER);
    EXPECT_EQ(t[0].value, "OUTER");
}

TEST(TokenizerKeywords, OuterIsCaseInsensitive) {
    auto t = tok("outer");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::OUTER);
    EXPECT_EQ(t[0].value, "OUTER");
}

TEST(TokenizerKeywords, LeftOuterJoin) {
    auto t = tok("LEFT OUTER JOIN");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::LEFT);
    EXPECT_EQ(t[1].type, TokenType::OUTER);
    EXPECT_EQ(t[2].type, TokenType::JOIN);
}

TEST(TokenizerKeywords, As) {
    auto t = tok("AS");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::AS);
    EXPECT_EQ(t[0].value, "AS");
}

TEST(TokenizerKeywords, AsIsCaseInsensitive) {
    auto t = tok("as");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::AS);
    EXPECT_EQ(t[0].value, "AS");
}

// ---------------------------------------------------------------------------
// TokenizerAggregateKeywords
// ---------------------------------------------------------------------------

TEST(TokenizerAggregateKeywords, AllFiveFunctions) {
    auto t = tok("COUNT SUM AVG MIN MAX");
    ASSERT_EQ(t.size(), 5u);
    EXPECT_EQ(t[0].type, TokenType::COUNT_KW);
    EXPECT_EQ(t[1].type, TokenType::SUM_KW);
    EXPECT_EQ(t[2].type, TokenType::AVG_KW);
    EXPECT_EQ(t[3].type, TokenType::MIN_KW);
    EXPECT_EQ(t[4].type, TokenType::MAX_KW);
}

TEST(TokenizerAggregateKeywords, CaseInsensitive) {
    // Mirrors TokenizerTransactionKeywords.CaseInsensitive - keywords are
    // matched case-insensitively across the whole keyword set.
    auto t = tok("count Sum avg MIN max");
    ASSERT_EQ(t.size(), 5u);
    EXPECT_EQ(t[0].type, TokenType::COUNT_KW);
    EXPECT_EQ(t[1].type, TokenType::SUM_KW);
    EXPECT_EQ(t[2].type, TokenType::AVG_KW);
    EXPECT_EQ(t[3].type, TokenType::MIN_KW);
    EXPECT_EQ(t[4].type, TokenType::MAX_KW);
}

TEST(TokenizerAggregateKeywords, ValueIsCanonicalUppercase) {
    auto t = tok("count");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::COUNT_KW);
    EXPECT_EQ(t[0].value, "COUNT");
}

// ---------------------------------------------------------------------------
// TokenizerTransactionKeywords
// ---------------------------------------------------------------------------

TEST(TokenizerTransactionKeywords, BeginCommitRollback) {
    auto t = tok("BEGIN COMMIT ROLLBACK");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::BEGIN);
    EXPECT_EQ(t[1].type, TokenType::COMMIT);
    EXPECT_EQ(t[2].type, TokenType::ROLLBACK);
}

TEST(TokenizerTransactionKeywords, CaseInsensitive) {
    // Keywords are matched case-insensitively, consistent with the rest of
    // the keyword set (see TokenizerTypeKeywords.CaseInsensitive).
    auto t = tok("begin Commit rollBACK");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::BEGIN);
    EXPECT_EQ(t[1].type, TokenType::COMMIT);
    EXPECT_EQ(t[2].type, TokenType::ROLLBACK);
}

TEST(TokenizerTransactionKeywords, SavepointKeywords) {
    auto t = tok("TRANSACTION START SAVEPOINT RELEASE TO");
    ASSERT_EQ(t.size(), 5u);
    EXPECT_EQ(t[0].type, TokenType::TRANSACTION);
    EXPECT_EQ(t[1].type, TokenType::START);
    EXPECT_EQ(t[2].type, TokenType::SAVEPOINT);
    EXPECT_EQ(t[3].type, TokenType::RELEASE);
    EXPECT_EQ(t[4].type, TokenType::TO);
}

TEST(TokenizerTransactionKeywords, SavepointKeywordsCaseInsensitive) {
    // Mirrors TokenizerTransactionKeywords.CaseInsensitive for BEGIN/COMMIT/
    // ROLLBACK - the same case-insensitivity applies to every new keyword.
    auto t = tok("transaction Start savepoint Release to");
    ASSERT_EQ(t.size(), 5u);
    EXPECT_EQ(t[0].type, TokenType::TRANSACTION);
    EXPECT_EQ(t[1].type, TokenType::START);
    EXPECT_EQ(t[2].type, TokenType::SAVEPOINT);
    EXPECT_EQ(t[3].type, TokenType::RELEASE);
    EXPECT_EQ(t[4].type, TokenType::TO);
}

TEST(TokenizerTransactionKeywords, BeginTransactionSequence) {
    // "BEGIN TRANSACTION" must tokenize as two separate keyword tokens -
    // the Parser decides whether TRANSACTION is optional/mandatory.
    auto t = tok("BEGIN TRANSACTION");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::BEGIN);
    EXPECT_EQ(t[1].type, TokenType::TRANSACTION);
}

TEST(TokenizerTransactionKeywords, StartTransactionSequence) {
    auto t = tok("START TRANSACTION");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::START);
    EXPECT_EQ(t[1].type, TokenType::TRANSACTION);
}

TEST(TokenizerTransactionKeywords, RollbackToSavepointSequence) {
    auto t = tok("ROLLBACK TO SAVEPOINT sp1");
    ASSERT_EQ(t.size(), 4u);
    EXPECT_EQ(t[0].type, TokenType::ROLLBACK);
    EXPECT_EQ(t[1].type, TokenType::TO);
    EXPECT_EQ(t[2].type, TokenType::SAVEPOINT);
    EXPECT_EQ(t[3].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[3].value, "sp1");
}

TEST(TokenizerTransactionKeywords, ReleaseSavepointSequence) {
    auto t = tok("RELEASE SAVEPOINT sp1");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::RELEASE);
    EXPECT_EQ(t[1].type, TokenType::SAVEPOINT);
    EXPECT_EQ(t[2].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[2].value, "sp1");
}

TEST(TokenizerTransactionKeywords, ValuePreservesCanonicalUppercase) {
    // Keyword tokens carry the canonical uppercase spelling in value,
    // regardless of how they were cased in the source (see Token::value docs
    // in tokenizer.hpp).
    auto t = tok("begin");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::BEGIN);
    EXPECT_EQ(t[0].value, "BEGIN");
}

TEST(TokenizerKeywords, LogicalKeywords) {
    auto t = tok("AND OR NOT IS LIKE");
    ASSERT_EQ(t.size(), 5u);
    EXPECT_EQ(t[0].type, TokenType::AND);
    EXPECT_EQ(t[1].type, TokenType::OR);
    EXPECT_EQ(t[2].type, TokenType::NOT);
    EXPECT_EQ(t[3].type, TokenType::IS);
    EXPECT_EQ(t[4].type, TokenType::LIKE);
}

// ---------------------------------------------------------------------------
// TokenizerTypeKeywords
// ---------------------------------------------------------------------------

TEST(TokenizerTypeKeywords, TypeKeywords) {
    auto t = tok("INT INTEGER BIGINT FLOAT DOUBLE VARCHAR BOOLEAN BOOL TIMESTAMP");
    ASSERT_EQ(t.size(), 9u);
    EXPECT_EQ(t[0].type, TokenType::INT_KW);
    EXPECT_EQ(t[1].type, TokenType::INTEGER_KW);
    EXPECT_EQ(t[2].type, TokenType::BIGINT_KW);
    EXPECT_EQ(t[3].type, TokenType::FLOAT_KW);
    EXPECT_EQ(t[4].type, TokenType::DOUBLE_KW);
    EXPECT_EQ(t[5].type, TokenType::VARCHAR_KW);
    EXPECT_EQ(t[6].type, TokenType::BOOLEAN_KW);
    EXPECT_EQ(t[7].type, TokenType::BOOL_KW);
    EXPECT_EQ(t[8].type, TokenType::TIMESTAMP_KW);
}

TEST(TokenizerTypeKeywords, CaseInsensitive) {
    // Lowercase type keywords must still be recognised.
    auto t = tok("int varchar boolean");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::INT_KW);
    EXPECT_EQ(t[1].type, TokenType::VARCHAR_KW);
    EXPECT_EQ(t[2].type, TokenType::BOOLEAN_KW);
}

// ---------------------------------------------------------------------------
// TokenizerNullBool
// ---------------------------------------------------------------------------

TEST(TokenizerNullBool, NullKw) {
    auto t = tok("NULL");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::NULL_KW);
    EXPECT_EQ(t[0].value, "NULL");
}

TEST(TokenizerNullBool, TrueKw) {
    auto t = tok("TRUE");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::TRUE_KW);
    EXPECT_EQ(t[0].value, "TRUE");
}

TEST(TokenizerNullBool, FalseKw) {
    auto t = tok("FALSE");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::FALSE_KW);
    EXPECT_EQ(t[0].value, "FALSE");
}

// ---------------------------------------------------------------------------
// TokenizerLiterals
// ---------------------------------------------------------------------------

TEST(TokenizerLiterals, IntegerLiteral) {
    auto t = tok("42");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::INTEGER_LITERAL);
    EXPECT_EQ(t[0].value, "42");
}

TEST(TokenizerLiterals, ZeroLiteral) {
    auto t = tok("0");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::INTEGER_LITERAL);
    EXPECT_EQ(t[0].value, "0");
}

TEST(TokenizerLiterals, FloatLiteral) {
    auto t = tok("3.14");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::FLOAT_LITERAL);
    EXPECT_EQ(t[0].value, "3.14");
}

TEST(TokenizerLiterals, FloatLiteralLong) {
    auto t = tok("1234.5678");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::FLOAT_LITERAL);
    EXPECT_EQ(t[0].value, "1234.5678");
}

TEST(TokenizerLiterals, StringLiteral) {
    // The surrounding single quotes must NOT appear in Token::value.
    auto t = tok("'hello world'");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::STRING_LITERAL);
    EXPECT_EQ(t[0].value, "hello world");
}

TEST(TokenizerLiterals, StringLiteralEmpty) {
    // An empty string literal '' is valid; value is an empty string.
    auto t = tok("''");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::STRING_LITERAL);
    EXPECT_EQ(t[0].value, "");
}

// ---------------------------------------------------------------------------
// TokenizerIdentifiers
// ---------------------------------------------------------------------------

TEST(TokenizerIdentifiers, SimpleIdentifier) {
    auto t = tok("myTable");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[0].value, "myTable");
}

TEST(TokenizerIdentifiers, UnderscoreIdentifier) {
    auto t = tok("my_col_123");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[0].value, "my_col_123");
}

TEST(TokenizerIdentifiers, IdentifierPreservesCase) {
    // Identifiers must NOT be uppercased; that would break case-sensitive names.
    auto t = tok("MyTable");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[0].value, "MyTable");
}

// ---------------------------------------------------------------------------
// TokenizerOperators
// ---------------------------------------------------------------------------

TEST(TokenizerOperators, Comparison) {
    auto t = tok("= <> < > <= >=");
    ASSERT_EQ(t.size(), 6u);
    EXPECT_EQ(t[0].type, TokenType::EQ);
    EXPECT_EQ(t[1].type, TokenType::NEQ);
    EXPECT_EQ(t[2].type, TokenType::LT);
    EXPECT_EQ(t[3].type, TokenType::GT);
    EXPECT_EQ(t[4].type, TokenType::LEQ);
    EXPECT_EQ(t[5].type, TokenType::GEQ);
}

TEST(TokenizerOperators, Star) {
    auto t = tok("*");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::STAR);
}

TEST(TokenizerOperators, Arithmetic) {
    auto t = tok("+ - /");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::PLUS);
    EXPECT_EQ(t[1].type, TokenType::MINUS);
    EXPECT_EQ(t[2].type, TokenType::SLASH);
}

TEST(TokenizerOperators, NotEqual_BangEq) {
    // Both != and <> must produce NEQ.
    auto t = tok("!=");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::NEQ);
}

TEST(TokenizerOperators, LessGreater) {
    auto t = tok("<>");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::NEQ);
}

TEST(TokenizerOperators, Mixed) {
    // Identifiers mixed with an operator should each become their own token.
    auto t = tok("a < b");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[1].type, TokenType::LT);
    EXPECT_EQ(t[2].type, TokenType::IDENTIFIER);
}

// ---------------------------------------------------------------------------
// TokenizerPunctuation
// ---------------------------------------------------------------------------

TEST(TokenizerPunctuation, AllPunctuation) {
    auto t = tok("( ) , ; .");
    ASSERT_EQ(t.size(), 5u);
    EXPECT_EQ(t[0].type, TokenType::LPAREN);
    EXPECT_EQ(t[1].type, TokenType::RPAREN);
    EXPECT_EQ(t[2].type, TokenType::COMMA);
    EXPECT_EQ(t[3].type, TokenType::SEMICOLON);
    EXPECT_EQ(t[4].type, TokenType::DOT);
}

TEST(TokenizerPunctuation, DotAccess) {
    // "t.id" must split into three tokens with a DOT in the middle.
    // WHY: the dot is a punctuation token, not part of an identifier.
    auto t = tok("t.id");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[0].value, "t");
    EXPECT_EQ(t[1].type, TokenType::DOT);
    EXPECT_EQ(t[1].value, "");
    EXPECT_EQ(t[2].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[2].value, "id");
}

TEST(TokenizerPunctuation, Semicolon) {
    // No whitespace around ';' — it must still split correctly.
    auto t = tok("a;b");
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[1].type, TokenType::SEMICOLON);
    EXPECT_EQ(t[2].type, TokenType::IDENTIFIER);
}

// ---------------------------------------------------------------------------
// TokenizerComments
// ---------------------------------------------------------------------------

TEST(TokenizerComments, LineComment) {
    // Everything after "--" on the same line must be silently skipped.
    auto t = tok("SELECT -- this is a comment\nFROM");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::SELECT);
    EXPECT_EQ(t[1].type, TokenType::FROM);
}

TEST(TokenizerComments, LineCommentAtEnd) {
    // A line comment at end-of-input with no trailing newline.
    auto t = tok("SELECT -- comment");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type, TokenType::SELECT);
}

TEST(TokenizerComments, BlockComment) {
    // Block comment content must be silently skipped.
    auto t = tok("SELECT /* ignored */ FROM");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type, TokenType::SELECT);
    EXPECT_EQ(t[1].type, TokenType::FROM);
}

// ---------------------------------------------------------------------------
// TokenizerLineCol
// ---------------------------------------------------------------------------

TEST(TokenizerLineCol, FirstTokenLine1Col1) {
    // The very first token in any non-empty input must be at line 1, col 1.
    auto t = tok("SELECT");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].line, 1u);
    EXPECT_EQ(t[0].col,  1u);
}

TEST(TokenizerLineCol, SecondTokenLine1) {
    // "SELECT FROM": SELECT is 6 chars, then one space, so FROM starts at col 8.
    auto t = tok("SELECT FROM");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[1].line, 1u);
    EXPECT_EQ(t[1].col,  8u);
}

TEST(TokenizerLineCol, NewlineIncrementsLine) {
    // "a\nb": the second identifier 'b' must be on line 2.
    Tokenizer tz;
    auto tokens = tz.tokenize("a\nb");

    // tokens: [IDENTIFIER "a" line1, IDENTIFIER "b" line2, EOF_TOKEN]
    ASSERT_GE(tokens.size(), 2u);
    // Find the "b" identifier (second real token at index 1).
    EXPECT_EQ(tokens[1].line, 2u);
}

// ---------------------------------------------------------------------------
// TokenizerFullSQL
// ---------------------------------------------------------------------------

TEST(TokenizerFullSQL, SelectStar) {
    auto t = tok("SELECT * FROM users;");
    ASSERT_EQ(t.size(), 5u);
    EXPECT_EQ(t[0].type, TokenType::SELECT);
    EXPECT_EQ(t[1].type, TokenType::STAR);
    EXPECT_EQ(t[2].type, TokenType::FROM);
    EXPECT_EQ(t[3].type, TokenType::IDENTIFIER);
    EXPECT_EQ(t[3].value, "users");
    EXPECT_EQ(t[4].type, TokenType::SEMICOLON);
}

TEST(TokenizerFullSQL, SelectWhere) {
    auto t = tok("SELECT id FROM t WHERE id = 42");
    ASSERT_EQ(t.size(), 8u);
    EXPECT_EQ(t[0].type,  TokenType::SELECT);
    EXPECT_EQ(t[1].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[1].value, "id");
    EXPECT_EQ(t[2].type,  TokenType::FROM);
    EXPECT_EQ(t[3].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[3].value, "t");
    EXPECT_EQ(t[4].type,  TokenType::WHERE);
    EXPECT_EQ(t[5].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[5].value, "id");
    EXPECT_EQ(t[6].type,  TokenType::EQ);
    EXPECT_EQ(t[7].type,  TokenType::INTEGER_LITERAL);
    EXPECT_EQ(t[7].value, "42");
}

TEST(TokenizerFullSQL, InsertStatement) {
    auto t = tok("INSERT INTO t VALUES (1, 'hello')");
    ASSERT_EQ(t.size(), 9u);
    EXPECT_EQ(t[0].type,  TokenType::INSERT);
    EXPECT_EQ(t[1].type,  TokenType::INTO);
    EXPECT_EQ(t[2].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[2].value, "t");
    EXPECT_EQ(t[3].type,  TokenType::VALUES);
    EXPECT_EQ(t[4].type,  TokenType::LPAREN);
    EXPECT_EQ(t[5].type,  TokenType::INTEGER_LITERAL);
    EXPECT_EQ(t[5].value, "1");
    EXPECT_EQ(t[6].type,  TokenType::COMMA);
    EXPECT_EQ(t[7].type,  TokenType::STRING_LITERAL);
    EXPECT_EQ(t[7].value, "hello");
    EXPECT_EQ(t[8].type,  TokenType::RPAREN);
}

TEST(TokenizerFullSQL, CreateTable) {
    auto t = tok("CREATE TABLE t (id INT, name VARCHAR(50))");
    ASSERT_EQ(t.size(), 13u);
    EXPECT_EQ(t[0].type,  TokenType::CREATE);
    EXPECT_EQ(t[1].type,  TokenType::TABLE);
    EXPECT_EQ(t[2].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[2].value, "t");
    EXPECT_EQ(t[3].type,  TokenType::LPAREN);
    EXPECT_EQ(t[4].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[4].value, "id");
    EXPECT_EQ(t[5].type,  TokenType::INT_KW);
    EXPECT_EQ(t[6].type,  TokenType::COMMA);
    EXPECT_EQ(t[7].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[7].value, "name");
    EXPECT_EQ(t[8].type,  TokenType::VARCHAR_KW);
    EXPECT_EQ(t[9].type,  TokenType::LPAREN);
    EXPECT_EQ(t[10].type, TokenType::INTEGER_LITERAL);
    EXPECT_EQ(t[10].value,"50");
    EXPECT_EQ(t[11].type, TokenType::RPAREN);
    EXPECT_EQ(t[12].type, TokenType::RPAREN);
}

TEST(TokenizerFullSQL, SelectWithFloat) {
    auto t = tok("SELECT x FROM t WHERE x > 3.14");
    ASSERT_EQ(t.size(), 8u);
    EXPECT_EQ(t[0].type,  TokenType::SELECT);
    EXPECT_EQ(t[1].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[1].value, "x");
    EXPECT_EQ(t[2].type,  TokenType::FROM);
    EXPECT_EQ(t[3].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[3].value, "t");
    EXPECT_EQ(t[4].type,  TokenType::WHERE);
    EXPECT_EQ(t[5].type,  TokenType::IDENTIFIER);
    EXPECT_EQ(t[5].value, "x");
    EXPECT_EQ(t[6].type,  TokenType::GT);
    EXPECT_EQ(t[7].type,  TokenType::FLOAT_LITERAL);
    EXPECT_EQ(t[7].value, "3.14");
}

// ---------------------------------------------------------------------------
// TokenizerEdgeCases
// ---------------------------------------------------------------------------

TEST(TokenizerEdgeCases, InvalidChar) {
    // An '@' character is not part of the SQL subset; must produce INVALID.
    auto t = tok("@");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].type,  TokenType::INVALID);
    EXPECT_EQ(t[0].value, "@");
}

TEST(TokenizerEdgeCases, UnterminatedString) {
    // A string literal without a closing quote must produce at least one INVALID.
    auto t = tok("'hello");
    ASSERT_FALSE(t.empty());
    // At least one token in the result must be INVALID.
    bool has_invalid = false;
    for (const auto& token : t) {
        if (token.type == TokenType::INVALID) {
            has_invalid = true;
            break;
        }
    }
    EXPECT_TRUE(has_invalid);
}

TEST(TokenizerEdgeCases, EofTokenPresent) {
    // tokenize() must always end with exactly one EOF_TOKEN.
    Tokenizer tz;
    auto tokens = tz.tokenize("a");
    ASSERT_FALSE(tokens.empty());
    EXPECT_EQ(tokens.back().type, TokenType::EOF_TOKEN);
}

TEST(TokenizerEdgeCases, NegativeNumber) {
    // A leading minus is a separate MINUS token; the parser combines them.
    // WHY: the tokenizer is intentionally kept context-free; determining
    // whether '-' is a unary operator or binary subtraction is the parser's job.
    auto t = tok("-42");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].type,  TokenType::MINUS);
    EXPECT_EQ(t[1].type,  TokenType::INTEGER_LITERAL);
    EXPECT_EQ(t[1].value, "42");
}

}  // namespace minidb
