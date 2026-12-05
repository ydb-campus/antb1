#include "antb1/sql/parser.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <format>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/source_span.h"
#include "antb1/sql/ast.h"
#include "antb1/sql/error.h"
#include "antb1/sql/lexer.h"
#include "antb1/sql/token.h"

// Hand-written recursive-descent parser for the grammar in docs/sql-subset.md:
//
//   statement   := query [';'] EOF
//   query       := [WITH cte (',' cte)*] block (UNION ALL block)*
//                  [ORDER BY order_item (',' order_item)*]
//                  [LIMIT integer] [OFFSET integer]      (LIMIT and OFFSET in either order)
//   cte         := name [columns] AS '(' query ')'
//   block       := SELECT select_list FROM from_list [WHERE expr] [GROUP BY expr (',' expr)*]
//                  [HAVING expr]
//   select_list := select_item (',' select_item)*
//   select_item := '*' | name '.' '*' | expr [[AS] identifier]
//   order_item  := expr [ASC | DESC] [NULLS (FIRST | LAST)]
//   from_list   := from_item (',' from_item | CROSS JOIN from_item | [INNER] JOIN from_item ON expr
//                  | LEFT [OUTER] JOIN from_item ON expr)*
//   from_item   := (identifier | quoted_identifier | string_literal) [[AS] alias]
//                | '(' query ')' [[AS] alias [columns]]
//   alias       := identifier | quoted_identifier, and after AS also a string_literal
//   columns     := '(' name (',' name)* ')'       (a name: as an implicit table alias)
//   expr        := precedence climbing over, from loosest to tightest: OR; AND; NOT; comparisons,
//                  [NOT] LIKE, [NOT] IN and [NOT] BETWEEN (not chained); + -; * / // %; unary -;
//                  postfix. BETWEEN's bounds are additive expressions, so it consumes its own AND.
//   postfix     := primary ('::' type)*
//   primary     := column_ref | literal | '(' expr ')' | agg_call | name '(' [expr (',' expr)*] ')'
//                | CASE [expr] (WHEN expr THEN expr)+ [ELSE expr] END | EXTRACT '(' field FROM expr
//                ')' | (CAST | TRY_CAST) '(' expr AS type ')'
//   column_ref  := [name '.'] name
//   agg_call    := COUNT '(' '*' ')' | COUNT '(' DISTINCT expr ')'
//                | (COUNT | SUM | AVG | MIN | MAX) '(' expr ')'
//   literal     := ['-'] integer | ['-'] decimal | string_literal | (DATE | TIMESTAMP)
//                  string_literal          ('-' joins the number only when no '::' follows it; a
//                  unary minus over a number, through parentheses and other minuses, joins it too:
//                  -(1) is the literal -1, as in DuckDB's parser)
//   type        := name ['(' integer (',' integer)* ')']
//
// The parser keeps expressions as written (but a minus over a number, which it folds into the
// literal, as DuckDB's parser does); what the engine answers is the binder's decision. The
// FROM list is flat (ADR 0022): each item records its connector to the items before it, and the
// list is collected in a loop, and so are a compound's blocks (ADR 0036), whose ORDER BY, LIMIT and
// OFFSET follow the last block and are the compound's own. The ON, WHERE and HAVING predicates are
// split at their top-level AND chain, collected in a loop too. A query in parentheses (a derived
// table, or the query of a common table expression) is a block of its own, with fresh
// aggregate-placement contexts, built on the heap; it ends at its ')'. Recursion is bounded: every
// level of an expression tree (but that chain) counts against kMaxDepth, and so do the levels that
// the canonical form of a cast, a unary minus or a NOT operand adds (ToSql writes x::T as CAST(x AS
// T), -x as -(x) and a = NOT b as a = (NOT b); a minus folded into a number adds no such level, but
// its operand is parsed one level down, as a parenthesized one is), and every nested query, one
// level below the clauses around it; a predicate with a top-level OR is written bare, so it reads
// back as it was parsed.
// Tokens are pulled lazily from the lexer (at most three tokens of lookahead), so work and memory
// stop at the first error whatever the input. Recognized SQL outside the grammar yields
// kUnsupported at its first offending token and names the construct; anything else yields kSyntax.
// A lexer error among the tokens the parser looked at wins over the parser's own verdict, which may
// have been reached on the placeholder end-of-input token.

namespace antb1::sql {
namespace {

template <typename T>
using Expected = std::expected<T, ParseError>;
using Status = std::expected<void, ParseError>;

// Where an operand is parsed; selects the error wording and whether aggregates are allowed.
enum class Context : std::uint8_t {
  kSelect,
  kAggregateArg,
  kOn,
  kWhere,
  kGroupBy,
  kHaving,
  kOrderBy
};

// Binding powers of the operators (see the grammar above).
constexpr int kOrPrecedence = 1;
constexpr int kAndPrecedence = 2;
constexpr int kNotPrecedence = 3;
constexpr int kComparisonPrecedence = 4;
constexpr int kAdditivePrecedence = 5;
constexpr int kMultiplicativePrecedence = 6;
constexpr int kUnaryPrecedence = 7;

// The deepest expression tree the parser builds.
constexpr std::size_t kMaxDepth = kMaxExpressionDepth;

struct Construct {
  std::string_view keyword;
  std::string_view message;
};

// Identifiers longer than every keyword below are never keywords (checked below): AUTHORIZATION.
constexpr std::size_t kMaxKeywordLength = 13;

// Words that cannot be unquoted column, table or alias names (sorted).
constexpr auto kReservedWords = std::to_array<std::string_view>({
    "ALL",   "AND",       "ANY",      "ARRAY",  "AS",       "ASC",   "BETWEEN", "BY",     "CASE",
    "CAST",  "COLLATE",   "CROSS",    "DESC",   "DISTINCT", "ELSE",  "END",     "EXCEPT", "EXISTS",
    "FALSE", "FETCH",     "FOR",      "FROM",   "FULL",     "GROUP", "HAVING",  "ILIKE",  "IN",
    "INNER", "INTERSECT", "INTERVAL", "INTO",   "IS",       "JOIN",  "LATERAL", "LEFT",   "LIKE",
    "LIMIT", "NATURAL",   "NOT",      "NULL",   "OFFSET",   "ON",    "OR",      "ORDER",  "OUTER",
    "OVER",  "QUALIFY",   "RIGHT",    "SELECT", "SIMILAR",  "SOME",  "TABLE",   "THEN",   "TRUE",
    "UNION", "USING",     "WHEN",     "WHERE",  "WINDOW",   "WITH",
});
static_assert(std::ranges::is_sorted(kReservedWords));

// Statements other than SELECT (reported at their first keyword; PIVOT_WIDER and PIVOT_LONGER are
// DuckDB's other names of PIVOT and UNPIVOT).
constexpr auto kOtherStatements = std::to_array<std::string_view>({
    "ALTER",   "ANALYZE",  "ATTACH",       "BEGIN",       "CALL",      "CHECKPOINT", "COMMIT",
    "COPY",    "CREATE",   "DELETE",       "DESCRIBE",    "DETACH",    "DROP",       "EXECUTE",
    "EXPLAIN", "EXPORT",   "GRANT",        "IMPORT",      "INSERT",    "INSTALL",    "LOAD",
    "MERGE",   "PIVOT",    "PIVOT_LONGER", "PIVOT_WIDER", "PRAGMA",    "PREPARE",    "RESET",
    "REVOKE",  "ROLLBACK", "SET",          "SHOW",        "SUMMARIZE", "TABLE",      "TRUNCATE",
    "UNPIVOT", "UPDATE",   "USE",          "VACUUM",      "VALUES",
});

// Clauses that can follow the select list, the FROM list, the predicate or LIMIT. The join keywords
// are not among them: the FROM list parses them, and elsewhere they are syntax errors, as in
// DuckDB. Nor are the set operators, which join primaries (ParseCompound, ADR 0039).
constexpr auto kUnsupportedClauses = std::to_array<Construct>({
    {.keyword = "FETCH", .message = "FETCH is not supported"},
    {.keyword = "FOR", .message = "FOR UPDATE/SHARE is not supported"},
    {.keyword = "QUALIFY", .message = "WX1: QUALIFY is not supported"},
    {.keyword = "USING", .message = "USING SAMPLE is not supported"},
});

// Keywords that start an expression outside the subset.
constexpr auto kUnsupportedOperandKeywords = std::to_array<Construct>({
    {.keyword = "ALL", .message = "ALL (quantified comparisons) is not supported"},
    {.keyword = "ANY", .message = "ANY (quantified comparisons) is not supported"},
    {.keyword = "ARRAY", .message = "ARRAY is not supported"},
    {.keyword = "FALSE", .message = "boolean literals (TRUE/FALSE) are not supported"},
    {.keyword = "INTERVAL", .message = "INTERVAL is not supported"},
    {.keyword = "NULL", .message = "NULL literals are not supported"},
    {.keyword = "SOME", .message = "SOME (quantified comparisons) is not supported"},
    {.keyword = "TRUE", .message = "boolean literals (TRUE/FALSE) are not supported"},
});

// Keywords that continue a complete operand into an expression outside the subset. They are
// checked before an implicit alias, so "SELECT a ISNULL FROM t" is never read as "a AS isnull".
// (AT TIME ZONE is one too: see UnsupportedOperator.)
constexpr auto kUnsupportedOperatorKeywords = std::to_array<Construct>({
    {.keyword = "COLLATE", .message = "COLLATE is not supported"},
    {.keyword = "GLOB", .message = "GLOB is not supported"},
    {.keyword = "ILIKE", .message = "ILIKE is not supported"},
    {.keyword = "ISNULL", .message = "ISNULL is not supported"},
    {.keyword = "NOTNULL", .message = "NOTNULL is not supported"},
    {.keyword = "SIMILAR", .message = "SIMILAR TO is not supported"},
});

// Operators written as NOT <op> (a NOT LIKE 'x', a NOT IN (...)).
constexpr auto kNegatableOperators =
    std::to_array<std::string_view>({"BETWEEN", "ILIKE", "IN", "LIKE", "SIMILAR"});

// Modifiers of a star select item (DuckDB), `*` or `t.*`.
constexpr auto kStarModifiers = std::to_array<Construct>({
    {.keyword = "EXCLUDE", .message = "SELECT * EXCLUDE is not supported"},
    {.keyword = "GLOB", .message = "SELECT * GLOB is not supported"},
    {.keyword = "ILIKE", .message = "SELECT * ILIKE is not supported"},
    {.keyword = "LIKE", .message = "SELECT * LIKE is not supported"},
    {.keyword = "NOT", .message = "SELECT * NOT LIKE is not supported"},
    {.keyword = "RENAME", .message = "SELECT * RENAME is not supported"},
    {.keyword = "REPLACE", .message = "SELECT * REPLACE is not supported"},
    {.keyword = "SIMILAR", .message = "SELECT * SIMILAR TO is not supported"},
});

// Typed literals other than DATE '...'.
constexpr auto kUnsupportedTypedLiterals = std::to_array<Construct>({
    {.keyword = "TIME", .message = "TIME literals are not supported"},
    {.keyword = "TIMESTAMPTZ", .message = "TIMESTAMPTZ literals are not supported"},
});

// Type names of two or more words (DuckDB): their first two words.
struct WordPair {
  std::string_view first;
  std::string_view second;
};
constexpr auto kMultiWordTypes = std::to_array<WordPair>({
    {.first = "BIT", .second = "VARYING"},
    {.first = "CHAR", .second = "VARYING"},
    {.first = "CHARACTER", .second = "VARYING"},
    {.first = "DOUBLE", .second = "PRECISION"},
    {.first = "NATIONAL", .second = "CHAR"},
    {.first = "NATIONAL", .second = "CHARACTER"},
    {.first = "NCHAR", .second = "VARYING"},
    {.first = "TIME", .second = "WITH"},
    {.first = "TIME", .second = "WITHOUT"},
    {.first = "TIMESTAMP", .second = "WITH"},
    {.first = "TIMESTAMP", .second = "WITHOUT"},
});

// What a word of kNotAnAlias means right after a FROM item in DuckDB, decided by the tokens that
// follow it.
enum class Follows : std::uint8_t {
  kNothing,   // no meaning there
  kJoin,      // JOIN: SEMI JOIN, ANTI JOIN, POSITIONAL JOIN
  kAsofJoin,  // JOIN, or a join kind (kJoinKinds) and JOIN: ASOF [INNER | LEFT [OUTER] | ...] JOIN
  kParen,     // '(': AT (VERSION => 1), PIVOT (...)
  kUnpivot,   // '(', INCLUDE or EXCLUDE: UNPIVOT [INCLUDE NULLS] (...)
  kSample,    // a number, '(' or a name and '(': TABLESAMPLE 10%, TABLESAMPLE reservoir(10)
};

struct NotAnAlias {
  std::string_view keyword;
  Follows follows = Follows::kNothing;
  std::string_view construct;  // the kUnsupported message where the word has its meaning
  bool after_on = false;       // the meaning also exists right after an ON condition
  bool tables_only = false;    // the meaning exists after a table or a path, not a derived table
};

// The words that DuckDB 1.5.5 refuses as table aliases (implicit or after AS) and antb1 does not
// reserve (sorted; checked below). They stay out of kReservedWords, which decides where a name
// needs quoting (result names, divergence D8): they remain column, table and function names and
// select aliases (divergence D21). After a FROM item such a word is never an alias (read as one,
// SEMI and ANTI would run an inner join instead of DuckDB's semi or anti join): kUnsupported where
// DuckDB gives it a meaning there, else a syntax error, as in DuckDB (ADR 0022). After an ON
// condition GLOB, ISNULL, NOTNULL and AT TIME ZONE continue the expression (UnsupportedOperator).
constexpr auto kNotAnAlias = std::to_array<NotAnAlias>({
    {.keyword = "ANALYSE"},
    {.keyword = "ANALYZE"},
    {.keyword = "ANTI",
     .follows = Follows::kJoin,
     .construct = "ANTI JOIN is not supported",
     .after_on = true},
    {.keyword = "ASOF",
     .follows = Follows::kAsofJoin,
     .construct = "ASOF JOIN is not supported",
     .after_on = true},
    {.keyword = "ASYMMETRIC"},
    {.keyword = "AT",
     .follows = Follows::kParen,
     .construct = "AT (time travel) is not supported",
     .tables_only = true},
    {.keyword = "AUTHORIZATION"},
    {.keyword = "BINARY"},
    {.keyword = "BOTH"},
    {.keyword = "CHECK"},
    {.keyword = "COLLATION"},
    {.keyword = "COLUMN"},
    {.keyword = "CONCURRENTLY"},
    {.keyword = "CONSTRAINT"},
    {.keyword = "CREATE"},
    {.keyword = "DEFAULT"},
    {.keyword = "DEFERRABLE"},
    {.keyword = "DESCRIBE"},
    {.keyword = "DO"},
    {.keyword = "FOREIGN"},
    {.keyword = "FREEZE"},
    {.keyword = "GLOB"},
    {.keyword = "INITIALLY"},
    {.keyword = "ISNULL"},
    {.keyword = "LAMBDA"},
    {.keyword = "LEADING"},
    {.keyword = "NOTNULL"},
    {.keyword = "ONLY"},
    {.keyword = "OVERLAPS"},
    {.keyword = "PIVOT",
     .follows = Follows::kParen,
     .construct = "PIVOT is not supported",
     .after_on = true},
    {.keyword = "PIVOT_LONGER"},
    {.keyword = "PIVOT_WIDER"},
    {.keyword = "PLACING"},
    {.keyword = "POSITIONAL",
     .follows = Follows::kJoin,
     .construct = "POSITIONAL JOIN is not supported",
     .after_on = true},
    {.keyword = "PRIMARY"},
    {.keyword = "REFERENCES"},
    {.keyword = "RETURNING"},
    {.keyword = "SEMI",
     .follows = Follows::kJoin,
     .construct = "SEMI JOIN is not supported",
     .after_on = true},
    {.keyword = "SHOW"},
    {.keyword = "SUMMARIZE"},
    {.keyword = "SYMMETRIC"},
    {.keyword = "TABLESAMPLE",
     .follows = Follows::kSample,
     .construct = "TABLESAMPLE is not supported"},
    {.keyword = "TO"},
    {.keyword = "TRAILING"},
    {.keyword = "UNIQUE"},
    {.keyword = "UNPACK"},
    {.keyword = "UNPIVOT",
     .follows = Follows::kUnpivot,
     .construct = "UNPIVOT is not supported",
     .after_on = true},
    {.keyword = "VARIADIC"},
    {.keyword = "VERBOSE"},
});

// Reserved words that DuckDB accepts as table aliases, with or without AS (checked below), and as
// table names and qualifiers. antb1 takes them as table aliases; as qualifiers they are
// unsupported (ReservedQualifier), as table names an error (divergence D21). ToSql prints every
// alias quoted, so the canonical form never writes them bare.
constexpr auto kAliasKeywords =
    std::to_array<std::string_view>({"BETWEEN", "EXISTS", "INTERVAL", "OVER"});

// The words after NATURAL or ASOF that start a join of DuckDB's (NATURAL SEMI JOIN, ASOF LEFT JOIN;
// IncompleteJoinKind checks the rest).
constexpr auto kJoinKinds =
    std::to_array<std::string_view>({"ANTI", "FULL", "INNER", "JOIN", "LEFT", "RIGHT", "SEMI"});

// The reserved words that start a join after a FROM item (ParseJoinKeywords).
constexpr auto kJoinStarts =
    std::to_array<std::string_view>({"CROSS", "FULL", "INNER", "JOIN", "LEFT", "NATURAL", "RIGHT"});

// The reserved words that DuckDB 2.0 also takes as function names (sorted; checked below): where
// a FROM item starts, one before '(' calls a table function (FROM t, left(1)).
constexpr auto kFunctionKeywords =
    std::to_array<std::string_view>({"BY", "CROSS", "FULL", "ILIKE", "INNER", "IS", "JOIN", "LEFT",
                                     "LIKE", "NATURAL", "OUTER", "OVER", "RIGHT", "SIMILAR"});

// The first words of a query in parentheses in FROM (a derived table), as DuckDB parses them; a
// '(' starts one too, and so does what StartsOtherQuery tells.
constexpr auto kSubqueryStarts =
    std::to_array<std::string_view>({"DESCRIBE", "PIVOT", "PIVOT_LONGER", "PIVOT_WIDER", "SELECT",
                                     "SHOW", "SUMMARIZE", "UNPIVOT", "WITH"});

constexpr bool IsReservedWordOf(std::string_view word) {
  return std::ranges::binary_search(kReservedWords, word);
}
static_assert(kNotAnAlias.size() == 49, "DuckDB 1.5.5 refuses 49 such words as table aliases");
static_assert(std::ranges::is_sorted(kNotAnAlias, {}, &NotAnAlias::keyword));
static_assert(std::ranges::none_of(kNotAnAlias, IsReservedWordOf, &NotAnAlias::keyword),
              "a word that cannot be an alias is no reserved word");
static_assert(std::ranges::all_of(kAliasKeywords, IsReservedWordOf));

constexpr bool FitsKeywordLength(std::string_view word) { return word.size() <= kMaxKeywordLength; }
static_assert(std::ranges::all_of(kMultiWordTypes, FitsKeywordLength, &WordPair::first));
static_assert(std::ranges::all_of(kMultiWordTypes, FitsKeywordLength, &WordPair::second));
static_assert(std::ranges::all_of(kReservedWords, FitsKeywordLength));
static_assert(std::ranges::all_of(kOtherStatements, FitsKeywordLength));
static_assert(std::ranges::all_of(kNegatableOperators, FitsKeywordLength));
static_assert(std::ranges::all_of(kUnsupportedClauses, FitsKeywordLength, &Construct::keyword));
static_assert(std::ranges::all_of(kUnsupportedOperandKeywords, FitsKeywordLength,
                                  &Construct::keyword));
static_assert(std::ranges::all_of(kUnsupportedOperatorKeywords, FitsKeywordLength,
                                  &Construct::keyword));
static_assert(std::ranges::all_of(kUnsupportedTypedLiterals, FitsKeywordLength,
                                  &Construct::keyword));
static_assert(std::ranges::all_of(kStarModifiers, FitsKeywordLength, &Construct::keyword));
static_assert(std::ranges::all_of(kNotAnAlias, FitsKeywordLength, &NotAnAlias::keyword));
static_assert(std::ranges::all_of(kJoinKinds, FitsKeywordLength));
static_assert(std::ranges::all_of(kJoinStarts, IsReservedWordOf));
static_assert(std::ranges::is_sorted(kFunctionKeywords));
static_assert(std::ranges::all_of(kFunctionKeywords, IsReservedWordOf));
static_assert(std::ranges::all_of(kSubqueryStarts, FitsKeywordLength));

// The kUnsupported message of a typed literal (INT '1', main.integer '1') or a prefixed string.
constexpr std::string_view kTypedLiterals =
    "typed literals other than DATE '...', TIMESTAMP '...' and prefixed strings (E'...') are not "
    "supported";

// The kUnsupported message of a query in an expression's parentheses whose first block is a
// subquery (ParenthesizedFirstBlock, ADR 0036's X6).
constexpr std::string_view kParenthesizedQuery = "parenthesized queries are not supported";

constexpr std::size_t kMaxQuotedText = 32;

std::optional<std::string_view> Find(std::span<const Construct> table, std::string_view keyword) {
  const auto it = std::ranges::find(table, keyword, &Construct::keyword);
  if (it == table.end()) {
    return std::nullopt;
  }
  return it->message;
}

bool Contains(std::span<const std::string_view> words, std::string_view keyword) {
  return std::ranges::find(words, keyword) != words.end();
}

std::string AsciiUpper(std::string_view text) {
  std::string upper(text);
  for (char& c : upper) {
    if (c >= 'a' && c <= 'z') {
      c = static_cast<char>(c - 'a' + 'A');
    }
  }
  return upper;
}

// Upper-cased text of an unquoted identifier short enough to be a keyword; "" otherwise.
std::string KeywordOf(const Token& token) {
  if (token.kind != TokenKind::kIdentifier || token.text.size() > kMaxKeywordLength) {
    return {};
  }
  return AsciiUpper(token.text);
}

bool IsReservedKeyword(std::string_view keyword) {
  return !keyword.empty() && std::ranges::binary_search(kReservedWords, keyword);
}

// A token usable as a name: quoted identifier or non-reserved unquoted identifier.
bool IsName(const Token& token) {
  return token.kind == TokenKind::kQuotedIdentifier ||
         (token.kind == TokenKind::kIdentifier && !IsReservedKeyword(KeywordOf(token)));
}

// The entry of kNotAnAlias for an unquoted identifier, or nullptr.
const NotAnAlias* FindNotAnAlias(const Token& token) {
  const std::string keyword = KeywordOf(token);
  if (keyword.empty()) {
    return nullptr;
  }
  const auto* it = std::ranges::lower_bound(kNotAnAlias, keyword, {}, &NotAnAlias::keyword);
  return it != kNotAnAlias.end() && it->keyword == keyword ? it : nullptr;
}

// A token that can be a table alias: a name other than the words of kNotAnAlias, one of the
// reserved words of kAliasKeywords, and (`after_as`) a non-empty string literal.
bool IsTableAlias(const Token& token, bool after_as) {
  if (token.kind == TokenKind::kString) {
    return after_as && !token.text.empty();
  }
  if (FindNotAnAlias(token) != nullptr) {
    return false;
  }
  return IsName(token) || Contains(kAliasKeywords, KeywordOf(token));
}

// A token that starts a FROM item's relation (after ONLY): a name, a string or a word that
// DuckDB accepts as a table name (kAliasKeywords).
bool StartsRelation(const Token& token) {
  return token.kind == TokenKind::kString || IsName(token) ||
         Contains(kAliasKeywords, KeywordOf(token));
}

// A token that can name a table function before its '(': a name or a word of kFunctionKeywords.
bool IsFunctionName(const Token& token) {
  return IsName(token) || Contains(kFunctionKeywords, KeywordOf(token));
}

// A token that DuckDB accepts before the dot of a qualified name: a name or a word of
// kAliasKeywords.
bool IsQualifier(const Token& token) {
  return IsName(token) || Contains(kAliasKeywords, KeywordOf(token));
}

// True when DuckDB lexes `name` and `next` as one string constant: a bit, an escape or a hex
// string (B'1', E'x', X'1F', in any case), which antb1 lexes as a one-letter name and an adjacent
// string. After a dot such a pair is no name but a string, and DuckDB gives a syntax error.
bool IsStringPrefix(const Token& name, const Token& next) {
  const std::string letter = KeywordOf(name);
  return (letter == "B" || letter == "E" || letter == "X") && next.kind == TokenKind::kString &&
         next.span.offset == name.span.offset + name.span.length;
}

std::string Clip(std::string_view text) {
  if (text.size() <= kMaxQuotedText) {
    return std::string(text);
  }
  return std::string(text.substr(0, kMaxQuotedText)) + "...";
}

// Human-readable token description for error messages; never echoes quoted text (it may hold any
// bytes), only identifiers, numbers and operators, which are ASCII by construction.
std::string Describe(const Token& token) {
  switch (token.kind) {
    case TokenKind::kIdentifier: {
      const std::string keyword = KeywordOf(token);
      if (IsReservedKeyword(keyword)) {
        return "keyword " + keyword;
      }
      return "identifier " + Clip(token.text);
    }
    case TokenKind::kInteger:
    case TokenKind::kDecimal:
      return std::string(ToString(token.kind)) + " " + Clip(token.text);
    case TokenKind::kOperator:
      return "operator '" + Clip(token.text) + "'";
    default:
      return std::string(ToString(token.kind));
  }
}

std::optional<AggKind> AggregateOf(const Token& token) {
  const std::string keyword = KeywordOf(token);
  if (keyword == "COUNT") {
    return AggKind::kCount;
  }
  if (keyword == "SUM") {
    return AggKind::kSum;
  }
  if (keyword == "AVG") {
    return AggKind::kAvg;
  }
  if (keyword == "MIN") {
    return AggKind::kMin;
  }
  if (keyword == "MAX") {
    return AggKind::kMax;
  }
  // The variance family (ADR 0037's AG2).
  for (const AggKind kind : {AggKind::kStddevSamp, AggKind::kStddev, AggKind::kStddevPop,
                             AggKind::kVarSamp, AggKind::kVariance, AggKind::kVarPop}) {
    if (keyword == ToString(kind)) {
      return kind;
    }
  }
  return std::nullopt;
}

Literal::Kind LiteralKindOf(TokenKind kind) {
  switch (kind) {
    case TokenKind::kInteger:
      return Literal::Kind::kInteger;
    case TokenKind::kDecimal:
      return Literal::Kind::kDecimal;
    default:
      return Literal::Kind::kString;
  }
}

// Whether the token is one of the six comparison operators.
bool IsComparison(const Token& token) {
  switch (token.kind) {
    case TokenKind::kEqual:
    case TokenKind::kNotEqual:
    case TokenKind::kLess:
    case TokenKind::kLessEqual:
    case TokenKind::kGreater:
    case TokenKind::kGreaterEqual:
      return true;
    default:
      return false;
  }
}

// The binary operator of an operator token (the parser only calls it for one).
BinaryOp BinaryOpOf(const Token& token) {
  switch (token.kind) {
    case TokenKind::kPlus:
      return BinaryOp::kAdd;
    case TokenKind::kMinus:
      return BinaryOp::kSubtract;
    case TokenKind::kStar:
      return BinaryOp::kMultiply;
    case TokenKind::kSlash:
      return BinaryOp::kDivide;
    case TokenKind::kPercent:
      return BinaryOp::kModulo;
    case TokenKind::kOperator:
      return BinaryOp::kIntegerDivide;  // "//"
    case TokenKind::kEqual:
      return BinaryOp::kEq;
    case TokenKind::kNotEqual:
      return BinaryOp::kNe;
    case TokenKind::kLess:
      return BinaryOp::kLt;
    case TokenKind::kLessEqual:
      return BinaryOp::kLe;
    case TokenKind::kGreater:
      return BinaryOp::kGt;
    case TokenKind::kGreaterEqual:
      return BinaryOp::kGe;
    default:
      return token.IsKeyword("AND") ? BinaryOp::kAnd : BinaryOp::kOr;
  }
}

SourceSpan Cover(SourceSpan first, SourceSpan last) {
  return SourceSpan{.offset = first.offset, .length = last.offset + last.length - first.offset};
}

ParseError SyntaxError(SourceSpan span, std::string message) {
  return ParseError{.kind = ParseError::Kind::kSyntax, .message = std::move(message), .span = span};
}

ParseError UnsupportedError(SourceSpan span, std::string_view construct) {
  std::string message(construct);
  message += kUnsupportedHint;
  return ParseError{
      .kind = ParseError::Kind::kUnsupported, .message = std::move(message), .span = span};
}

std::unexpected<ParseError> Syntax(SourceSpan span, std::string message) {
  return std::unexpected(SyntaxError(span, std::move(message)));
}

std::unexpected<ParseError> Unsupported(SourceSpan span, std::string_view construct) {
  return std::unexpected(UnsupportedError(span, construct));
}

// A word of kAliasKeywords before a dot, which DuckDB takes for a qualifier: of a column (over.a),
// a table (FROM t, over.x) or a table function (FROM over.f(1)).
std::unexpected<ParseError> ReservedQualifier(SourceSpan span, std::string_view keyword) {
  return Unsupported(span, "the reserved word " + std::string(keyword) +
                               " as a qualifier is not supported; write it as a quoted identifier");
}

// Keywords that start a clause after the select list, supported or not.
bool IsClauseKeyword(std::string_view keyword) {
  return keyword == "FROM" || keyword == "WHERE" || keyword == "GROUP" || keyword == "HAVING" ||
         keyword == "ORDER" || keyword == "LIMIT" || keyword == "OFFSET" || keyword == "INTO" ||
         keyword == "UNION" || keyword == "INTERSECT" || keyword == "EXCEPT" ||
         Find(kUnsupportedClauses, keyword).has_value();
}

std::string_view Expectation(Context context) {
  return context == Context::kSelect ? "an expression or '*'" : "an expression";
}

// The error for `token` where a query's SELECT should be: at the start of the statement
// (`statement_start`), after a WITH list or after the '(' of a nested query.
ParseError NotAQuery(const Token& token, bool statement_start) {
  const std::string keyword = KeywordOf(token);
  if (keyword == "FROM") {
    return UnsupportedError(token.span, "FROM-first queries are not supported");
  }
  if (Contains(kOtherStatements, keyword)) {
    return UnsupportedError(token.span,
                            keyword + " is not supported; only SELECT queries are supported");
  }
  if (token.kind == TokenKind::kEnd && statement_start) {
    return SyntaxError(token.span, "empty query; expected SELECT");
  }
  return SyntaxError(token.span, "expected SELECT, found " + Describe(token));
}

// Where a block ends: at the end of the statement, or at the ')' of a nested query.
enum class BlockEnd : std::uint8_t { kStatement, kParenthesis };

class Parser {
 public:
  explicit Parser(std::string_view text) : lexer_(text) {}

  Expected<SelectStatement> Run() {
    auto result = ParseStatement();
    if (lex_error_.has_value()) {
      return std::unexpected(std::move(*lex_error_));
    }
    return result;
  }

 private:
  // The state of the block being parsed, for the time a nested block is parsed: where the block
  // ends, and the expression state, which a block starts without (no unary minus's operand).
  class BlockScope {
   public:
    BlockScope(Parser& parser, BlockEnd end)
        : parser_(parser),
          end_(std::exchange(parser.block_end_, end)),
          minus_operand_(std::exchange(parser.minus_operand_, false)) {}
    BlockScope(const BlockScope&) = delete;
    BlockScope& operator=(const BlockScope&) = delete;
    BlockScope(BlockScope&&) = delete;
    BlockScope& operator=(BlockScope&&) = delete;
    ~BlockScope() {
      parser_.block_end_ = end_;
      parser_.minus_operand_ = minus_operand_;
    }

   private:
    Parser& parser_;
    BlockEnd end_;
    bool minus_operand_;
  };

  Expected<SelectStatement> ParseStatement() {
    SelectStatement stmt;
    if (auto status = ParseQuery(stmt, BlockEnd::kStatement); !status) {
      return std::unexpected(std::move(status.error()));
    }
    return stmt;
  }

  // query := [WITH cte (',' cte)*] compound [ORDER BY ...] [LIMIT/OFFSET], ending at `end`, where
  // compound := primary ((UNION | INTERSECT | EXCEPT) [ALL | DISTINCT] primary)* and primary :=
  // block | '(' query ')' (ADR 0039). ORDER BY, LIMIT and OFFSET after a compound's last branch are
  // the compound's (ADR 0036), so the tail is parsed after every branch. A query that is one
  // parenthesized query is that query (`((q))` is q). A `branch` is a parenthesized primary, whose
  // NULL items its compound decides on (RejectNullItem). Its span starts at the WITH.
  Status ParseQuery(SelectStatement& stmt, BlockEnd end, bool branch = false) {
    if (Peek().IsKeyword("WITH")) {
      if (auto status = ParseWith(stmt); !status) {
        return status;
      }
    }
    const BlockScope scope(*this, end);
    const bool parenthesized = Peek().kind == TokenKind::kLeftParen;
    if (!parenthesized && !Peek().IsKeyword("SELECT")) {
      return std::unexpected(NotAQuery(Peek(), end == BlockEnd::kStatement && stmt.with.empty()));
    }
    const std::size_t begin = Peek().span.offset;
    // The first primary's own deepest level, apart from the WITH list's: a compound lifts it.
    const std::size_t outer_peak = peak_;
    peak_ = depth_;
    // A parenthesized query alone that brings a tail of its own: no tail may follow it (below).
    bool own_tail = false;
    // The last primary was written in parentheses: no block clause can follow it.
    bool closed = parenthesized;
    if (parenthesized) {
      auto inner = ParseNestedQuery(/*branch=*/true);
      if (!inner) {
        return std::unexpected(std::move(inner.error()));
      }
      if (IsSetOperator(Peek())) {
        if (auto status = ParseCompound(stmt, std::move(inner->query), closed); !status) {
          return status;
        }
      } else if (auto status = Unwrap(stmt, *inner->query); !status) {
        return status;
      } else {
        own_tail = !stmt.order_by.empty() || stmt.limit.has_value() || stmt.offset.has_value();
      }
    } else {
      if (auto status = ParseBlockCore(stmt); !status) {
        return status;
      }
      if (IsSetOperator(Peek())) {
        if (auto status = ParseCompound(stmt, Box<SelectStatement>(TakeBlock(stmt)), closed);
            !status) {
          return status;
        }
      }
    }
    peak_ = std::max(outer_peak, peak_);
    if (own_tail && IsTailKeyword(Peek())) {
      return SecondTail(stmt);
    }
    if (auto status = ParseTail(stmt); !status) {
      return status;
    }
    if (!branch) {
      if (auto status = RejectNullItem(stmt); !status) {
        return status;
      }
    }
    stmt.span = SourceSpan{.offset = begin, .length = last_end_ - begin};
    if (!stmt.with.empty()) {
      stmt.span = Cover(stmt.with_span, stmt.span);
    }
    // The block whose clauses could still continue: none after a parenthesized primary.
    const SelectStatement* open = nullptr;
    if (!closed) {
      open = stmt.set_operation.empty() ? &stmt : &*stmt.set_operation.back().query;
    }
    return ParseBlockEnd(open, stmt, end);
  }

  static bool IsSetOperator(const Token& token) {
    return token.IsKeyword("UNION") || token.IsKeyword("INTERSECT") || token.IsKeyword("EXCEPT");
  }

  static bool IsTailKeyword(const Token& token) {
    return token.IsKeyword("ORDER") || token.IsKeyword("LIMIT") || token.IsKeyword("OFFSET");
  }

  // `stmt` (its WITH list, if any) becomes `inner`, a parenthesized query that stands alone. A WITH
  // list on both sides is DuckDB's parser error.
  static Status Unwrap(SelectStatement& stmt, SelectStatement& inner) {
    if (!stmt.with.empty() && !inner.with.empty()) {
      return Syntax(inner.with_span,
                    "unexpected WITH: a parenthesized query after a WITH list cannot have a WITH "
                    "list of its own");
    }
    std::vector<CommonTableExpr> with = std::move(stmt.with);
    const SourceSpan with_span = stmt.with_span;
    stmt = std::move(inner);
    if (!with.empty()) {
      stmt.with = std::move(with);
      stmt.with_span = with_span;
    }
    return {};
  }

  // ORDER BY, LIMIT or OFFSET after a parenthesized query that has a tail of its own: one clause
  // twice is DuckDB's parser error; another would need a compound of one branch, which ADR 0039
  // leaves to X5.
  Status SecondTail(const SelectStatement& stmt) {
    const Token& token = Peek();
    const bool repeated = (token.IsKeyword("ORDER") && !stmt.order_by.empty()) ||
                          (token.IsKeyword("LIMIT") && stmt.limit.has_value()) ||
                          (token.IsKeyword("OFFSET") && stmt.offset.has_value());
    if (repeated) {
      return Syntax(token.span, "unexpected " + Describe(token) +
                                    ": the parenthesized query before it has one already");
    }
    return Unsupported(token.span,
                       "ORDER BY, LIMIT or OFFSET after a parenthesized query with its own is not "
                       "supported");
  }

  // A NULL item (ParseSelectItem) of a query that is no compound: DuckDB's NULL type, which no
  // result column holds in antb1 (ADR 0037's NL3); a compound's branch types it by the others.
  static Status RejectNullItem(const SelectStatement& stmt) {
    if (!stmt.set_operation.empty()) {
      return {};
    }
    for (const SelectItem& item : stmt.items) {
      const SelectExpr* expr = item.expr();
      const auto* lit = expr != nullptr ? std::get_if<Literal>(expr) : nullptr;
      if (lit != nullptr && lit->kind == Literal::Kind::kNull) {
        return Unsupported(lit->span, "NULL literals are not supported");
      }
    }
    return {};
  }

  // (operator primary)+, positioned at the operator after the first primary, `first`, which becomes
  // the compound's first branch. Each branch of a compound is one level below the query, so the
  // first one moves down a level once it is known to be a branch -- the depth error at the first
  // operator when that is too deep -- and each later one is parsed a level down (a parenthesized
  // one by ParseNestedQuery, whose '(' is that level).
  // `closed` ends up telling whether the last branch was written in parentheses. The list is flat,
  // but its tree (SetOperationTree) is not: an operator or quantifier other than the one before it
  // can start a new run whose first operand is everything so far, one level down, so it lifts what
  // was parsed. A compound that alternates UNION and UNION ALL thus counts its alternations
  // against kMaxDepth, and the code that walks its tree (binding, destroying) stays shallow. An
  // INTERSECT binds tighter, so a run of it after a UNION or EXCEPT is that run's right operand,
  // one level deeper: its branches after the first are parsed a further level down (the first was
  // lifted with the rest at the operator that started the run).
  Status ParseCompound(SelectStatement& stmt, Box<SelectStatement> first, bool& closed) {
    static_assert(kSetBranchFields == 4, "revisit this walk");
    const std::size_t depth = depth_;
    const std::size_t first_peak = peak_;
    stmt.set_operation.push_back(SetBranch{.query = std::move(first)});
    bool after_outer = false;  // a UNION or EXCEPT came before: an INTERSECT run nests under it
    while (IsSetOperator(Peek())) {
      auto op = ParseSetOperator();
      if (!op) {
        return std::unexpected(std::move(op.error()));
      }
      if (stmt.set_operation.size() == 1) {
        if (auto error = Lifted(first_peak, op->op_span); error.has_value()) {
          return std::unexpected(std::move(*error));
        }
      } else if (const SetBranch& last = stmt.set_operation.back();
                 last.op != op->op || last.all != op->all) {
        if (auto error = Lifted(peak_, op->op_span); error.has_value()) {
          return std::unexpected(std::move(*error));
        }
      }
      const bool nested_term = op->op == SetOp::kIntersect && after_outer;
      after_outer = after_outer || op->op != SetOp::kIntersect;
      if (Peek().kind == TokenKind::kLeftParen) {
        if (nested_term) {
          if (auto error = Deeper(); error.has_value()) {
            return std::unexpected(std::move(*error));
          }
        }
        auto inner = ParseNestedQuery(/*branch=*/true);
        depth_ = depth;
        if (!inner) {
          return std::unexpected(std::move(inner.error()));
        }
        stmt.set_operation.push_back(SetBranch{.query = std::move(inner->query),
                                               .op = op->op,
                                               .all = op->all,
                                               .op_span = op->op_span});
        closed = true;
      } else {
        // A level that always fits: the first branch's peak, at least this query's level, moved
        // down it above. So a later block's depth error is where that block passes the limit.
        ++depth_;
        peak_ = std::max(peak_, depth_);
        // An INTERSECT term's branch one level further down, which may not fit.
        if (nested_term) {
          if (auto error = Deeper(); error.has_value()) {
            return std::unexpected(std::move(*error));
          }
        }
        if (Peek().IsKeyword("WITH")) {
          return Syntax(Peek().span, "unexpected WITH after " + std::string(ToString(op->op)) +
                                         (op->all ? " ALL" : "") +
                                         "; a query with a WITH list of its own goes in "
                                         "parentheses");
        }
        if (!Peek().IsKeyword("SELECT")) {
          return std::unexpected(NotAQuery(Peek(), /*statement_start=*/false));
        }
        SelectStatement block;
        if (auto status = ParseBlockCore(block); !status) {
          return status;
        }
        depth_ = depth;
        stmt.set_operation.push_back(SetBranch{.query = Box<SelectStatement>(std::move(block)),
                                               .op = op->op,
                                               .all = op->all,
                                               .op_span = op->op_span});
        closed = false;
      }
    }
    return {};
  }

  // UNION, INTERSECT or EXCEPT and its ALL or DISTINCT, positioned at the operator. BY NAME after
  // UNION [ALL | DISTINCT] is unsupported (ADR 0036's X4); after INTERSECT or EXCEPT, and ALL with
  // DISTINCT, it is DuckDB's syntax error. An operator of a compound: SetBranch without its query.
  struct SetOperator {
    SetOp op;
    bool all;
    SourceSpan op_span;
  };

  Expected<SetOperator> ParseSetOperator() {
    const Token keyword = Take();
    SetOp op = SetOp::kExcept;
    if (keyword.IsKeyword("UNION")) {
      op = SetOp::kUnion;
    } else if (keyword.IsKeyword("INTERSECT")) {
      op = SetOp::kIntersect;
    }
    SetOperator branch{.op = op, .all = false, .op_span = keyword.span};
    if (Peek().IsKeyword("ALL") || Peek().IsKeyword("DISTINCT")) {
      branch.all = Peek().IsKeyword("ALL");
      branch.op_span = Cover(keyword.span, Take().span);
      if (Peek().IsKeyword("ALL") || Peek().IsKeyword("DISTINCT")) {
        return Syntax(Peek().span, "unexpected " + Describe(Peek()) + " after " +
                                       std::string(ToString(branch.op)) +
                                       (branch.all ? " ALL" : " DISTINCT"));
      }
    }
    if (Peek().IsKeyword("BY")) {
      if (branch.op == SetOp::kUnion) {
        return Unsupported(Peek().span, "UNION BY NAME is not supported");
      }
      return Syntax(Peek().span, "unexpected BY: only UNION takes BY NAME");
    }
    return branch;
  }

  // The block fields of `stmt` (SELECT through HAVING), moved into a statement of their own.
  static SelectStatement TakeBlock(SelectStatement& stmt) {
    static_assert(kSelectStatementFields == 21, "revisit this walk");
    SelectStatement block;
    block.distinct = std::exchange(stmt.distinct, false);
    block.distinct_span = std::exchange(stmt.distinct_span, {});
    block.items = std::exchange(stmt.items, {});
    block.from = std::exchange(stmt.from, {});
    block.where = std::exchange(stmt.where, {});
    block.group_by = std::exchange(stmt.group_by, {});
    block.grouping = std::exchange(stmt.grouping, {});
    block.group_by_span = std::exchange(stmt.group_by_span, {});
    block.having = std::exchange(stmt.having, {});
    block.having_span = std::exchange(stmt.having_span, {});
    block.windows = std::exchange(stmt.windows, {});
    block.span = std::exchange(stmt.span, {});
    return block;
  }

  // WITH cte (',' cte)*, positioned at WITH. RECURSIVE right after WITH is unsupported, unless it
  // names the first CTE (as in DuckDB: then AS, '(' or USING follows it).
  Status ParseWith(SelectStatement& stmt) {
    stmt.with_span = Take().span;
    if (Peek().IsKeyword("RECURSIVE")) {
      return Unsupported(Peek().span, "WITH RECURSIVE is not supported");
    }
    std::unordered_set<std::string> names;  // ASCII upper-cased
    while (true) {
      auto cte = ParseCte(names);
      if (!cte) {
        return std::unexpected(std::move(cte.error()));
      }
      stmt.with.push_back(*std::move(cte));
      if (Peek().kind != TokenKind::kComma) {
        return {};
      }
      Take();
      if (Peek().IsKeyword("SELECT")) {
        return {};  // DuckDB 2.0 permits a trailing comma in a WITH list.
      }
    }
  }

  // name [columns] AS '(' query ')', positioned at the name. The name follows the rules of an
  // implicit table alias; DuckDB also takes a string there, which is unsupported. A name that
  // repeats one of the list's earlier `names` (ASCII case-insensitively, as in DuckDB, also a
  // plain string's; an escape or a dollar-quoted string is unsupported first) is a syntax error
  // at the name, before the query is parsed.
  Expected<CommonTableExpr> ParseCte(std::unordered_set<std::string>& names) {
    constexpr std::string_view kStringName =
        "string literals as CTE names are not supported; write the name as a quoted identifier";
    const Token& token = Peek();
    if (PrefixedStringAt() != PrefixedString::kNone) {
      return Unsupported(token.span, kStringName);
    }
    const bool is_string = token.kind == TokenKind::kString;
    if (!is_string && !IsTableAlias(token, /*after_as=*/false)) {
      if (const NotAnAlias* word = FindNotAnAlias(token)) {
        return Syntax(token.span, "a CTE name cannot be the keyword " + std::string(word->keyword) +
                                      "; write it as a quoted identifier");
      }
      return Syntax(token.span, "expected a CTE name, found " + Describe(token));
    }
    if (!names.insert(AsciiUpper(token.text)).second) {
      return Syntax(token.span,
                    "duplicate CTE name in the WITH list (names match case-insensitively)");
    }
    if (is_string) {
      return Unsupported(token.span, kStringName);
    }
    Token name = Take();
    std::vector<std::string> columns;
    SourceSpan columns_span;
    if (Peek().kind == TokenKind::kLeftParen) {
      if (auto status = ParseColumnAliases(columns, columns_span); !status) {
        return std::unexpected(std::move(status.error()));
      }
    }
    if (Peek().IsKeyword("USING") && PeekAt(1).IsKeyword("KEY")) {
      return Unsupported(Cover(Peek().span, PeekAt(1).span), "USING KEY is not supported");
    }
    if (!Peek().IsKeyword("AS")) {
      return Syntax(Peek().span, "expected AS in the WITH list, found " + Describe(Peek()));
    }
    Take();
    if (Peek().IsKeyword("MATERIALIZED")) {
      return Unsupported(Peek().span, "MATERIALIZED is not supported");
    }
    if (Peek().IsKeyword("NOT") && PeekAt(1).IsKeyword("MATERIALIZED")) {
      return Unsupported(Cover(Peek().span, PeekAt(1).span), "NOT MATERIALIZED is not supported");
    }
    if (Peek().kind != TokenKind::kLeftParen) {
      return Syntax(Peek().span, "expected ( after AS in the WITH list, found " + Describe(Peek()));
    }
    // A CTE's query is no subquery expression's, whatever encloses its WITH (decision 23).
    const bool outer = AggregateMayBeOuter();
    outer_aggregates_outside_ += outer ? 1 : 0;
    std::vector<Context> enclosing = std::exchange(subquery_contexts_, {});
    auto query = ParseNestedQuery();
    subquery_contexts_ = std::move(enclosing);
    outer_aggregates_outside_ -= outer ? 1 : 0;
    if (!query) {
      return std::unexpected(std::move(query.error()));
    }
    return CommonTableExpr{.name = std::move(name.text),
                           .columns = std::move(columns),
                           .query = std::move(query->query),
                           .name_span = name.span,
                           .columns_span = columns_span,
                           .span = Cover(name.span, query->span)};
  }

  // '(' name (',' name)* ')', positioned at the '(': the column alias list of a CTE or of a
  // derived table. Each name follows the rules of an implicit table alias; DuckDB also takes a
  // string there, and a trailing comma, which are unsupported.
  Status ParseColumnAliases(std::vector<std::string>& columns, SourceSpan& span) {
    const SourceSpan open = Take().span;
    while (true) {
      const Token& token = Peek();
      if (token.kind == TokenKind::kString || PrefixedStringAt() != PrefixedString::kNone) {
        return Unsupported(token.span,
                           "string literals as column aliases are not supported; write the alias "
                           "as a quoted identifier");
      }
      if (!IsTableAlias(token, /*after_as=*/false)) {
        if (const NotAnAlias* word = FindNotAnAlias(token)) {
          return Syntax(token.span, "a column alias cannot be the keyword " +
                                        std::string(word->keyword) +
                                        "; write it as a quoted identifier");
        }
        return Syntax(token.span,
                      "expected a column name in the column alias list, found " + Describe(token));
      }
      columns.push_back(Take().text);
      const Token& next = Peek();
      if (next.kind == TokenKind::kRightParen) {
        span = Cover(open, Take().span);
        return {};
      }
      if (next.kind != TokenKind::kComma) {
        return Syntax(next.span,
                      "expected , or ) in the column alias list, found " + Describe(next));
      }
      const SourceSpan comma = Take().span;
      if (Peek().kind == TokenKind::kRightParen) {
        return Unsupported(comma, "a trailing comma in a column alias list is not supported");
      }
    }
  }

  // '(' query ')', positioned at the '(': the query of a derived table or of a CTE, one level below
  // the current one (the depth error at the '('). The statement is built on the heap, so a level
  // of nesting keeps none on the stack.
  Expected<DerivedTable> ParseNestedQuery(bool branch = false) {
    const std::size_t depth = depth_;
    const std::size_t outer_peak = peak_;
    if (auto error = Deeper(); error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    peak_ = depth_;
    const SourceSpan open = Take().span;
    DerivedTable out{.query = Box<SelectStatement>(SelectStatement{}), .span = {}};
    auto status = ParseQuery(*out.query, BlockEnd::kParenthesis, branch);
    depth_ = depth;
    peak_ = std::max(outer_peak, peak_);
    if (!status) {
      return std::unexpected(std::move(status.error()));
    }
    out.span = Cover(open, Take().span);  // the ')' that ParseBlockEnd found
    return out;
  }

  // block := SELECT ... [HAVING ...], positioned at SELECT. Its span covers them.
  Status ParseBlockCore(SelectStatement& stmt) {
    const std::size_t begin = Take().span.offset;
    if (auto status = ParseSelectList(stmt); !status) {
      return status;
    }
    static_assert(kSelectItemKinds == 2, "revisit this walk");
    const bool has_star =
        std::ranges::any_of(stmt.items, [](const SelectItem& item) { return item.star(); });
    if (auto status = ExpectFrom(has_star); !status) {
      return status;
    }
    if (auto status = ParseFromList(stmt); !status) {
      return status;
    }
    if (Peek().IsKeyword("WHERE")) {
      Take();
      if (auto status = ParseConjuncts(Context::kWhere, stmt.where); !status) {
        return status;
      }
    }
    if (Peek().IsKeyword("GROUP")) {
      if (auto status = ParseGroupBy(stmt); !status) {
        return status;
      }
    }
    if (Peek().IsKeyword("HAVING")) {
      const std::size_t having_begin = Take().span.offset;
      if (auto status = ParseConjuncts(Context::kHaving, stmt.having); !status) {
        return status;
      }
      stmt.having_span = SourceSpan{.offset = having_begin, .length = last_end_ - having_begin};
    }
    if (Peek().IsKeyword("WINDOW")) {
      Take();
      while (true) {
        if (!IsName(Peek())) {
          return Syntax(Peek().span, "expected a window name");
        }
        const Token name = Take();
        if (auto status = WindowKeyword("AS"); !status) {
          return status;
        }
        if (Peek().kind != TokenKind::kLeftParen) {
          return Syntax(Peek().span, "expected '(' in window definition");
        }
        auto spec = ParseWindowSpec();
        if (!spec) {
          return std::unexpected(std::move(spec.error()));
        }
        stmt.windows.push_back(NamedWindow{
            .name = name.text,
            .quoted = name.kind == TokenKind::kQuotedIdentifier,
            .specification = std::move(*spec),
            .name_span = name.span,
            .span =
                SourceSpan{.offset = name.span.offset, .length = last_end_ - name.span.offset}});
        if (Peek().kind != TokenKind::kComma) {
          break;
        }
        Take();
      }
    }
    stmt.span = SourceSpan{.offset = begin, .length = last_end_ - begin};
    return {};
  }

  // [ORDER BY ...] [LIMIT n] [OFFSET m] after a query's last block: the query's own.
  Status ParseTail(SelectStatement& stmt) {
    if (Peek().IsKeyword("ORDER")) {
      if (auto status = ParseOrderBy(stmt); !status) {
        return status;
      }
    }
    // LIMIT and OFFSET, each at most once, in either order (as in DuckDB).
    while (true) {
      const bool limit = !stmt.limit.has_value() && Peek().IsKeyword("LIMIT");
      const bool offset = !stmt.offset.has_value() && Peek().IsKeyword("OFFSET");
      if (!limit && !offset) {
        break;
      }
      const std::size_t clause_begin = Take().span.offset;
      auto value = ParseLimit(limit ? "LIMIT" : "OFFSET");
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      const SourceSpan span{.offset = clause_begin, .length = last_end_ - clause_begin};
      if (limit) {
        stmt.limit = *value;
        stmt.limit_span = span;
      } else {
        stmt.offset = *value;
        stmt.offset_span = span;
      }
    }
    return {};
  }

  Status ParseSelectList(SelectStatement& stmt) {
    if (Peek().IsKeyword("DISTINCT")) {
      // SELECT DISTINCT (ADR 0037's AG3); DuckDB's DISTINCT ON (...) is another feature.
      stmt.distinct = true;
      stmt.distinct_span = Take().span;
      if (Peek().IsKeyword("ON") && PeekAt(1).kind == TokenKind::kLeftParen) {
        return Unsupported(Cover(stmt.distinct_span, Peek().span), "DISTINCT ON is not supported");
      }
    }
    const Token& first = Peek();
    if (first.IsKeyword("ALL")) {
      return Unsupported(first.span, "SELECT ALL is not supported");
    }
    while (true) {
      auto item = ParseSelectItem();
      if (!item) {
        return std::unexpected(std::move(item.error()));
      }
      stmt.items.push_back(std::move(*item));
      if (Peek().kind != TokenKind::kComma) {
        return {};
      }
      const SourceSpan comma = Take().span;
      if (EndsList(Peek())) {
        return Unsupported(comma, "a trailing comma in the select list is not supported");
      }
    }
  }

  Expected<SelectItem> ParseSelectItem() {
    if (StartsStar()) {
      return ParseStar();
    }
    // NULL as a whole item, `NULL` or `NULL AS name`: the NULL item of a UNION ALL branch (ADR
    // 0037's NL3). A query that is no compound refuses it once parsed (RejectNullItem).
    if (Peek().IsKeyword("NULL") &&
        (PeekAt(1).kind == TokenKind::kComma || PeekAt(1).IsKeyword("AS") || EndsList(PeekAt(1)))) {
      const SourceSpan span = Take().span;
      Expected<Expr> null = Expr(Literal{.kind = Literal::Kind::kNull, .span = span});
      return FinishSelectItem(std::move(null));
    }
    return FinishSelectItem(ParseExpr(Context::kSelect));
  }

  // A select item's expression, and its alias.
  Expected<SelectItem> FinishSelectItem(Expected<Expr> expr) {
    if (!expr) {
      return std::unexpected(std::move(expr.error()));
    }
    const SourceSpan expr_span = expr->span();
    SelectItem item{.value = std::move(*expr), .alias = {}, .span = expr_span};
    const Token& next = Peek();
    if (next.IsKeyword("AS")) {
      Take();
      const Token& name = Peek();
      if (!IsName(name)) {
        // PostgreSQL and DuckDB accept any keyword after AS, and DuckDB also a string literal.
        if (name.kind == TokenKind::kIdentifier) {
          return Unsupported(name.span, "an alias cannot be the reserved word " + KeywordOf(name) +
                                            "; write it as a quoted identifier");
        }
        if (name.kind == TokenKind::kString) {
          return Unsupported(name.span,
                             "string literal aliases are not supported; write the alias as a "
                             "quoted identifier (\"...\")");
        }
        return Syntax(name.span, "expected an alias after AS, found " + Describe(name));
      }
    } else if (!IsName(next)) {
      return item;
    }
    Token alias = Take();
    item.alias = std::move(alias.text);
    item.span = Cover(item.span, alias.span);
    return item;
  }

  // Whether the select item at the current token is a star: `*`, or a qualifier, '.' and `*`. The
  // qualifier is a word that ParseIdentifierPrimary takes for a column's qualifier, so a keyword
  // before `.*` is refused or rejected there exactly as before `.x` (DuckDB parses `kw.*` wherever
  // it parses `kw.x`).
  bool StartsStar() {
    const Token& first = Peek();
    if (first.kind == TokenKind::kStar) {
      return true;
    }
    if (!IsName(first) || Contains(kAliasKeywords, KeywordOf(first))) {
      return false;
    }
    return PeekAt(1).kind == TokenKind::kDot && PeekAt(2).kind == TokenKind::kStar;
  }

  // A star select item (StartsStar), which the binder expands. DuckDB's modifiers and an alias
  // after it are unsupported; anything else after it is left to ExpectFrom, a syntax error, as
  // DuckDB rejects a star as an operand (`* + 1`, `t.* = 1`, `* ISNULL`).
  Expected<SelectItem> ParseStar() {
    SelectStar star;
    if (Peek().kind != TokenKind::kStar) {
      Token qualifier = Take();  // by value: Take() invalidates what Peek() returned
      Take();                    // '.'
      star.qualifier = std::move(qualifier.text);
      star.qualifier_quoted = qualifier.kind == TokenKind::kQuotedIdentifier;
      star.span = qualifier.span;
    }
    const SourceSpan asterisk = Take().span;
    star.span = star.qualifier.empty() ? asterisk : Cover(star.span, asterisk);
    if (auto status = RejectStarModifier(); !status) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = RejectStarAlias(); !status) {
      return std::unexpected(std::move(status.error()));
    }
    const SourceSpan span = star.span;
    return SelectItem{.value = std::move(star), .alias = {}, .span = span};
  }

  // DuckDB's modifiers after a star (kStarModifiers): unsupported. A pattern -- LIKE, ILIKE, GLOB
  // or SIMILAR TO, and LIKE, ILIKE or SIMILAR TO after NOT -- is one only before a constant, which
  // DuckDB requires ("Pattern applied to a star expression must be a constant"): a string of any
  // kind, or one in parentheses, whose insides are not looked at. Anything else is the syntax
  // error ExpectFrom gives at the modifier's first word, as `* NOT IN (1)` and `* LIKE b` are
  // errors in DuckDB too.
  Status RejectStarModifier() {
    const Token& first = Peek();
    const std::string word = KeywordOf(first);
    const auto construct = Find(kStarModifiers, word);
    if (!construct.has_value()) {
      return {};
    }
    const SourceSpan span = first.span;
    if (word == "EXCLUDE" || word == "REPLACE" || word == "RENAME") {
      return Unsupported(span, *construct);
    }
    std::string op = word;  // the pattern's operator, and its tokens
    std::size_t words = 1;
    if (word == "NOT") {
      op = KeywordOf(PeekAt(1));
      if (op != "LIKE" && op != "ILIKE" && op != "SIMILAR") {
        return {};
      }
      words = 2;
    }
    if (op == "SIMILAR") {
      if (!PeekAt(words).IsKeyword("TO")) {
        return {};
      }
      ++words;
    }
    // The pattern lies past the lookahead after the longest operator, so the operator's words but
    // its last are taken: after a star's operator only an error can follow anyway.
    const std::string found = Describe(first);
    for (std::size_t i = 1; i < words; ++i) {
      Take();
    }
    if (PeekAt(1).kind == TokenKind::kString || PeekAt(1).kind == TokenKind::kLeftParen ||
        PrefixedStringAt(1) != PrefixedString::kNone || IsStringPrefix(PeekAt(1), PeekAt(2))) {
      return Unsupported(span, "SELECT * " + std::string(word == "NOT" ? "NOT " : "") + op +
                                   (op == "SIMILAR" ? " TO" : "") + " is not supported");
    }
    if (words > 1) {
      return Syntax(span, "expected ',' or FROM, found " + found);
    }
    return {};
  }

  // An alias after a star (`* AS x`, `* x`, `t.* AS ''`), which DuckDB gives every column the star
  // expands to: unsupported -- but only a complete one, before ',' or FROM, so that a missing comma
  // (`t.* u.*`) or a stray word (`* a b`) stays the syntax error DuckDB gives. After AS an alias is
  // a name, any keyword or any string (an escape or a dollar-quoted one too); without AS, a name
  // but ISNULL, NOTNULL and AT, which are operators in DuckDB, and a letter before a string (E'x'),
  // which makes one string.
  Status RejectStarAlias() {
    if (Peek().IsKeyword("AS")) {
      const Token as = Take();  // after a star's AS only an alias or an error can follow
      if (PrefixedStringAt() != PrefixedString::kNone) {
        // An escape or a dollar-quoted string spans tokens of its own, past the lookahead: an alias
        // whatever follows it, as a FROM item's is.
        return Unsupported(Cover(as.span, PeekAt(1).span), "an alias after '*' is not supported");
      }
      std::size_t tokens = 0;  // the alias's
      if (const Token& alias = Peek(); alias.kind == TokenKind::kIdentifier ||
                                       alias.kind == TokenKind::kQuotedIdentifier ||
                                       alias.kind == TokenKind::kString) {
        tokens = 1;
      }
      const Token& after = PeekAt(tokens);
      if (tokens == 0 || (after.kind != TokenKind::kComma && !after.IsKeyword("FROM"))) {
        return Syntax(as.span, "expected ',' or FROM, found " + Describe(as));
      }
      return Unsupported(Cover(as.span, PeekAt(tokens - 1).span),
                         "an alias after '*' is not supported");
    }
    const Token& word = Peek();
    const std::string keyword = KeywordOf(word);
    if (!IsName(word) || keyword == "ISNULL" || keyword == "NOTNULL" || keyword == "AT" ||
        PrefixedStringAt() != PrefixedString::kNone || IsStringPrefix(word, PeekAt(1))) {
      return {};
    }
    const Token& after = PeekAt(1);
    if (after.kind != TokenKind::kComma && !after.IsKeyword("FROM")) {
      return {};
    }
    return Unsupported(Peek().span, "an alias after '*' is not supported");
  }

  // Tokens that may follow a complete list (select list, FROM list, GROUP BY, ORDER BY); a comma
  // before one of them is a trailing comma. In a nested query its ')' is one too.
  bool EndsList(const Token& token) const {
    return token.kind == TokenKind::kEnd || token.kind == TokenKind::kSemicolon ||
           IsClauseKeyword(KeywordOf(token)) ||
           (block_end_ == BlockEnd::kParenthesis && token.kind == TokenKind::kRightParen);
  }

  // ---- expressions: precedence climbing ----

  // Binding power of the operator at the next token (0: none): OR 1, AND 2, (NOT 3,) comparisons,
  // LIKE and IN 4, + - 5, * / // % 6.
  int InfixPrecedence() {
    const Token& token = Peek();
    switch (token.kind) {
      case TokenKind::kEqual:
      case TokenKind::kNotEqual:
      case TokenKind::kLess:
      case TokenKind::kLessEqual:
      case TokenKind::kGreater:
      case TokenKind::kGreaterEqual:
        return kComparisonPrecedence;
      case TokenKind::kPlus:
      case TokenKind::kMinus:
        return kAdditivePrecedence;
      case TokenKind::kStar:
      case TokenKind::kSlash:
      case TokenKind::kPercent:
        return kMultiplicativePrecedence;
      case TokenKind::kOperator:
        return token.text == "//" ? kMultiplicativePrecedence : 0;
      case TokenKind::kIdentifier:
        break;
      default:
        return 0;
    }
    const std::string keyword = KeywordOf(token);
    if (keyword == "OR") {
      return kOrPrecedence;
    }
    if (keyword == "AND") {
      return kAndPrecedence;
    }
    if (keyword == "LIKE" || keyword == "IN" || keyword == "BETWEEN" ||
        (keyword == "IS" && (StartsIsNull() || StartsDistinctFrom(0)))) {
      return kComparisonPrecedence;
    }
    if (keyword == "NOT") {
      const std::string after = KeywordOf(PeekAt(1));
      return after == "LIKE" || after == "IN" || after == "BETWEEN" ? kComparisonPrecedence : 0;
    }
    return 0;
  }

  // Every level of the tree (a nested expression, one more operator in a chain, or a nested query)
  // counts against kMaxDepth, so that the trees stay shallow enough for the recursive code that
  // walks them (copying, comparing, unparsing, binding, destroying).
  std::optional<ParseError> Deeper() {
    if (++depth_ > kMaxDepth) {
      return DepthError(Peek().span);
    }
    peak_ = std::max(peak_, depth_);
    return std::nullopt;
  }

  static ParseError DepthError(SourceSpan span) {
    return UnsupportedError(span, std::format("expressions deeper than {} levels (operators or "
                                              "parentheses) are not supported",
                                              kMaxDepth));
  }

  // One more level for everything parsed since `outer_peak` was saved (the canonical form of the
  // node at `span` wraps it), or the depth error at `span`; then the outer peak includes it.
  std::optional<ParseError> CanonicalLevel(std::size_t outer_peak, SourceSpan span) {
    if (++peak_ > kMaxDepth) {
      return DepthError(span);
    }
    peak_ = std::max(outer_peak, peak_);
    return std::nullopt;
  }

  // A new root over a subtree whose deepest level was `lower_peak`, next to what was parsed since
  // (whose peak is the current one): the subtree moves one level down. The depth error at `span`
  // when that is too deep.
  std::optional<ParseError> Lifted(std::size_t lower_peak, SourceSpan span) {
    if (lower_peak + 1 > kMaxDepth) {
      return DepthError(span);
    }
    peak_ = std::max(lower_peak + 1, peak_);
    return std::nullopt;
  }

  // An expression whose operators all bind at least as tightly as `min_precedence`, one level
  // below the current one; afterwards the peak includes its tree.
  Expected<Expr> ParseExpr(Context context, int min_precedence = kOrPrecedence) {
    const std::size_t depth = depth_;
    const std::size_t outer_peak = peak_;
    auto result = ParseExprAtDepth(context, min_precedence);
    depth_ = depth;
    peak_ = std::max(outer_peak, peak_);
    return result;
  }

  Expected<Expr> ParseExprAtDepth(Context context, int min_precedence) {
    if (auto error = Deeper(); error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    peak_ = depth_;  // the deepest level of this frame's tree so far
    auto lhs = ParsePrefix(context, min_precedence);
    if (!lhs) {
      return lhs;
    }
    return ParseInfixLoop(context, min_precedence, *std::move(lhs));
  }

  // The operators that follow `first`, the left operand already parsed at this frame's level, as
  // ParseExprAtDepth applies them after a prefix.
  Expected<Expr> ParseInfixLoop(Context context, int min_precedence, Expr first) {
    Expected<Expr> lhs = std::move(first);
    while (true) {
      if (auto error = UnsupportedOperator(); error.has_value()) {
        return std::unexpected(std::move(*error));
      }
      const int precedence = InfixPrecedence();
      if (precedence == 0 || precedence < min_precedence) {
        return lhs;
      }
      // The operator becomes the root at this level: the tree so far moves one level down, and
      // the right operand is parsed as its child (one level deeper).
      const SourceSpan op = Peek().span;
      const std::size_t lhs_peak = peak_;
      if (lhs_peak + 1 > kMaxDepth) {
        return std::unexpected(DepthError(op));  // before the right operand: the first error wins
      }
      peak_ = depth_;
      auto combined = ParseInfix(context, *std::move(lhs), precedence);
      if (!combined) {
        return combined;
      }
      if (auto error = Lifted(lhs_peak, op); error.has_value()) {
        return std::unexpected(std::move(*error));
      }
      lhs = std::move(combined);
      // Comparisons do not chain (a = b = c), as in PostgreSQL.
      if (precedence == kComparisonPrecedence && InfixPrecedence() == kComparisonPrecedence) {
        return Unsupported(Peek().span, "chained comparisons (a = b = c) are not supported");
      }
    }
  }

  // Whether the next tokens are IS NULL or IS NOT NULL.
  bool StartsIsNull() {
    return Peek().IsKeyword("IS") && (PeekAt(1).IsKeyword("NULL") ||
                                      (PeekAt(1).IsKeyword("NOT") && PeekAt(2).IsKeyword("NULL")));
  }

  // Whether the tokens from `offset` on are IS DISTINCT FROM or IS NOT DISTINCT FROM.
  bool StartsDistinctFrom(std::size_t offset) {
    if (!PeekAt(offset).IsKeyword("IS")) {
      return false;
    }
    const std::size_t distinct = PeekAt(offset + 1).IsKeyword("NOT") ? offset + 2 : offset + 1;
    return PeekAt(distinct).IsKeyword("DISTINCT") && PeekAt(distinct + 1).IsKeyword("FROM");
  }

  // The operator at the next token applied to `lhs`.
  Expected<Expr> ParseInfix(Context context, Expr lhs, int precedence) {
    const std::string keyword = KeywordOf(Peek());
    if (keyword == "IS" && StartsDistinctFrom(0)) {
      return ParseDistinctFrom(context, std::move(lhs), precedence);
    }
    if (keyword == "IS") {
      // operand IS [NOT] NULL (ADR 0037's NL4), at the comparisons' level as in DuckDB.
      const SourceSpan first = Take().span;
      const bool negated = Peek().IsKeyword("NOT");
      if (negated) {
        Take();
      }
      const SourceSpan op_span = Cover(first, Take().span);
      const SourceSpan span = Cover(lhs.span(), op_span);
      return Expr(IsNullExpr{.operand = Box<Expr>(std::move(lhs)),
                             .negated = negated,
                             .op_span = op_span,
                             .span = span});
    }
    if (keyword == "LIKE" || keyword == "IN" || keyword == "BETWEEN" || keyword == "NOT") {
      const bool negated = keyword == "NOT";
      const SourceSpan first = Take().span;
      const Token op =
          negated ? Take() : Token{.kind = TokenKind::kIdentifier, .text = keyword, .span = first};
      const SourceSpan op_span = Cover(first, op.span);
      if (op.IsKeyword("LIKE")) {
        auto pattern = ParseExpr(context, kAdditivePrecedence);
        if (!pattern) {
          return pattern;
        }
        if (Peek().IsKeyword("ESCAPE")) {
          return Unsupported(Peek().span, "LIKE ... ESCAPE is not supported");
        }
        const SourceSpan span = Cover(lhs.span(), pattern->span());
        return Expr(LikeExpr{.operand = Box<Expr>(std::move(lhs)),
                             .pattern = Box<Expr>(*std::move(pattern)),
                             .negated = negated,
                             .op_span = op_span,
                             .span = span});
      }
      if (op.IsKeyword("BETWEEN")) {
        return ParseBetween(context, std::move(lhs), negated, op_span);
      }
      return ParseInList(context, std::move(lhs), negated, op_span);
    }
    const Token op = Take();
    if (const std::string quantifier = KeywordOf(Peek());
        IsComparison(op) && (quantifier == "ANY" || quantifier == "SOME" || quantifier == "ALL")) {
      return ParseQuantified(context, std::move(lhs), op, quantifier);
    }
    auto rhs = ParseExpr(context, precedence + 1);
    if (!rhs) {
      return rhs;
    }
    const SourceSpan span = Cover(lhs.span(), rhs->span());
    return Expr(BinaryExpr{.op = BinaryOpOf(op),
                           .left = Box<Expr>(std::move(lhs)),
                           .right = Box<Expr>(*std::move(rhs)),
                           .op_span = op.span,
                           .span = span});
  }

  // left IS [NOT] DISTINCT FROM right (ADR 0037's OJ5b), positioned at the IS: a comparison, at
  // the comparisons' level as in DuckDB, whose right operand may be the NULL literal unless an
  // operator that binds tighter follows it (NULL + 1, which stays refused).
  Expected<Expr> ParseDistinctFrom(Context context, Expr lhs, int precedence) {
    const SourceSpan first = Take().span;  // IS
    const bool negated = Peek().IsKeyword("NOT");
    if (negated) {
      Take();
    }
    Take();                                                // DISTINCT
    const SourceSpan op_span = Cover(first, Take().span);  // .. FROM
    const bool null = Peek().IsKeyword("NULL");
    const SourceSpan null_span = Peek().span;
    Expected<Expr> rhs =
        null ? Expected<Expr>(Expr(Literal{.kind = Literal::Kind::kNull, .span = Take().span}))
             : ParseExpr(context, precedence + 1);
    // NULL + 1 and NULL::INTEGER: NULL is the operand of the sum or the cast.
    if (null && (InfixPrecedence() > precedence || Peek().kind == TokenKind::kDoubleColon)) {
      return Unsupported(null_span, "NULL literals are not supported");
    }
    if (!rhs) {
      return rhs;
    }
    const SourceSpan span = Cover(lhs.span(), rhs->span());
    return Expr(DistinctFromExpr{.left = Box<Expr>(std::move(lhs)),
                                 .right = Box<Expr>(*std::move(rhs)),
                                 .negated = negated,
                                 .op_span = op_span,
                                 .span = span});
  }

  // low AND high, positioned after [NOT] BETWEEN. The bounds bind tighter than comparisons (as the
  // LIKE pattern does), so the AND is BETWEEN's own, and a conjunction may follow.
  Expected<Expr> ParseBetween(Context context, Expr lhs, bool negated, SourceSpan op_span) {
    auto low = ParseExpr(context, kAdditivePrecedence);
    if (!low) {
      return low;
    }
    if (!Peek().IsKeyword("AND")) {
      return Syntax(Peek().span, "expected AND in BETWEEN, found " + Describe(Peek()));
    }
    Take();
    auto high = ParseExpr(context, kAdditivePrecedence);
    if (!high) {
      return high;
    }
    const SourceSpan span = Cover(lhs.span(), high->span());
    return Expr(BetweenExpr{.operand = Box<Expr>(std::move(lhs)),
                            .low = Box<Expr>(*std::move(low)),
                            .high = Box<Expr>(*std::move(high)),
                            .negated = negated,
                            .op_span = op_span,
                            .span = span});
  }

  // `x = ANY (q)` and `x = SOME (q)`, which are `x IN (q)`, and `x <> ALL (q)` and `x != ALL (q)`,
  // which are `x NOT IN (q)` (ADR 0041's SQ7b), positioned at the quantifier: an IN subquery
  // whose operator spans the comparison and the quantifier. Any other quantified comparison, and
  // a quantifier over anything but a query, is unsupported at the quantifier (decision 3).
  Expected<Expr> ParseQuantified(Context context, Expr lhs, const Token& op,
                                 const std::string& quantifier) {
    const bool in = op.kind == TokenKind::kEqual && quantifier != "ALL";
    const bool not_in = op.kind == TokenKind::kNotEqual && quantifier == "ALL";
    if (!(in || not_in)) {
      return Unsupported(Peek().span,
                         std::format("{} {} (a quantified comparison other than = ANY, = SOME and "
                                     "<> ALL over a subquery) is not supported",
                                     op.text, quantifier));
    }
    if (!OpensNestedQuery(1)) {
      // A list, or a query in parentheses that starts with another '(', as an IN list's is.
      return Unsupported(Peek().span, std::format("{} {} over anything but a subquery that starts "
                                                  "with SELECT, WITH or FROM is not supported",
                                                  op.text, quantifier));
    }
    const SourceSpan op_span = Cover(op.span, Take().span);
    auto sub = ParseSubquery(SubqueryExpr::Kind::kIn, context);
    if (!sub) {
      return std::unexpected(std::move(sub.error()));
    }
    sub->operand = Box<Expr>(std::move(lhs));
    sub->negated = not_in;
    sub->op_span = op_span;
    sub->span = Cover((*sub->operand)->span(), sub->span);
    return Expr(*std::move(sub));
  }

  // IN (value, ...), positioned at '(' after [NOT] IN.
  Expected<Expr> ParseInList(Context context, Expr lhs, bool negated, SourceSpan op_span) {
    if (Peek().kind != TokenKind::kLeftParen) {
      return Syntax(Peek().span, "expected ( after IN, found " + Describe(Peek()));
    }
    if (OpensNestedQuery(0)) {
      auto sub = ParseSubquery(SubqueryExpr::Kind::kIn, context);
      if (!sub) {
        return std::unexpected(std::move(sub.error()));
      }
      sub->operand = Box<Expr>(std::move(lhs));
      sub->negated = negated;
      sub->op_span = op_span;
      sub->span = Cover((*sub->operand)->span(), sub->span);
      return Expr(*std::move(sub));
    }
    Take();
    if (Peek().kind == TokenKind::kRightParen) {
      return Syntax(Peek().span, "expected a value in IN (...), found )");
    }
    InExpr in{.operand = Box<Expr>(std::move(lhs)),
              .list = {},
              .negated = negated,
              .op_span = op_span,
              .span = {}};
    while (true) {
      auto value = ParseExpr(context);
      if (!value) {
        return value;
      }
      // Only the first value can be the first block of a compound: after a comma, a set operation
      // stays a syntax error, as in DuckDB.
      if (in.list.empty()) {
        if (auto error = ParenthesizedFirstBlock(*value); error.has_value()) {
          return std::unexpected(std::move(*error));
        }
      }
      in.list.push_back(*std::move(value));
      if (Peek().kind == TokenKind::kRightParen) {
        break;
      }
      if (Peek().kind != TokenKind::kComma) {
        return Syntax(Peek().span, "expected , or ) in IN (...), found " + Describe(Peek()));
      }
      Take();
    }
    in.span = Cover(in.operand->span(), Take().span);
    return Expr(std::move(in));
  }

  // NOT expr, - expr, or a primary expression, in a frame that binds at `min_precedence`.
  Expected<Expr> ParsePrefix(Context context, int min_precedence) {
    const Token& token = Peek();
    // NULL as the left operand of IS [NOT] DISTINCT FROM (ADR 0037's OJ5b), where it is DuckDB's
    // NULL literal; not as an operand of anything that binds tighter, where it is still refused.
    if (token.IsKeyword("NULL") && min_precedence <= kComparisonPrecedence &&
        StartsDistinctFrom(1)) {
      return Expr(Literal{.kind = Literal::Kind::kNull, .span = Take().span});
    }
    if (token.IsKeyword("NOT")) {
      const SourceSpan op = Take().span;
      // Where NOT binds tighter than NOT does (the right operand of a comparison or of arithmetic,
      // a LIKE pattern, a BETWEEN bound), ToSql writes (NOT x): one level more, unless a unary
      // minus already wraps it as -(NOT x).
      const bool wrapped = min_precedence > kNotPrecedence && !minus_operand_;
      minus_operand_ = false;
      const std::size_t outer_peak = std::exchange(peak_, depth_);
      auto operand = ParseExpr(context, kNotPrecedence);
      if (!operand) {
        return operand;
      }
      if (!wrapped) {
        peak_ = std::max(outer_peak, peak_);
      } else if (auto error = CanonicalLevel(outer_peak, op); error.has_value()) {
        return std::unexpected(std::move(*error));
      }
      const SourceSpan span = Cover(op, operand->span());
      return Expr(UnaryExpr{.op = UnaryOp::kNot,
                            .operand = Box<Expr>(*std::move(operand)),
                            .op_span = op,
                            .span = span});
    }
    minus_operand_ = false;
    if (token.kind == TokenKind::kMinus) {
      const TokenKind next = PeekAt(1).kind;
      // -1::INTEGER is -(CAST(1 AS INTEGER)), as in DuckDB: '::' binds tighter than the minus.
      if ((next == TokenKind::kInteger || next == TokenKind::kDecimal) &&
          PeekAt(2).kind != TokenKind::kDoubleColon) {
        const SourceSpan minus = Take().span;
        Token digits = Take();
        return Expr(Literal{.kind = LiteralKindOf(next),
                            .negative = true,
                            .text = std::move(digits.text),
                            .span = Cover(minus, digits.span)});
      }
      const SourceSpan op = Take().span;
      const bool open = Peek().kind == TokenKind::kLeftParen;
      const std::size_t open_offset = Peek().span.offset;
      const std::size_t outer_peak = std::exchange(peak_, depth_);
      minus_operand_ = true;
      auto operand = ParseExpr(context, kUnaryPrecedence);
      minus_operand_ = false;
      if (!operand) {
        return operand;
      }
      // A minus over a number is part of it, as in DuckDB's parser (PostgreSQL's doNegate),
      // through parentheses and other minuses: -(1) is the literal -1, - -1 and -(-(1)) the literal
      // 1. Its canonical form is the literal, so ToSql adds no level for it: only the level its
      // operand was parsed at counts, as a parenthesis does. It spans from this minus to the
      // number, as the negation did. A cast binds tighter, so -(1)::INT stays a negation of it.
      if (auto* number = std::get_if<Literal>(&*operand);
          number != nullptr &&
          (number->kind == Literal::Kind::kInteger || number->kind == Literal::Kind::kDecimal)) {
        number->negative = !number->negative;
        number->span = Cover(op, number->span);
        peak_ = std::max(outer_peak, peak_);
        return operand;
      }
      // ToSql writes -(operand): one level more, unless the operand is written in parentheses
      // already (its node then starts inside them; a cast of a parenthesized operand starts at
      // the '(' and gets parentheses anew).
      if (open && operand->span().offset != open_offset) {
        peak_ = std::max(outer_peak, peak_);
      } else if (auto error = CanonicalLevel(outer_peak, op); error.has_value()) {
        return std::unexpected(std::move(*error));
      }
      const SourceSpan span = Cover(op, operand->span());
      return Expr(UnaryExpr{.op = UnaryOp::kNegate,
                            .operand = Box<Expr>(*std::move(operand)),
                            .op_span = op,
                            .span = span});
    }
    if (token.kind == TokenKind::kPlus) {
      return Unsupported(token.span, "unary '+' is not supported");
    }
    return ParsePostfix(context);
  }

  // A primary expression and its casts with '::' (x::T::U), which bind tighter than any operator.
  // A cast's span starts at the primary's first token, its '(' included.
  Expected<Expr> ParsePostfix(Context context) {
    const std::size_t begin = Peek().span.offset;
    const std::size_t outer_peak = std::exchange(peak_, depth_);
    auto expr = ParseCasts(begin, ParsePrimary(context));
    peak_ = std::max(outer_peak, peak_);
    return expr;
  }

  // The casts `::T` that follow `expr`, an operand that starts at offset `begin`.
  Expected<Expr> ParseCasts(std::size_t begin, Expected<Expr> expr) {
    while (expr && Peek().kind == TokenKind::kDoubleColon) {
      const SourceSpan op = Peek().span;
      // ToSql writes CAST(<operand> AS T): one level more for the operand.
      if (++peak_ > kMaxDepth) {
        return std::unexpected(DepthError(op));
      }
      Take();
      auto type = ParseTypeName();
      if (!type) {
        return std::unexpected(std::move(type.error()));
      }
      expr = Expr(CastExpr{.operand = Box<Expr>(*std::move(expr)),
                           .type = std::move(type->name),
                           .type_params = std::move(type->params),
                           .try_cast = false,
                           .op_span = op,
                           .type_span = type->span,
                           .span = SourceSpan{.offset = begin, .length = last_end_ - begin}});
    }
    return expr;
  }

  Expected<Expr> ParsePrimary(Context context) {
    const Token& token = Peek();
    switch (token.kind) {
      case TokenKind::kIdentifier:
        return ParseIdentifierPrimary(context);
      case TokenKind::kQuotedIdentifier: {
        if (PeekAt(1).kind == TokenKind::kDot) {
          return ParseQualifiedColumn();
        }
        if (PeekAt(1).kind == TokenKind::kLeftParen) {
          return CallHasWindow() ? ParseWindowCall(context) : ParseFunction(context);
        }
        // A string after a quoted name makes a typed literal of a quoted type in DuckDB ("integer"
        // '5', "DATE" E'2020-01-01'): unsupported, as typed literals are.
        if (PeekAt(1).kind == TokenKind::kString || PrefixedStringAt(1) != PrefixedString::kNone) {
          return Unsupported(token.span, kTypedLiterals);
        }
        Token name = Take();
        return Expr(ColumnRef{.name = std::move(name.text), .quoted = true, .span = name.span});
      }
      case TokenKind::kInteger:
      case TokenKind::kDecimal:
      case TokenKind::kString: {
        Token literal = Take();
        return Expr(Literal{.kind = LiteralKindOf(literal.kind),
                            .negative = false,
                            .text = std::move(literal.text),
                            .span = literal.span});
      }
      case TokenKind::kLeftParen: {
        if (OpensNestedQuery(0)) {
          auto sub = ParseSubquery(SubqueryExpr::Kind::kScalar, context);
          if (!sub) {
            return std::unexpected(std::move(sub.error()));
          }
          return Expr(*std::move(sub));
        }
        const SourceSpan open = Take().span;
        auto inner = ParseExpr(context);
        if (!inner) {
          return inner;
        }
        if (auto error = ParenthesizedFirstBlock(*inner); error.has_value()) {
          return std::unexpected(std::move(*error));
        }
        if (Peek().kind == TokenKind::kComma) {
          return Unsupported(Peek().span, "row values ((a, b)) are not supported");
        }
        if (Peek().kind != TokenKind::kRightParen) {
          return Syntax(Peek().span, "expected ) to close the ( at offset " +
                                         std::to_string(open.offset) + ", found " +
                                         Describe(Peek()));
        }
        Take();
        return inner;
      }
      case TokenKind::kOperator:
        if (token.text == "?") {
          return Unsupported(token.span, "prepared statement parameters (?) are not supported");
        }
        return Unsupported(token.span, "operator '" + Clip(token.text) + "' is not supported");
      case TokenKind::kParameter:
        return Unsupported(token.span,
                           "parameters ($1) and dollar-quoted strings are not supported");
      case TokenKind::kLeftBracket:
        return Unsupported(token.span, "list literals ([...]) are not supported");
      case TokenKind::kLeftBrace:
        return Unsupported(token.span, "struct literals ({...}) are not supported");
      default:
        return Syntax(token.span, "expected " + std::string(Expectation(context)) + ", found " +
                                      Describe(token));
    }
  }

  Expected<Expr> ParseIdentifierPrimary(Context context) {
    const Token& token = Peek();
    const std::string keyword = KeywordOf(token);
    if (PeekAt(1).kind == TokenKind::kDot) {
      if (Contains(kAliasKeywords, keyword)) {  // DuckDB accepts them as qualifiers
        return ReservedQualifier(token.span, keyword);
      }
      if (!IsReservedKeyword(keyword)) {
        return ParseQualifiedColumn();
      }
    }
    if (keyword == "EXISTS" && OpensNestedQuery(1)) {
      // `token` refers into tokens_, which Take() consumes from the front, so the span must be
      // copied out before the keyword goes: the nested query takes many tokens after it.
      const SourceSpan exists = token.span;
      Take();  // EXISTS
      auto sub = ParseSubquery(SubqueryExpr::Kind::kExists, context);
      if (!sub) {
        return std::unexpected(std::move(sub.error()));
      }
      sub->op_span = exists;
      sub->span = Cover(exists, sub->span);
      return Expr(*std::move(sub));
    }
    // EXISTS over something else in parentheses, which only extra ones around the query make
    // reachable (`EXISTS ((SELECT ...))`, which DuckDB answers): still the EXISTS form and still
    // kUnsupported, never a syntax error, since EXISTS is no longer a rejected operand keyword.
    if (keyword == "EXISTS" && PeekAt(1).kind == TokenKind::kLeftParen) {
      return Unsupported(token.span, "EXISTS (subqueries) is not supported");
    }
    if (auto construct = Find(kUnsupportedOperandKeywords, keyword); construct.has_value()) {
      return Unsupported(token.span, *construct);
    }
    if (keyword == "CASE") {
      return ParseCase(context);
    }
    const Token& next = PeekAt(1);
    if ((keyword == "CAST" || keyword == "TRY_CAST") && next.kind == TokenKind::kLeftParen) {
      return ParseCast(context);
    }
    // A string after the name, also an escape or a dollar-quoted one, makes a typed literal in
    // DuckDB (INT '1', integer E'5', DATE $$2020-01-01$$), and E'\n' is one string itself. Only
    // DATE and TIMESTAMP before a plain string are supported. Every unreserved word is taken for a
    // type here, also one that DuckDB does not take for one (coalesce '5', a syntax error there).
    if (next.kind == TokenKind::kString || PrefixedStringAt(1) != PrefixedString::kNone) {
      if (next.kind == TokenKind::kString && (keyword == "DATE" || keyword == "TIMESTAMP")) {
        const SourceSpan date = Take().span;
        Token text = Take();
        return Expr(
            Literal{.kind = keyword == "DATE" ? Literal::Kind::kDate : Literal::Kind::kTimestamp,
                    .negative = false,
                    .text = std::move(text.text),
                    .span = Cover(date, text.span)});
      }
      if (auto construct = Find(kUnsupportedTypedLiterals, keyword); construct.has_value()) {
        return Unsupported(token.span, *construct);
      }
      if (!IsReservedKeyword(keyword)) {
        return Unsupported(token.span, kTypedLiterals);
      }
    }
    const bool function_like =
        !IsReservedKeyword(keyword) || keyword == "LEFT" || keyword == "RIGHT";
    if (next.kind == TokenKind::kLeftParen && function_like) {
      if (keyword == "VALUE_OF") {
        return Unsupported(token.span, "W12: VALUE_OF row access");
      }
      if (keyword == "ROW_NUMBER" &&
          (PeekAt(2).IsKeyword("BEGIN_PARTITION") || PeekAt(2).IsKeyword("END_PARTITION") ||
           PeekAt(2).IsKeyword("BEGIN_FRAME") || PeekAt(2).IsKeyword("END_FRAME") ||
           PeekAt(2).IsKeyword("CURRENT_ROW"))) {
        return Unsupported(PeekAt(2).span, "W12: nested window row markers are not supported");
      }
      if (CallHasWindow()) {
        return ParseWindowCall(context);
      }
      if (auto agg_kind = AggregateOf(token); agg_kind.has_value()) {
        switch (context) {
          case Context::kOn:
          case Context::kWhere:
            // Inside a subquery that some HAVING, select list or ORDER BY encloses, the aggregate
            // may be an enclosing block's, which DuckDB answers: the binder judges it by the block
            // it belongs to (ADR 0041's decision 23).
            if (AggregateMayBeOuter()) {
              break;
            }
            // Inside a derived table or a CTE body under such a subquery, DuckDB may answer it as
            // the enclosing block's aggregate too, which no binder path reads: unsupported.
            if (outer_aggregates_outside_ > 0) {
              return Unsupported(
                  token.span,
                  "an aggregate in the WHERE or ON of a derived table or a CTE inside "
                  "a subquery in HAVING, the select list or ORDER BY");
            }
            return Syntax(token.span, context == Context::kOn
                                          ? "aggregate functions are not allowed in ON"
                                          : "aggregate functions are not allowed in WHERE");
          case Context::kGroupBy:
            return Syntax(token.span, "aggregate functions are not allowed in GROUP BY");
          case Context::kAggregateArg:
            return Syntax(token.span, "aggregate function calls cannot be nested");
          case Context::kSelect:
          case Context::kHaving:
          case Context::kOrderBy:
            break;
        }
        auto agg = ParseAggregate(*agg_kind);
        if (!agg) {
          return std::unexpected(std::move(agg.error()));
        }
        return Expr(*std::move(agg));
      }
      if (keyword == "EXTRACT") {
        return ParseExtract(context);
      }
      return ParseFunction(context);
    }
    if (IsReservedKeyword(keyword)) {
      return Syntax(token.span,
                    "expected " + std::string(Expectation(context)) + ", found keyword " + keyword);
    }
    Token name = Take();
    return Expr(ColumnRef{.name = std::move(name.text), .quoted = false, .span = name.span});
  }

  // qualifier '.' name, positioned at the qualifier (a name; the next token is '.'). One qualifier
  // only, and the column a name that needs no quoting to be one.
  Expected<Expr> ParseQualifiedColumn() {
    Token qualifier = Take();
    Take();  // '.'
    const Token& name = Peek();
    if (name.kind == TokenKind::kStar) {  // a select item's own `t.*` is ParseStar's
      return Unsupported(name.span, "qualified * (t.*) is only supported as a select item");
    }
    if (name.kind == TokenKind::kIdentifier && !IsName(name)) {
      return Unsupported(name.span, "the reserved word " + KeywordOf(name) +
                                        " after '.' is not supported; write it as a quoted "
                                        "identifier");
    }
    if (!IsName(name)) {
      return Syntax(name.span, "expected a column name after '.', found " + Describe(name));
    }
    Token column = Take();
    if (Peek().kind == TokenKind::kDot) {
      return Unsupported(Peek().span, "names of more than two parts (a.b.c) are not supported");
    }
    if (Peek().kind == TokenKind::kLeftParen) {
      return Unsupported(column.span,
                         "qualified function names and method calls (a.f()) are not supported");
    }
    const SourceSpan span = Cover(qualifier.span, column.span);
    if (IsStringPrefix(column, Peek())) {  // t.E'x': a string after the dot
      return Syntax(Cover(column.span, Peek().span),
                    "expected a column name after '.', found " + Describe(Peek()));
    }
    // A string after the name makes a typed literal of a qualified type in DuckDB (main.integer
    // '5', main.mood E'x'): unsupported, as typed literals are.
    if (Peek().kind == TokenKind::kString || PrefixedStringAt() != PrefixedString::kNone) {
      return Unsupported(span, kTypedLiterals);
    }
    return Expr(ColumnRef{.name = std::move(column.text),
                          .quoted = column.kind == TokenKind::kQuotedIdentifier,
                          .span = span,
                          .qualifier = std::move(qualifier.text),
                          .qualifier_quoted = qualifier.kind == TokenKind::kQuotedIdentifier});
  }

  // DuckDB's string constants other than a plain string literal, at PeekAt(ahead) and the token
  // after it: an escape string (E'x'), which lexes as E and an adjacent string, and a dollar-quoted
  // string ($$x$$, $tag$x$tag$), which lexes as a $-token without a digit and an adjacent $-token.
  // $1, $x and the other prefixes (B'1', N'x') are none.
  enum class PrefixedString : std::uint8_t { kNone, kEscape, kDollarQuoted };
  PrefixedString PrefixedStringAt(std::size_t ahead = 0) {
    const Token& token = PeekAt(ahead);
    const Token& next = PeekAt(ahead + 1);
    if (next.span.offset != token.span.offset + token.span.length) {
      return PrefixedString::kNone;
    }
    if (KeywordOf(token) == "E" && next.kind == TokenKind::kString) {
      return PrefixedString::kEscape;
    }
    if (token.kind == TokenKind::kParameter && next.kind == TokenKind::kParameter &&
        (token.text.size() == 1 || token.text[1] < '0' || token.text[1] > '9')) {
      return PrefixedString::kDollarQuoted;
    }
    return PrefixedString::kNone;
  }

  Status WindowKeyword(std::string_view keyword) {
    if (!Peek().IsKeyword(keyword)) {
      return Syntax(Peek().span, "expected " + std::string(keyword) + " in window specification");
    }
    Take();
    return {};
  }

  Expected<Expr> ParseWindowOperand() {
    auto expression = ParseExpr(Context::kSelect);
    if (!expression && expression.error().kind == ParseError::Kind::kUnsupported) {
      auto& error = expression.error();
      if (!error.message.starts_with('W')) {
        std::string owner = "W11e";
        if (error.message.contains("NULL literal")) {
          owner = "W11a";
        }
        if (error.message.contains("boolean literal")) {
          owner = "W11b";
        }
        if (error.message.contains("INTERVAL")) {
          owner = "W11c";
        }
        if (error.message.contains("COLLATE")) {
          owner = "W11d";
        }
        error.message = owner + ": " + error.message;
      }
    }
    return expression;
  }

  Expected<WindowBound> ParseWindowBound() {
    const SourceSpan begin = Peek().span;
    WindowBound bound;
    if (Peek().IsKeyword("UNBOUNDED")) {
      Take();
      if (!Peek().IsKeyword("PRECEDING") && !Peek().IsKeyword("FOLLOWING")) {
        return Syntax(Peek().span, "expected PRECEDING or FOLLOWING after UNBOUNDED");
      }
      bound.kind = Peek().IsKeyword("PRECEDING") ? WindowBoundKind::kUnboundedPreceding
                                                 : WindowBoundKind::kUnboundedFollowing;
      Take();
    } else if (Peek().IsKeyword("CURRENT")) {
      Take();
      if (auto status = WindowKeyword("ROW"); !status) {
        return std::unexpected(status.error());
      }
    } else {
      auto offset = ParseWindowOperand();
      if (!offset) {
        return std::unexpected(std::move(offset.error()));
      }
      bound.offset.emplace(std::move(*offset));
      if (!Peek().IsKeyword("PRECEDING") && !Peek().IsKeyword("FOLLOWING")) {
        return Syntax(Peek().span, "expected PRECEDING or FOLLOWING after window offset");
      }
      bound.kind =
          Peek().IsKeyword("PRECEDING") ? WindowBoundKind::kPreceding : WindowBoundKind::kFollowing;
      Take();
    }
    bound.span = SourceSpan{.offset = begin.offset, .length = last_end_ - begin.offset};
    return bound;
  }

  Expected<WindowSpec> ParseWindowSpec() {
    WindowSpec spec;
    const SourceSpan begin = Peek().span;
    if (Peek().kind != TokenKind::kLeftParen) {
      if (!IsName(Peek())) {
        return Syntax(Peek().span, "expected window name or '('");
      }
      const Token name = Take();
      spec.kind = WindowSpec::Kind::kNamed;
      spec.name = name.text;
      spec.quoted = name.kind == TokenKind::kQuotedIdentifier;
      spec.name_span = spec.span = name.span;
      return spec;
    }
    Take();
    const Token& after_name = PeekAt(1);
    const bool inherited = after_name.kind == TokenKind::kRightParen ||
                           after_name.IsKeyword("PARTITION") || after_name.IsKeyword("ORDER") ||
                           after_name.IsKeyword("ROWS") || after_name.IsKeyword("RANGE") ||
                           after_name.IsKeyword("GROUPS");
    const auto pattern = [&] {
      return Peek().IsKeyword("MEASURES") || Peek().IsKeyword("PATTERN") ||
             Peek().IsKeyword("DEFINE") || Peek().IsKeyword("SUBSET") ||
             Peek().IsKeyword("AFTER") || Peek().IsKeyword("INITIAL") || Peek().IsKeyword("SEEK");
    };
    if (pattern() && !inherited) {
      return Unsupported(Peek().span, "W13: window row-pattern recognition");
    }
    const bool clause_word = Peek().IsKeyword("PARTITION") || Peek().IsKeyword("ROWS") ||
                             Peek().IsKeyword("RANGE") || Peek().IsKeyword("GROUPS");
    if (IsName(Peek()) && (!clause_word || inherited)) {
      const Token name = Take();
      spec.kind = WindowSpec::Kind::kInherited;
      spec.name = name.text;
      spec.quoted = name.kind == TokenKind::kQuotedIdentifier;
      spec.name_span = name.span;
    }
    if (Peek().IsKeyword("PARTITION")) {
      Take();
      if (auto status = WindowKeyword("BY"); !status) {
        return std::unexpected(status.error());
      }
      while (true) {
        auto expr = ParseWindowOperand();
        if (!expr) {
          return std::unexpected(std::move(expr.error()));
        }
        spec.partition_by.push_back(std::move(*expr));
        if (Peek().kind != TokenKind::kComma) {
          break;
        }
        Take();
      }
    }
    if (Peek().IsKeyword("ORDER")) {
      Take();
      if (auto status = WindowKeyword("BY"); !status) {
        return std::unexpected(status.error());
      }
      while (true) {
        auto expr = ParseWindowOperand();
        if (!expr) {
          return std::unexpected(std::move(expr.error()));
        }
        const SourceSpan start = expr->span();
        WindowOrder key{.expr = Box<Expr>(std::move(*expr))};
        if (Peek().IsKeyword("ASC") || Peek().IsKeyword("DESC")) {
          key.direction = Peek().IsKeyword("ASC") ? WindowOrder::Direction::kAsc
                                                  : WindowOrder::Direction::kDesc;
          Take();
        }
        if (Peek().IsKeyword("NULLS")) {
          Take();
          if (!Peek().IsKeyword("FIRST") && !Peek().IsKeyword("LAST")) {
            return Syntax(Peek().span, "expected FIRST or LAST after NULLS");
          }
          key.nulls =
              Peek().IsKeyword("FIRST") ? WindowOrder::Nulls::kFirst : WindowOrder::Nulls::kLast;
          Take();
        }
        key.span = SourceSpan{.offset = start.offset, .length = last_end_ - start.offset};
        spec.order_by.push_back(std::move(key));
        if (Peek().kind != TokenKind::kComma) {
          break;
        }
        Take();
      }
    }
    if (Peek().IsKeyword("ROWS") || Peek().IsKeyword("RANGE") || Peek().IsKeyword("GROUPS")) {
      const Token unit = Take();
      WindowFrame frame;
      frame.unit = WindowFrameUnit::kRows;
      if (unit.IsKeyword("RANGE")) {
        frame.unit = WindowFrameUnit::kRange;
      } else if (unit.IsKeyword("GROUPS")) {
        frame.unit = WindowFrameUnit::kGroups;
      }
      const bool between = Peek().IsKeyword("BETWEEN");
      if (between) {
        Take();
      }
      auto start = ParseWindowBound();
      if (!start) {
        return std::unexpected(std::move(start.error()));
      }
      frame.start = std::move(*start);
      if (between) {
        if (auto status = WindowKeyword("AND"); !status) {
          return std::unexpected(status.error());
        }
        auto end = ParseWindowBound();
        if (!end) {
          return std::unexpected(std::move(end.error()));
        }
        frame.end = std::move(*end);
      }
      if ((frame.end && frame.start.kind > frame.end->kind) ||
          frame.start.kind == WindowBoundKind::kUnboundedFollowing ||
          (frame.end && frame.end->kind == WindowBoundKind::kUnboundedPreceding) ||
          (!frame.end && frame.start.kind == WindowBoundKind::kFollowing)) {
        return Syntax(frame.start.span, "invalid window frame bounds");
      }
      if (Peek().IsKeyword("EXCLUDE")) {
        const SourceSpan exclude = Take().span;
        if (Peek().IsKeyword("CURRENT")) {
          Take();
          if (auto status = WindowKeyword("ROW"); !status) {
            return std::unexpected(status.error());
          }
          frame.exclusion = WindowExclusion::kCurrentRow;
        } else if (Peek().IsKeyword("GROUP")) {
          Take();
          frame.exclusion = WindowExclusion::kGroup;
        } else if (Peek().IsKeyword("TIES")) {
          Take();
          frame.exclusion = WindowExclusion::kTies;
        } else {
          if (auto status = WindowKeyword("NO"); !status) {
            return std::unexpected(status.error());
          }
          if (auto status = WindowKeyword("OTHERS"); !status) {
            return std::unexpected(status.error());
          }
          frame.exclusion = WindowExclusion::kNoOthers;
        }
        frame.exclusion_span =
            SourceSpan{.offset = exclude.offset, .length = last_end_ - exclude.offset};
      }
      frame.span = SourceSpan{.offset = unit.span.offset, .length = last_end_ - unit.span.offset};
      spec.frame = std::move(frame);
    }
    if (pattern()) {
      return Unsupported(Peek().span, "W13: window row-pattern recognition");
    }
    if (Peek().kind != TokenKind::kRightParen) {
      return Syntax(Peek().span, "expected ')' to close window specification");
    }
    spec.span = Cover(begin, Take().span);
    return spec;
  }

  template <class Call>
  Status ParseAggregateFilter(Call& call, Context context) {
    if (!Peek().IsKeyword("FILTER") || PeekAt(1).kind != TokenKind::kLeftParen) {
      return {};
    }
    const SourceSpan start = Take().span;
    Take();
    if (!Peek().IsKeyword("WHERE")) {
      return Syntax(Peek().span, "expected WHERE in FILTER");
    }
    Take();
    auto filter = [&] -> Expected<Expr> {
      // W11b owns BOOLEAN values outside this complete FILTER condition.
      std::size_t parens = 0;
      while (depth_ + parens < kMaxDepth && PeekAt(parens).kind == TokenKind::kLeftParen) {
        ++parens;
      }
      const Token& head = PeekAt(parens);
      if (depth_ + parens == kMaxDepth ||
          !(head.IsKeyword("TRUE") || head.IsKeyword("FALSE") || head.IsKeyword("NULL"))) {
        return context == Context::kSelect ? ParseWindowOperand() : ParseExpr(context);
      }
      for (std::size_t i = parens + 1; i <= (2 * parens) + 1; ++i) {
        if (PeekAt(i).kind != TokenKind::kRightParen) {
          return context == Context::kSelect ? ParseWindowOperand() : ParseExpr(context);
        }
      }
      peak_ = std::max(peak_, depth_ + parens + 1);
      for (std::size_t i = 0; i < parens; ++i) {
        Take();
      }
      const Token literal = Take();
      for (std::size_t i = 0; i < parens; ++i) {
        Take();
      }
      Literal value{.kind = Literal::Kind::kNull, .span = literal.span};
      if (!literal.IsKeyword("NULL")) {
        value.kind = Literal::Kind::kBoolean;
        value.text = literal.IsKeyword("TRUE") ? "true" : "false";
      }
      return Expr(std::move(value));
    }();
    if (!filter) {
      return std::unexpected(std::move(filter.error()));
    }
    if (Peek().kind != TokenKind::kRightParen) {
      return Syntax(Peek().span, "expected ')' after FILTER");
    }
    call.filter.emplace(std::move(*filter));
    call.filter_span = Cover(start, Take().span);
    return {};
  }

  Expected<Expr> ParseWindowCall(Context context) {
    if (context != Context::kSelect && context != Context::kOrderBy) {
      return Syntax(Peek().span, "window functions are only allowed in SELECT and ORDER BY");
    }
    const Token name = Take();
    Take();
    WindowCall call{.name = name.text,
                    .quoted = name.kind == TokenKind::kQuotedIdentifier,
                    .name_span = name.span};
    if (Peek().IsKeyword("ALL") || Peek().IsKeyword("DISTINCT")) {
      call.quantifier =
          Peek().IsKeyword("ALL") ? WindowQuantifier::kAll : WindowQuantifier::kDistinct;
      call.quantifier_span = Take().span;
    }
    if (Peek().kind == TokenKind::kStar) {
      if (call.quantifier != WindowQuantifier::kOmitted) {
        return Syntax(Peek().span, "a window quantifier requires an argument, not '*'");
      }
      call.star = true;
      Take();
    } else if (Peek().kind != TokenKind::kRightParen) {
      while (true) {
        auto arg = ParseWindowOperand();
        if (!arg) {
          return arg;
        }
        call.args.push_back(std::move(*arg));
        if (Peek().kind != TokenKind::kComma) {
          break;
        }
        Take();
      }
    }
    if (Peek().IsKeyword("ORDER")) {
      return Unsupported(Peek().span, "WX2: function-argument ORDER BY");
    }
    if (Peek().IsKeyword("IGNORE") || Peek().IsKeyword("RESPECT")) {
      return Unsupported(Peek().span, "WX4: in-call null treatment spelling");
    }
    if (Peek().kind != TokenKind::kRightParen) {
      return Syntax(Peek().span, "expected ')' to close window call");
    }
    Take();
    if (auto status = ParseAggregateFilter(call, Context::kSelect); !status) {
      return std::unexpected(std::move(status.error()));
    }
    if (Peek().IsKeyword("FROM")) {
      const SourceSpan start = Take().span;
      if (!Peek().IsKeyword("FIRST") && !Peek().IsKeyword("LAST")) {
        return Syntax(Peek().span, "expected FIRST or LAST in NTH_VALUE direction");
      }
      call.direction = Peek().IsKeyword("FIRST") ? WindowDirection::kFirst : WindowDirection::kLast;
      call.direction_span = Cover(start, Take().span);
    }
    if (Peek().IsKeyword("RESPECT") || Peek().IsKeyword("IGNORE")) {
      const Token treatment = Take();
      call.null_treatment = treatment.IsKeyword("RESPECT") ? WindowNullTreatment::kRespect
                                                           : WindowNullTreatment::kIgnore;
      if (auto status = WindowKeyword("NULLS"); !status) {
        return std::unexpected(status.error());
      }
      call.null_treatment_span =
          SourceSpan{.offset = treatment.span.offset, .length = last_end_ - treatment.span.offset};
    }
    call.over_span = Peek().span;
    if (auto status = WindowKeyword("OVER"); !status) {
      return std::unexpected(status.error());
    }
    auto spec = ParseWindowSpec();
    if (!spec) {
      return std::unexpected(std::move(spec.error()));
    }
    call.specification = std::move(*spec);
    call.span = SourceSpan{.offset = name.span.offset, .length = last_end_ - name.span.offset};
    return Expr(std::move(call));
  }

  // agg_call, positioned at the function name (the next token is '(').
  Expected<AggregateCall> ParseAggregate(AggKind kind) {
    const Token name = Take();
    Take();  // '('
    bool distinct = false;
    if (Peek().IsKeyword("DISTINCT")) {
      if (kind != AggKind::kCount) {
        return Unsupported(Peek().span, std::string(ToString(kind)) +
                                            "(DISTINCT ...) is not supported (only COUNT(DISTINCT "
                                            "column))");
      }
      Take();
      distinct = true;
      const Token& after = Peek();
      if (after.kind == TokenKind::kStar || after.kind == TokenKind::kRightParen) {
        return Syntax(after.span, "expected a column after DISTINCT, found " + Describe(after));
      }
    }
    const Token& arg = Peek();
    std::optional<Box<Expr>> argument;
    if (arg.kind == TokenKind::kStar) {
      if (kind != AggKind::kCount) {
        return Syntax(arg.span, "only COUNT accepts '*'");
      }
      Take();
      kind = AggKind::kCountStar;
    } else if (arg.IsKeyword("ALL")) {
      return Unsupported(arg.span, "ALL in aggregate calls is not supported");
    } else if (arg.kind == TokenKind::kRightParen) {
      if (kind == AggKind::kCount) {  // DuckDB reads COUNT() as COUNT(*)
        return Unsupported(arg.span, "COUNT() without an argument is not supported (use COUNT(*))");
      }
      return Syntax(arg.span, "expected a column in " + std::string(ToString(kind)) + "()");
    } else {
      auto expr = ParseExpr(Context::kAggregateArg);
      if (!expr) {
        return std::unexpected(std::move(expr.error()));
      }
      argument.emplace(*std::move(expr));
      if (Peek().IsKeyword("ORDER")) {
        return Unsupported(Peek().span, "ORDER BY is not supported");
      }
      if (Peek().kind == TokenKind::kComma) {
        return Syntax(Peek().span, std::string(ToString(kind)) + " takes one argument");
      }
    }
    const Token& close = Peek();
    if (close.kind != TokenKind::kRightParen) {
      return Syntax(close.span, "expected ')' to close " + std::string(ToString(kind)) +
                                    "(, found " + Describe(close));
    }
    AggregateCall call{.kind = kind,
                       .arg = std::move(argument),
                       .distinct = distinct,
                       .span = Cover(name.span, Take().span)};
    if (auto status = ParseAggregateFilter(call, Context::kAggregateArg); !status) {
      return std::unexpected(std::move(status.error()));
    }
    if (call.filter) {
      call.span = Cover(call.span, call.filter_span);
    }
    return call;
  }

  // name(arg, ...), positioned at the name (the next token is '('). Special argument syntax that
  // DuckDB has for some functions (position('a' IN s), ...) is not a syntax error but an
  // unsupported function call, and so is a FILTER clause. SUBSTRING's SQL-standard syntax is the
  // one exception, below.
  Expected<Expr> ParseFunction(Context context) {
    Token name = Take();
    Take();  // '('
    FunctionCall call{.name = std::move(name.text),
                      .quoted = name.kind == TokenKind::kQuotedIdentifier,
                      .args = {},
                      .name_span = name.span,
                      .span = {}};
    const auto unsupported = [&call] {
      return Unsupported(call.name_span, "function " + Clip(call.name) +
                                             "() with this argument syntax is not supported");
    };
    if (Peek().IsKeyword("DISTINCT") || Peek().IsKeyword("ALL") ||
        Peek().kind == TokenKind::kStar) {
      return unsupported();
    }
    // SUBSTRING(x FROM a FOR b): the only function whose SQL-standard argument syntax DuckDB takes,
    // and only under this name -- `substr(s FROM 1)` and `strlen(s FROM 1)` are syntax errors
    // there. Its first argument is the comma form's as well, so it is parsed once and the keyword
    // after it decides; there is no putting a token back (Take consumes from the front of a lazy
    // deque).
    if (!call.quoted && AsciiUpper(call.name) == "SUBSTRING" &&
        Peek().kind != TokenKind::kRightParen) {
      auto value = ParseExpr(context);
      if (!value) {
        if (value.error().kind == ParseError::Kind::kSyntax && !lex_error_.has_value()) {
          return unsupported();
        }
        return value;
      }
      call.args.push_back(*std::move(value));
      if (Peek().IsKeyword("FROM") || Peek().IsKeyword("FOR")) {
        return ParseSubstringStandard(context, call);
      }
      if (Peek().kind == TokenKind::kComma) {
        Take();
      } else if (Peek().kind != TokenKind::kRightParen) {
        return unsupported();
      }
    }
    while (Peek().kind != TokenKind::kRightParen) {
      auto arg = ParseExpr(context);
      if (!arg) {
        if (arg.error().kind == ParseError::Kind::kSyntax && !lex_error_.has_value()) {
          return unsupported();
        }
        return arg;
      }
      call.args.push_back(*std::move(arg));
      if (Peek().kind == TokenKind::kRightParen) {
        break;
      }
      if (Peek().kind != TokenKind::kComma) {
        return unsupported();
      }
      Take();
    }
    call.span = Cover(call.name_span, Take().span);
    if (Peek().IsKeyword("FILTER") && PeekAt(1).kind == TokenKind::kLeftParen) {
      return Unsupported(Peek().span, "FILTER clauses are not supported");
    }
    return Expr(std::move(call));
  }

  // The rest of SUBSTRING(x FROM a FOR b), positioned at the first FROM or FOR, with `x` already in
  // `call.args`. DuckDB normalizes every spelling to the comma form of the same call, so one AST
  // serves them all and the canonical text is always the comma form. The two clauses come in either
  // order and at most once each, as DuckDB takes them -- `SUBSTRING(x FOR 2 FROM 3)` is
  // `SUBSTRING(x FROM 3 FOR 2)`, while a repeated FROM or FOR is a syntax error there -- and FOR
  // alone starts at 1, which is what DuckDB's own serialization says.
  Expected<Expr> ParseSubstringStandard(Context context, FunctionCall& call) {
    std::optional<Expr> start;
    std::optional<Expr> length;
    SourceSpan for_span{};
    while (Peek().IsKeyword("FROM") || Peek().IsKeyword("FOR")) {
      const Token keyword = Take();
      const bool is_from = keyword.IsKeyword("FROM");
      if (is_from ? start.has_value() : length.has_value()) {
        return Syntax(keyword.span,
                      std::string("SUBSTRING( takes at most one ") + (is_from ? "FROM" : "FOR"));
      }
      if (!is_from) {
        for_span = keyword.span;
      }
      auto value = ParseExpr(context);
      if (!value) {
        return value;
      }
      (is_from ? start : length) = *std::move(value);
    }
    if (!start.has_value()) {
      // SUBSTRING(x FOR n) is SUBSTRING(x, 1, CAST(n AS INTEGER)) in DuckDB, not
      // SUBSTRING(x, 1, n): the cast narrows the length to INTEGER, so a length the comma form
      // answers is a conversion error in this spelling, and the cast shows in the result name too.
      // antb1's subset casts nothing to INTEGER, so the spelling is refused rather than answered
      // with a length of another type (ADR 0023's S5).
      return Unsupported(for_span,
                         "SUBSTRING(x FOR n) without FROM is not supported (DuckDB reads it as "
                         "SUBSTRING(x, 1, CAST(n AS INTEGER)); write SUBSTRING(x FROM 1 FOR n))");
    }
    call.args.push_back(*std::move(start));
    if (length.has_value()) {
      call.args.push_back(*std::move(length));
    }
    if (Peek().kind != TokenKind::kRightParen) {
      return Syntax(Peek().span, "expected ) to close SUBSTRING(, found " + Describe(Peek()));
    }
    call.span = Cover(call.name_span, Take().span);
    return Expr(std::move(call));
  }

  // EXTRACT(field FROM source), positioned at EXTRACT.
  Expected<Expr> ParseExtract(Context context) {
    const SourceSpan begin = Take().span;
    Take();  // '('
    const Token& field = Peek();
    // DuckDB also takes the field as a string or a quoted name (EXTRACT('year' FROM d)).
    if (field.kind == TokenKind::kString || field.kind == TokenKind::kQuotedIdentifier ||
        PrefixedStringAt() != PrefixedString::kNone) {
      return Unsupported(
          field.span,
          "a string or quoted field name in EXTRACT is not supported; write the field "
          "as a name, as in EXTRACT(year FROM ...)");
    }
    if (field.kind != TokenKind::kIdentifier) {
      return Syntax(field.span, "expected a field name in EXTRACT(, found " + Describe(field));
    }
    Token field_token = Take();
    if (!Peek().IsKeyword("FROM")) {
      return Syntax(Peek().span,
                    "expected FROM in EXTRACT(field FROM ...), found " + Describe(Peek()));
    }
    Take();
    auto source = ParseExpr(context);
    if (!source) {
      return source;
    }
    if (Peek().kind != TokenKind::kRightParen) {
      return Syntax(Peek().span, "expected ) to close EXTRACT(, found " + Describe(Peek()));
    }
    const SourceSpan span = Cover(begin, Take().span);
    return Expr(ExtractExpr{.field = std::move(field_token.text),
                            .source = Box<Expr>(*std::move(source)),
                            .field_span = field_token.span,
                            .span = span});
  }

  // CAST(operand AS type) or TRY_CAST(operand AS type), positioned at the keyword (the next token
  // is '(').
  Expected<Expr> ParseCast(Context context) {
    const Token keyword = Take();
    const std::string name = KeywordOf(keyword);
    Take();  // '('
    auto operand = ParseExpr(context);
    if (!operand) {
      return operand;
    }
    if (!Peek().IsKeyword("AS")) {
      return Syntax(Peek().span,
                    "expected AS in " + name + "(x AS type), found " + Describe(Peek()));
    }
    Take();
    auto type = ParseTypeName();
    if (!type) {
      return std::unexpected(std::move(type.error()));
    }
    if (Peek().kind != TokenKind::kRightParen) {
      return Syntax(Peek().span, "expected ) to close " + name + "(, found " + Describe(Peek()));
    }
    const SourceSpan span = Cover(keyword.span, Take().span);
    return Expr(CastExpr{.operand = Box<Expr>(*std::move(operand)),
                         .type = std::move(type->name),
                         .type_params = std::move(type->params),
                         .try_cast = name == "TRY_CAST",
                         .op_span = keyword.span,
                         .type_span = type->span,
                         .span = span});
  }

  struct TypeName {
    std::string name;  // upper-cased
    std::vector<std::string> params;
    SourceSpan span;
  };

  // The second word of a type name of several words (DOUBLE PRECISION), the error at both words.
  std::optional<ParseError> MultiWordType(std::string_view first, SourceSpan first_span) {
    const Token& next = Peek();
    const std::string second = KeywordOf(next);
    const bool pair = std::ranges::any_of(
        kMultiWordTypes, [&](const WordPair& p) { return p.first == first && p.second == second; });
    if (!pair) {
      return std::nullopt;
    }
    return UnsupportedError(Cover(first_span, next.span),
                            "type names of more than one word are not supported");
  }

  // The type of a cast, after AS or '::': a name with optional integer parameters, DECIMAL(15, 2).
  // DuckDB's other type syntax is unsupported; anything else is a syntax error.
  Expected<TypeName> ParseTypeName() {
    const Token& token = Peek();
    if (token.kind == TokenKind::kQuotedIdentifier) {
      return Unsupported(token.span, "quoted type names are not supported");
    }
    if (token.kind != TokenKind::kIdentifier) {
      return Syntax(token.span, "expected a type name, found " + Describe(token));
    }
    const std::string keyword = KeywordOf(token);
    if (keyword == "INTERVAL" || keyword == "UNION") {
      return Unsupported(token.span, "CAST to " + keyword + " is not supported");
    }
    if (IsReservedKeyword(keyword)) {
      return Syntax(token.span, "expected a type name, found keyword " + keyword);
    }
    const Token name = Take();
    TypeName out{.name = AsciiUpper(name.text), .params = {}, .span = name.span};
    if (auto error = MultiWordType(out.name, name.span); error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    if (Peek().kind == TokenKind::kLeftParen) {
      Take();
      while (true) {
        const Token& param = Peek();
        if (param.kind == TokenKind::kRightParen || param.kind == TokenKind::kComma ||
            param.kind == TokenKind::kSemicolon || param.kind == TokenKind::kEnd) {
          return Syntax(param.span, "expected a type parameter, found " + Describe(param));
        }
        if (param.kind != TokenKind::kInteger) {
          return Unsupported(param.span, "type parameters other than integers are not supported");
        }
        out.params.push_back(Take().text);
        if (Peek().kind == TokenKind::kRightParen) {
          out.span = Cover(out.span, Take().span);
          break;
        }
        if (Peek().kind != TokenKind::kComma) {
          return Syntax(Peek().span,
                        "expected , or ) after a type parameter, found " + Describe(Peek()));
        }
        Take();
      }
      if (auto error = MultiWordType(out.name, name.span); error.has_value()) {
        return std::unexpected(std::move(*error));  // TIMESTAMP(3) WITH TIME ZONE
      }
    }
    if (Peek().kind == TokenKind::kLeftBracket || Peek().IsKeyword("ARRAY")) {
      return Unsupported(Peek().span, "array types are not supported");
    }
    if (Peek().kind == TokenKind::kDot) {
      return Unsupported(Peek().span, "qualified type names are not supported");
    }
    return out;
  }

  // CASE [operand] WHEN .. THEN .. [...] [ELSE ..] END, positioned at CASE.
  Expected<Expr> ParseCase(Context context) {
    const SourceSpan begin = Take().span;
    CaseExpr out{.operand = {}, .branches = {}, .otherwise = {}, .span = {}};
    if (!Peek().IsKeyword("WHEN")) {
      auto operand = ParseExpr(context);
      if (!operand) {
        return operand;
      }
      out.operand.emplace(*std::move(operand));
    }
    while (Peek().IsKeyword("WHEN")) {
      Take();
      auto when = ParseExpr(context);
      if (!when) {
        return when;
      }
      if (!Peek().IsKeyword("THEN")) {
        return Syntax(Peek().span, "expected THEN in CASE, found " + Describe(Peek()));
      }
      Take();
      // THEN NULL as a whole value (ADR 0037's NL2): a NULL literal, typed by the other values.
      if (Peek().IsKeyword("NULL") && (PeekAt(1).IsKeyword("WHEN") || PeekAt(1).IsKeyword("ELSE") ||
                                       PeekAt(1).IsKeyword("END"))) {
        const SourceSpan null_span = Take().span;
        out.branches.push_back(CaseBranch{
            .when = Box<Expr>(*std::move(when)),
            .then = Box<Expr>(Expr(Literal{.kind = Literal::Kind::kNull, .span = null_span}))});
        continue;
      }
      auto then = ParseExpr(context);
      if (!then) {
        return then;
      }
      out.branches.push_back(
          CaseBranch{.when = Box<Expr>(*std::move(when)), .then = Box<Expr>(*std::move(then))});
    }
    if (out.branches.empty()) {
      return Syntax(Peek().span, "expected WHEN in CASE, found " + Describe(Peek()));
    }
    if (Peek().IsKeyword("ELSE")) {
      Take();
      // ELSE NULL is a CASE without ELSE, in DuckDB too: the same NULL for every row no branch
      // takes, the same type and the same name (`... ELSE NULL END`). NULL anywhere else but a
      // whole THEN value, also as an operand of a value, is still an unsupported NULL literal.
      if (Peek().IsKeyword("NULL") && PeekAt(1).IsKeyword("END")) {
        Take();
      } else {
        auto otherwise = ParseExpr(context);
        if (!otherwise) {
          return otherwise;
        }
        out.otherwise.emplace(*std::move(otherwise));
      }
    }
    if (!Peek().IsKeyword("END")) {
      return Syntax(Peek().span, "expected WHEN, ELSE or END in CASE, found " + Describe(Peek()));
    }
    out.span = Cover(begin, Take().span);
    return Expr(std::move(out));
  }

  // Tokens that would continue a complete operand into an expression outside the subset.
  std::optional<ParseError> UnsupportedOperator() {
    const Token& token = Peek();
    switch (token.kind) {
      case TokenKind::kConcat:
        return UnsupportedError(token.span, "string concatenation (||) is not supported");
      case TokenKind::kDoubleColon:
        return UnsupportedError(token.span, "CAST (::) of an IN condition is not supported");
      case TokenKind::kDot:  // a qualified name is one primary expression (ParseQualifiedColumn)
        return UnsupportedError(token.span,
                                "'.' after an expression (a field or a method) is not supported");
      case TokenKind::kOperator:
        if (token.text == "//") {
          return std::nullopt;
        }
        return UnsupportedError(token.span, "operator '" + Clip(token.text) + "' is not supported");
      case TokenKind::kLeftBracket:
        return UnsupportedError(token.span, "subscripts ([...]) are not supported");
      case TokenKind::kIdentifier:
        break;
      default:
        return std::nullopt;
    }
    const std::string keyword = KeywordOf(token);
    if (auto construct = Find(kUnsupportedOperatorKeywords, keyword); construct.has_value()) {
      return UnsupportedError(token.span, *construct);
    }
    if (keyword == "AT" && PeekAt(1).IsKeyword("TIME")) {
      return UnsupportedError(token.span, "AT TIME ZONE is not supported");
    }
    if (keyword == "IS") {
      if (StartsIsNull() || StartsDistinctFrom(0)) {
        return std::nullopt;  // IS [NOT] NULL or IS [NOT] DISTINCT FROM, a comparison (ParseInfix)
      }
      return UnsupportedError(token.span, "IS is not supported");
    }
    if (keyword == "NOT") {
      const std::string after = KeywordOf(PeekAt(1));
      if (after == "LIKE" || after == "IN" || after == "BETWEEN") {
        return std::nullopt;
      }
      if (Contains(kNegatableOperators, after)) {
        return UnsupportedError(token.span, "NOT " + after + " is not supported");
      }
      if (after == "NULL") {
        return UnsupportedError(token.span, "NOT NULL (IS NOT NULL) is not supported");
      }
      return UnsupportedError(token.span, "NOT is not supported");
    }
    return std::nullopt;
  }

  // A predicate, split at its top-level AND chain into `out`. The chain is collected in a loop, so
  // a long conjunction builds no deep tree. Should an OR follow, the chain so far (as a tree) is
  // its left operand and the whole predicate is one conjunct.
  Status ParseConjuncts(Context context, std::vector<Expr>& out) {
    const std::size_t depth = depth_;
    const std::size_t outer_peak = peak_;
    auto status = ParseConjunctsAtDepth(context, out);
    depth_ = depth;
    peak_ = std::max(outer_peak, peak_);
    return status;
  }

  Status ParseConjunctsAtDepth(Context context, std::vector<Expr>& out) {
    // Each conjunct is its own tree, one level below the clause; its peak is kept in case an OR
    // makes the chain one tree.
    std::vector<Expr> chain;
    std::vector<std::size_t> peaks;
    while (true) {
      peak_ = depth_;
      auto conjunct = ParseExpr(context, kNotPrecedence);
      if (!conjunct) {
        return std::unexpected(std::move(conjunct.error()));
      }
      chain.push_back(*std::move(conjunct));
      peaks.push_back(peak_);
      if (!Peek().IsKeyword("AND")) {
        break;
      }
      Take();
    }
    if (!Peek().IsKeyword("OR")) {
      peak_ = std::ranges::max(peaks);
      std::ranges::move(chain, std::back_inserter(out));
      return {};
    }
    auto lhs = Conjunction(std::move(chain), peaks);
    if (!lhs) {
      return std::unexpected(std::move(lhs.error()));
    }
    while (Peek().IsKeyword("OR")) {
      const Token op = Take();
      // Like the AND chain: each OR is the new root one level below the clause, over the tree so
      // far and its right operand, both one level down.
      const std::size_t lhs_peak = peak_;
      if (lhs_peak + 1 > kMaxDepth) {
        return std::unexpected(DepthError(op.span));  // before the right operand: first error wins
      }
      peak_ = depth_;
      auto rhs = ParseExpr(context, kAndPrecedence);
      if (!rhs) {
        return std::unexpected(std::move(rhs.error()));
      }
      if (auto error = Lifted(std::max(lhs_peak, peak_), op.span); error.has_value()) {
        return std::unexpected(std::move(*error));
      }
      const SourceSpan span = Cover(lhs->span(), rhs->span());
      lhs = Expr(BinaryExpr{.op = BinaryOp::kOr,
                            .left = Box<Expr>(*std::move(lhs)),
                            .right = Box<Expr>(*std::move(rhs)),
                            .op_span = op.span,
                            .span = span});
    }
    out.push_back(*std::move(lhs));
    return {};
  }

  // The AND of `chain` as a left-deep tree, from the conjuncts' peaks (`peaks`): each AND is the
  // new root one level below the clause, over the tree so far and the next conjunct, both one
  // level down. Leaves the tree's peak.
  Expected<Expr> Conjunction(std::vector<Expr> chain, const std::vector<std::size_t>& peaks) {
    Expr tree = std::move(chain.front());
    peak_ = peaks.front();
    for (std::size_t i = 1; i < chain.size(); ++i) {
      const std::size_t lower = std::max(peak_, peaks[i]);
      if (auto error = Lifted(lower, chain[i].span()); error.has_value()) {
        return std::unexpected(std::move(*error));
      }
      const SourceSpan span = Cover(tree.span(), chain[i].span());
      tree = Expr(BinaryExpr{.op = BinaryOp::kAnd,
                             .left = Box<Expr>(std::move(tree)),
                             .right = Box<Expr>(std::move(chain[i])),
                             .op_span = {},
                             .span = span});
    }
    return tree;
  }

  Status ExpectFrom(bool has_star) {
    const Token& token = Peek();
    if (token.IsKeyword("FROM")) {
      Take();
      return {};
    }
    // A star with nothing to expand: DuckDB's bind error "* expression without FROM clause", ahead
    // of the refusals of a block without FROM below.
    if (has_star && EndsList(token)) {
      return Syntax(token.span, "'*' needs a FROM clause, found " + Describe(token));
    }
    if (block_end_ == BlockEnd::kParenthesis && token.kind == TokenKind::kRightParen) {
      return Unsupported(token.span, "SELECT without FROM is not supported");  // DuckDB: (SELECT 1)
    }
    const std::string keyword = KeywordOf(token);
    if (auto construct = Find(kUnsupportedClauses, keyword); construct.has_value()) {
      return Unsupported(token.span, *construct);
    }
    if (keyword == "INTO") {
      return Unsupported(token.span, "SELECT INTO is not supported");
    }
    if (token.kind == TokenKind::kEnd || token.kind == TokenKind::kSemicolon ||
        IsClauseKeyword(keyword)) {
      return Unsupported(token.span, "SELECT without FROM is not supported");
    }
    return Syntax(token.span, "expected ',' or FROM, found " + Describe(token));
  }

  // ---- the FROM list ----

  // from_list, positioned after FROM: the items in a loop, each with its connector and, for a
  // JOIN with ON, its condition. A JOIN binds tighter than a comma, so the list is never nested.
  Status ParseFromList(SelectStatement& stmt) {
    Connector connector = Connector::kFirst;
    SourceSpan connector_span;
    while (true) {
      auto item = ParseFromItem(connector, connector_span);
      if (!item) {
        return std::unexpected(std::move(item.error()));
      }
      if (connector == Connector::kInner || connector == Connector::kLeft ||
          connector == Connector::kFull) {
        if (auto status = ParseOn(*item); !status) {
          return status;
        }
      }
      stmt.from.push_back(*std::move(item));
      if (Peek().kind == TokenKind::kComma) {
        connector_span = Take().span;
        // DuckDB allows a trailing comma before the end and the clauses after FROM. Before FROM
        // or INTO it gives a syntax error, and so does ParseFromSource.
        if (const Token& next = Peek();
            EndsList(next) && !next.IsKeyword("FROM") && !next.IsKeyword("INTO")) {
          return Unsupported(connector_span, "a trailing comma in FROM is not supported");
        }
        connector = Connector::kComma;
        continue;
      }
      auto join = ParseJoinKeywords();
      if (!join) {
        return std::unexpected(std::move(join.error()));
      }
      if (!join->has_value()) {
        return {};
      }
      connector = (*join)->connector;
      connector_span = (*join)->span;
    }
  }

  struct JoinKeywords {
    Connector connector = Connector::kInner;
    SourceSpan span;  // CROSS JOIN, [INNER] JOIN, LEFT [OUTER] JOIN or FULL [OUTER] JOIN
  };

  // The join keywords at the next token, or std::nullopt when none starts there (the FROM list
  // ends). At most three tokens of lookahead (LEFT OUTER JOIN). The joins that DuckDB has and the
  // subset lacks are kUnsupported; a join keyword without the rest is a syntax error, as in DuckDB.
  Expected<std::optional<JoinKeywords>> ParseJoinKeywords() {
    if (auto error = IncompleteJoin()) {
      return std::unexpected(std::move(*error));
    }
    const Token& token = Peek();
    const std::string keyword = KeywordOf(token);
    const auto take = [this](Connector connector, std::size_t words) {
      const SourceSpan first = Take().span;
      SourceSpan last = first;
      for (std::size_t i = 1; i < words; ++i) {
        last = Take().span;
      }
      return std::optional(JoinKeywords{.connector = connector, .span = Cover(first, last)});
    };
    if (keyword == "JOIN") {
      return take(Connector::kInner, 1);
    }
    if (keyword == "INNER" || keyword == "CROSS") {
      return take(keyword == "INNER" ? Connector::kInner : Connector::kCross, 2);
    }
    if (keyword == "LEFT") {
      return take(Connector::kLeft, PeekAt(1).IsKeyword("OUTER") ? 3 : 2);
    }
    if (keyword == "FULL") {
      return take(Connector::kFull, PeekAt(1).IsKeyword("OUTER") ? 3 : 2);
    }
    if (keyword == "RIGHT") {
      return Unsupported(token.span, "RIGHT JOIN is not supported");
    }
    if (keyword == "NATURAL") {
      return Unsupported(token.span, "NATURAL JOIN is not supported");
    }
    if (keyword == "OUTER") {
      return Syntax(token.span, "expected LEFT, RIGHT or FULL before OUTER");
    }
    return std::nullopt;
  }

  // A syntax error when the join keyword at the next token lacks the rest of its join, as in
  // DuckDB; std::nullopt otherwise, also when no join keyword is there. Within three tokens: the
  // JOIN of NATURAL LEFT OUTER JOIN is beyond them.
  std::optional<ParseError> IncompleteJoin() {
    const std::string keyword = KeywordOf(Peek());
    if (keyword == "INNER" || keyword == "CROSS") {
      return ExpectJoinAt(1, keyword);
    }
    if (keyword == "LEFT" || keyword == "RIGHT" || keyword == "FULL") {
      return PeekAt(1).IsKeyword("OUTER") ? ExpectJoinAt(2, keyword + " OUTER")
                                          : ExpectJoinAt(1, keyword);
    }
    if (keyword == "NATURAL") {
      return IncompleteJoinKind();
    }
    return std::nullopt;
  }

  // After NATURAL or ASOF at the next token: a syntax error unless a join of DuckDB's follows,
  // JOIN, or INNER, SEMI or ANTI and then JOIN, or LEFT, RIGHT or FULL and then JOIN or OUTER (the
  // JOIN after OUTER is beyond the three tokens).
  std::optional<ParseError> IncompleteJoinKind() {
    const std::string word = KeywordOf(Peek());
    const std::string kind = KeywordOf(PeekAt(1));
    if (kind == "JOIN") {
      return std::nullopt;
    }
    if (!Contains(kJoinKinds, kind)) {
      return ExpectJoinAt(1, word);
    }
    if ((kind == "LEFT" || kind == "RIGHT" || kind == "FULL") && PeekAt(2).IsKeyword("OUTER")) {
      return std::nullopt;
    }
    return ExpectJoinAt(2, word + " " + kind);
  }

  // A syntax error unless PeekAt(ahead) is JOIN; `after` names the words before it.
  std::optional<ParseError> ExpectJoinAt(std::size_t ahead, const std::string& after) {
    const Token& token = PeekAt(ahead);
    if (token.IsKeyword("JOIN")) {
      return std::nullopt;
    }
    return SyntaxError(token.span, "expected JOIN after " + after + ", found " + Describe(token));
  }

  // from_item: a table, a path or a derived table, then its alias. After an item a word of
  // kNotAnAlias is never an alias (ParseAlias).
  Expected<FromItem> ParseFromItem(Connector connector, SourceSpan connector_span) {
    auto source = ParseFromSource();
    if (!source) {
      return std::unexpected(std::move(source.error()));
    }
    FromItem item{.connector = connector,
                  .source = *std::move(source),
                  .alias = {},
                  .columns = {},
                  .on = {},
                  .connector_span = connector_span,
                  .alias_span = {},
                  .columns_span = {},
                  .on_span = {},
                  .span = {}};
    const TableRef* table = item.table();
    item.span = table != nullptr ? table->span : std::get<DerivedTable>(item.source).span;
    if (table != nullptr && table->kind == TableRef::Kind::kName &&
        Peek().kind == TokenKind::kDot) {
      return Unsupported(
          Peek().span,
          "qualified table names are not supported (quote file paths: 'dir/f.parquet')");
    }
    if (auto status = ParseAlias(item); !status) {
      return std::unexpected(std::move(status.error()));
    }
    return item;
  }

  // Whether PeekAt(ahead) starts a query that DuckDB takes in parentheses although it starts with
  // no SELECT or WITH: FROM and TABLE, which are reserved, and VALUES before '(' (elsewhere
  // values is a name: FROM (values JOIN u ON ...) is a join in parentheses).
  bool StartsOtherQuery(std::size_t ahead) {
    const std::string keyword = KeywordOf(PeekAt(ahead));
    return keyword == "FROM" || keyword == "TABLE" ||
           (keyword == "VALUES" && PeekAt(ahead + 1).kind == TokenKind::kLeftParen);
  }

  // Whether the token at `ahead` is a '(' that opens a nested query rather than a parenthesized
  // expression: only a *reserved* word can, which leaves SELECT, WITH, FROM and TABLE.
  //
  // The other words that start a query in parentheses in FROM -- VALUES and the PIVOT, SHOW,
  // SUMMARIZE and DESCRIBE family -- are names anywhere else (divergence D21), so an expression
  // may call them. Claiming them here would cost the canonical form its round trip, which has no
  // parentheses to spare: the unparser always parenthesizes a negation, so `-UNPIVOT(a)` prints as
  // `-(UNPIVOT(a))`, and reading that back as a nested query is a different statement.
  //
  // Unlike in FROM, a '(' right after it is no nested query either: `((a + 1))` is an expression in
  // two pairs of parentheses, and `((SELECT ...))` is the inner pair's subquery.
  bool OpensNestedQuery(std::size_t ahead) {
    if (PeekAt(ahead).kind != TokenKind::kLeftParen) {
      return false;
    }
    const std::string keyword = KeywordOf(PeekAt(ahead + 1));
    return IsReservedWordOf(keyword) &&
           (Contains(kSubqueryStarts, keyword) || keyword == "FROM" || keyword == "TABLE");
  }

  // A nested query in an expression, positioned at its '(': the node every subquery form holds.
  Expected<SubqueryExpr> ParseSubquery(SubqueryExpr::Kind kind, Context context) {
    const SourceSpan open = Peek().span;
    subquery_contexts_.push_back(context);
    auto nested = ParseNestedQuery();
    subquery_contexts_.pop_back();
    if (!nested) {
      return std::unexpected(std::move(nested.error()));
    }
    return SubqueryExpr{.kind = kind,
                        .query = std::move(nested->query),
                        .operand = std::nullopt,
                        .negated = false,
                        .op_span = open,
                        .span = nested->span};
  }

  // After `expr`, the first value of an IN list or an operand in parentheses: when `expr` is a bare
  // scalar subquery and a set operation (UNION, INTERSECT, EXCEPT) or a query's tail (ORDER, LIMIT,
  // OFFSET) is the next token, DuckDB reads the parentheses as a query whose first block is that
  // subquery (`a IN ((SELECT ...) UNION ALL SELECT ...)`, `a = ((SELECT ...) LIMIT 1)`). A block in
  // parentheses is kUnsupported at its '(', as where a query starts (NotAQuery); std::nullopt for
  // any other expression or next token, where only ')' or ',' is valid.
  std::optional<ParseError> ParenthesizedFirstBlock(const Expr& expr) {
    const auto* sub = std::get_if<SubqueryExpr>(&expr);
    if (sub == nullptr || sub->kind != SubqueryExpr::Kind::kScalar) {
      return std::nullopt;
    }
    const std::string keyword = KeywordOf(Peek());
    if (keyword != "UNION" && keyword != "INTERSECT" && keyword != "EXCEPT" && keyword != "ORDER" &&
        keyword != "LIMIT" && keyword != "OFFSET") {
      return std::nullopt;
    }
    return UnsupportedError(sub->op_span, kParenthesizedQuery);
  }

  Expected<FromSource> ParseFromSource() {
    const Token& token = Peek();
    switch (token.kind) {
      case TokenKind::kIdentifier:
      case TokenKind::kQuotedIdentifier: {
        const std::string keyword = KeywordOf(token);
        const Token& next = PeekAt(1);
        if (keyword == "LATERAL" && StartsLateralItem()) {
          return Unsupported(token.span, "LATERAL is not supported");
        }
        if (keyword == "ONLY" && StartsRelation(next)) {  // ONLY t; a table "only" otherwise
          return Unsupported(token.span, "ONLY is not supported");
        }
        if (next.kind == TokenKind::kLeftParen && IsFunctionName(token)) {
          return Unsupported(token.span, "table functions are not supported");
        }
        if (next.kind == TokenKind::kDot && Contains(kAliasKeywords, keyword)) {
          return ReservedQualifier(token.span, keyword);  // over.x, over.f(1)
        }
        if (IsReservedKeyword(keyword)) {
          return Syntax(token.span,
                        "expected a table name or a quoted file path, found keyword " + keyword);
        }
        const bool quoted = token.kind == TokenKind::kQuotedIdentifier;
        Token name = Take();
        return FromSource(TableRef{.kind = TableRef::Kind::kName,
                                   .name = std::move(name.text),
                                   .quoted = quoted,
                                   .span = name.span});
      }
      case TokenKind::kString: {
        Token path = Take();
        return FromSource(TableRef{.kind = TableRef::Kind::kPath,
                                   .name = std::move(path.text),
                                   .quoted = false,
                                   .span = path.span});
      }
      case TokenKind::kLeftParen: {
        if (!PeekAt(1).IsKeyword("PIVOT") &&
            (IsName(PeekAt(1)) || PeekAt(1).kind == TokenKind::kString) &&
            PeekAt(2).kind == TokenKind::kRightParen) {
          const SourceSpan open = Take().span;
          Token name = Take();
          const SourceSpan close = Take().span;
          return FromSource(TableRef{.kind = name.kind == TokenKind::kString
                                                 ? TableRef::Kind::kPath
                                                 : TableRef::Kind::kName,
                                     .name = std::move(name.text),
                                     .quoted = name.kind == TokenKind::kQuotedIdentifier,
                                     .span = Cover(open, close)});
        }
        // A query (a derived table: a query other than SELECT or WITH is unsupported at its first
        // token), else DuckDB's joins in parentheses, also in a second pair of them when a table
        // or a path follows both (FROM ((t JOIN u ON ...)); three tokens do not show whether
        // VALUES starts a query there, so it does). A table alone in them, or before a comma or
        // the end, is a syntax error, as in DuckDB; anything else after the table is taken for a
        // join (as far as three tokens tell), and so is a call (also of a word of
        // kFunctionKeywords), a qualified name (also one qualified by a word of kAliasKeywords)
        // and LATERAL before '(' or what may start a function's name.
        const Token& next = PeekAt(1);
        if (const Token& after = PeekAt(2);
            next.kind == TokenKind::kLeftParen && StartsRelation(after) &&
            !Contains(kSubqueryStarts, KeywordOf(after)) && KeywordOf(after) != "VALUES") {
          return Unsupported(token.span, "parenthesized joins in FROM are not supported");
        }
        if (next.kind == TokenKind::kLeftParen || Contains(kSubqueryStarts, KeywordOf(next)) ||
            StartsOtherQuery(1)) {
          // A derived table's query is no subquery expression's (decision 23).
          const bool outer = AggregateMayBeOuter();
          outer_aggregates_outside_ += outer ? 1 : 0;
          std::vector<Context> enclosing = std::exchange(subquery_contexts_, {});
          auto derived = ParseNestedQuery();
          subquery_contexts_ = std::move(enclosing);
          outer_aggregates_outside_ -= outer ? 1 : 0;
          if (!derived) {
            return std::unexpected(std::move(derived.error()));
          }
          return FromSource(*std::move(derived));
        }
        if (const Token& after = PeekAt(2);
            (IsFunctionName(next) && after.kind == TokenKind::kLeftParen) ||
            (IsQualifier(next) && after.kind == TokenKind::kDot) ||
            (next.IsKeyword("LATERAL") && (after.kind == TokenKind::kLeftParen ||
                                           IsFunctionName(after) || IsQualifier(after)))) {
          return Unsupported(token.span, "parenthesized joins in FROM are not supported");
        }
        if (next.kind != TokenKind::kString && !IsName(next)) {
          return Syntax(next.span,
                        "expected a table name, a quoted file path or a subquery after '(', "
                        "found " +
                            Describe(next));
        }
        if (const Token& after = PeekAt(2);
            after.kind == TokenKind::kRightParen || after.kind == TokenKind::kComma ||
            after.kind == TokenKind::kSemicolon || after.kind == TokenKind::kEnd) {
          return Syntax(after.span,
                        "expected a join after the table in parentheses, found " + Describe(after));
        }
        return Unsupported(token.span, "parenthesized joins in FROM are not supported");
      }
      default:
        return Syntax(token.span,
                      "expected a table name or a quoted file path, found " + Describe(token));
    }
  }

  // Whether the LATERAL at the next token starts one of DuckDB's LATERAL items, a subquery or a
  // table function, as far as three tokens tell: of LATERAL s.f(1) they show the name's first dot
  // (also after a word of kAliasKeywords: LATERAL over.f(1)).
  bool StartsLateralItem() {
    const Token& next = PeekAt(1);
    if (next.kind == TokenKind::kLeftParen) {
      return true;
    }
    const TokenKind after = PeekAt(2).kind;
    return (IsFunctionName(next) && after == TokenKind::kLeftParen) ||
           (IsQualifier(next) && after == TokenKind::kDot);
  }

  // [AS] alias after a FROM item's source, and what may not follow it: a word of kNotAnAlias is
  // never an alias, and after the alias a column alias list follows only a derived table's (DuckDB
  // takes one after a table too, which is unsupported).
  Status ParseAlias(FromItem& item) {
    const After after = item.table() != nullptr ? After::kItem : After::kDerivedTable;
    const Token& token = Peek();
    if (token.IsKeyword("AS")) {
      const SourceSpan as = Take().span;
      const Token& name = Peek();
      if (name.IsKeyword("B") && PeekAt(1).kind == TokenKind::kString) {
        return Unsupported(name.span,
                           "bit-string aliases are not supported; use a quoted identifier");
      }
      if (name.kind == TokenKind::kString && name.text.empty()) {  // DuckDB allows it
        return Unsupported(name.span, "an empty table alias ('') is not supported");
      }
      // DuckDB also takes an escape string (E'x') or a dollar-quoted string ($$x$$, $tag$x$tag$) as
      // the alias here. $1, $x and the other prefixes (B'1', N'x') stay syntax errors, as in
      // DuckDB.
      switch (PrefixedStringAt()) {
        case PrefixedString::kEscape:
          return Unsupported(name.span, "prefixed strings (E'...') are not supported");
        case PrefixedString::kDollarQuoted:
          return Unsupported(name.span, "dollar-quoted strings are not supported");
        case PrefixedString::kNone:
          break;
      }
      if (!IsTableAlias(name, /*after_as=*/true)) {
        if (const NotAnAlias* word = FindNotAnAlias(name)) {
          return Syntax(name.span, NotAnAliasMessage(*word));
        }
        return Syntax(name.span, "expected a table alias after AS, found " + Describe(name));
      }
      SetAlias(item, as);
    } else if (const NotAnAlias* word = FindNotAnAlias(token)) {
      if (auto error = Meaning(*word, after)) {
        return std::unexpected(std::move(*error));
      }
      return Syntax(token.span, NotAnAliasMessage(*word));
    } else if (IsTableAlias(token, /*after_as=*/false)) {
      SetAlias(item, token.span);
    } else {
      return {};
    }
    if (Peek().kind == TokenKind::kLeftParen) {
      if (after == After::kItem) {
        return Unsupported(Peek().span, "column alias lists (t AS a(x, y)) are not supported");
      }
      if (auto status = ParseColumnAliases(item.columns, item.columns_span); !status) {
        return status;
      }
      item.span = Cover(item.span, item.columns_span);
    }
    if (const NotAnAlias* word = FindNotAnAlias(Peek())) {
      if (auto error = Meaning(*word, after)) {
        return std::unexpected(std::move(*error));
      }
    }
    return {};
  }

  static std::string NotAnAliasMessage(const NotAnAlias& word) {
    return "a table alias cannot be the keyword " + std::string(word.keyword) +
           "; write it as a quoted identifier";
  }

  // Takes the alias at the next token: its spans run from `begin` (AS or the alias itself).
  void SetAlias(FromItem& item, SourceSpan begin) {
    Token alias = Take();
    item.alias = std::move(alias.text);
    item.alias_span = Cover(begin, alias.span);
    item.span = Cover(item.span, alias.span);
  }

  // Where a word of kNotAnAlias stands: after a FROM item that is a table or a path, after a
  // derived table (with its alias and column alias list, if any), or after an ON condition.
  enum class After : std::uint8_t { kItem, kDerivedTable, kOn };

  // kUnsupported when the word of kNotAnAlias at the next token has its DuckDB meaning there (after
  // a FROM item, or after an ON condition), told by the tokens after it; std::nullopt otherwise.
  std::optional<ParseError> Meaning(const NotAnAlias& word, After after) {
    if ((after == After::kOn && !word.after_on) ||
        (after == After::kDerivedTable && word.tables_only)) {
      return std::nullopt;
    }
    const Token& next = PeekAt(1);
    bool means = false;
    switch (word.follows) {
      case Follows::kNothing:
        break;
      case Follows::kJoin:
        means = next.IsKeyword("JOIN");
        break;
      case Follows::kAsofJoin:
        means = !IncompleteJoinKind().has_value();
        break;
      case Follows::kParen:
        means = next.kind == TokenKind::kLeftParen;
        break;
      case Follows::kUnpivot:
        means = next.kind == TokenKind::kLeftParen || next.IsKeyword("INCLUDE") ||
                next.IsKeyword("EXCLUDE");
        break;
      case Follows::kSample:
        means = next.kind == TokenKind::kInteger || next.kind == TokenKind::kDecimal ||
                next.kind == TokenKind::kLeftParen ||
                (IsName(next) && PeekAt(2).kind == TokenKind::kLeftParen);
        break;
    }
    if (!means) {
      return std::nullopt;
    }
    return UnsupportedError(Peek().span, word.construct);
  }

  // ON and its condition, after the item of an [INNER] JOIN or a LEFT JOIN, split at its top-level
  // AND chain like WHERE.
  Status ParseOn(FromItem& item) {
    const Token& token = Peek();
    if (!token.IsKeyword("ON")) {
      if (token.IsKeyword("USING")) {
        return Unsupported(token.span,
                           "JOIN ... USING is not supported (write the condition with ON)");
      }
      if (Contains(kJoinStarts, KeywordOf(token))) {
        const SourceSpan join = token.span;
        if (auto error = IncompleteJoin()) {  // not a join after all: a syntax error, as in DuckDB
          return std::unexpected(std::move(*error));
        }
        return Unsupported(join,
                           "nested joins (a JOIN before the ON of an earlier JOIN) are not "
                           "supported");
      }
      return Syntax(token.span, "expected ON after the JOIN at offset " +
                                    std::to_string(item.connector_span.offset) + ", found " +
                                    Describe(token));
    }
    const std::size_t begin = Take().span.offset;
    if (auto status = ParseConjuncts(Context::kOn, item.on); !status) {
      return status;
    }
    item.on_span = SourceSpan{.offset = begin, .length = last_end_ - begin};
    if (const NotAnAlias* word = FindNotAnAlias(Peek())) {
      if (auto error = Meaning(*word, After::kOn)) {
        return std::unexpected(std::move(*error));
      }
    }
    return {};
  }

  // GROUP BY item (',' item)*, positioned at GROUP. An item is an expression or, in grouping-set
  // syntax (ADR 0038), an element; when any item is one, the whole list is stmt.grouping.
  Status ParseGroupBy(SelectStatement& stmt) {
    const std::size_t begin = Take().span.offset;
    if (!Peek().IsKeyword("BY")) {
      return Syntax(Peek().span, "expected BY after GROUP, found " + Describe(Peek()));
    }
    Take();
    if (Peek().IsKeyword("ALL")) {
      if (PeekAt(1).kind == TokenKind::kComma) {  // DuckDB's grammar has no list after ALL
        return Syntax(PeekAt(1).span, "expected the end of GROUP BY ALL, found ','");
      }
      return Unsupported(Peek().span, "GROUP BY ALL is not supported");
    }
    std::vector<GroupingElement> items;
    bool sets = false;
    while (true) {
      auto item = ParseGroupingElement(ElementPlace::kList);
      if (!item) {
        return std::unexpected(std::move(item.error()));
      }
      sets = sets || item->kind != GroupingElement::Kind::kExpr;
      items.push_back(*std::move(item));
      if (Peek().kind != TokenKind::kComma) {
        break;
      }
      const SourceSpan comma = Take().span;
      if (EndsList(Peek())) {
        return Unsupported(comma, "a trailing comma in GROUP BY is not supported");
      }
    }
    if (sets) {
      stmt.grouping = std::move(items);
    } else {
      for (GroupingElement& item : items) {
        stmt.group_by.push_back(std::move(item.exprs.front()));
      }
    }
    stmt.group_by_span = SourceSpan{.offset = begin, .length = last_end_ - begin};
    return {};
  }

  // Where a grouping element stands: the GROUP BY list, inside GROUPING SETS, or inside ROLLUP or
  // CUBE, which take expressions and composites only.
  enum class ElementPlace : std::uint8_t { kList, kSets, kRollup };

  Expected<GroupingElement> ParseGroupingElement(ElementPlace place) {
    const Token& first = Peek();
    if (place != ElementPlace::kRollup) {
      // ROLLUP and CUBE are names but before '(' (a column `cube` stays one), as in DuckDB.
      const bool paren = PeekAt(1).kind == TokenKind::kLeftParen;
      if (first.IsKeyword("ROLLUP") && paren) {
        return ParseGroupingContainer(GroupingElement::Kind::kRollup);
      }
      if (first.IsKeyword("CUBE") && paren) {
        return ParseGroupingContainer(GroupingElement::Kind::kCube);
      }
      if (first.IsKeyword("GROUPING") && PeekAt(1).IsKeyword("SETS")) {
        return ParseGroupingContainer(GroupingElement::Kind::kSets);
      }
    }
    if (first.kind == TokenKind::kLeftParen && !OpensNestedQuery(0)) {
      const std::size_t depth = depth_;
      const std::size_t outer_peak = peak_;
      auto result = ParseParenthesizedElement(place);
      depth_ = depth;
      peak_ = std::max(outer_peak, peak_);
      return result;
    }
    auto expr = ParseExpr(Context::kGroupBy);
    if (!expr) {
      return std::unexpected(std::move(expr.error()));
    }
    const SourceSpan span = expr->span();
    std::vector<Expr> exprs;
    exprs.push_back(*std::move(expr));
    return GroupingElement{.kind = GroupingElement::Kind::kExpr,
                           .exprs = std::move(exprs),
                           .elements = {},
                           .span = span};
  }

  // '(' at a grouping element, one level down as any parenthesis: the empty set `()` (inside
  // ROLLUP or CUBE too in DuckDB 2.0), a composite `(a, b)`, or an expression whose
  // first operand is parenthesized, `(a)` or `(a) + 1`, which the operators after the ')' extend
  // as they extend a parenthesized prefix.
  Expected<GroupingElement> ParseParenthesizedElement(ElementPlace /*place*/) {
    if (auto error = Deeper(); error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    peak_ = depth_;
    const SourceSpan open = Take().span;
    if (Peek().kind == TokenKind::kRightParen) {
      const SourceSpan close = Take().span;
      return GroupingElement{.kind = GroupingElement::Kind::kEmpty,
                             .exprs = {},
                             .elements = {},
                             .span = Cover(open, close)};
    }
    auto first = ParseExpr(Context::kGroupBy);
    if (!first) {
      return std::unexpected(std::move(first.error()));
    }
    if (auto error = ParenthesizedFirstBlock(*first); error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    const auto closing = [&] -> Status {
      if (Peek().kind != TokenKind::kRightParen) {
        return Syntax(Peek().span, "expected ) to close the ( at offset " +
                                       std::to_string(open.offset) + ", found " + Describe(Peek()));
      }
      return {};
    };
    if (Peek().kind == TokenKind::kComma) {
      const SourceSpan comma = Peek().span;
      std::vector<Expr> exprs;
      exprs.push_back(*std::move(first));
      while (Peek().kind == TokenKind::kComma) {
        Take();
        auto next = ParseExpr(Context::kGroupBy);
        if (!next) {
          return std::unexpected(std::move(next.error()));
        }
        exprs.push_back(*std::move(next));
      }
      if (auto status = closing(); !status) {
        return std::unexpected(std::move(status.error()));
      }
      const SourceSpan close = Take().span;
      // An operator or a cast after a composite makes it a row value, as in an expression.
      if (UnsupportedOperator().has_value() || InfixPrecedence() != 0) {
        return Unsupported(comma, "row values ((a, b)) are not supported");
      }
      return GroupingElement{.kind = GroupingElement::Kind::kRow,
                             .exprs = std::move(exprs),
                             .elements = {},
                             .span = Cover(open, close)};
    }
    if (auto status = closing(); !status) {
      return std::unexpected(std::move(status.error()));
    }
    Take();
    // The rest of an expression whose first operand is `(first)`: its casts, then its operators.
    auto operand = ParseCasts(open.offset, *std::move(first));
    if (!operand) {
      return std::unexpected(std::move(operand.error()));
    }
    auto expr = ParseInfixLoop(Context::kGroupBy, kOrPrecedence, *std::move(operand));
    if (!expr) {
      return std::unexpected(std::move(expr.error()));
    }
    std::vector<Expr> exprs;
    exprs.push_back(*std::move(expr));
    return GroupingElement{
        .kind = GroupingElement::Kind::kExpr,
        .exprs = std::move(exprs),
        .elements = {},
        .span = SourceSpan{.offset = open.offset, .length = last_end_ - open.offset}};
  }

  // ROLLUP (...), CUBE (...) or GROUPING SETS (...), positioned at its keyword, one level down: at
  // least one element, as in DuckDB, whose grammar has no empty list.
  Expected<GroupingElement> ParseGroupingContainer(GroupingElement::Kind kind) {
    const std::size_t depth = depth_;
    const std::size_t outer_peak = peak_;
    auto result = ParseGroupingContainerAtDepth(kind);
    depth_ = depth;
    peak_ = std::max(outer_peak, peak_);
    return result;
  }

  static std::string_view ContainerName(GroupingElement::Kind kind) {
    switch (kind) {
      case GroupingElement::Kind::kRollup:
        return "ROLLUP";
      case GroupingElement::Kind::kCube:
        return "CUBE";
      default:
        return "GROUPING SETS";
    }
  }

  Expected<GroupingElement> ParseGroupingContainerAtDepth(GroupingElement::Kind kind) {
    if (auto error = Deeper(); error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    peak_ = depth_;
    const SourceSpan keyword = Take().span;
    if (kind == GroupingElement::Kind::kSets) {
      Take();  // SETS
    }
    const std::string_view name = ContainerName(kind);
    if (Peek().kind != TokenKind::kLeftParen) {
      return Syntax(Peek().span,
                    std::format("expected ( after {}, found {}", name, Describe(Peek())));
    }
    Take();
    std::vector<GroupingElement> elements;
    while (true) {
      if (Peek().kind == TokenKind::kRightParen) {
        return Syntax(Peek().span, std::format("expected an element in {} (...), found ')'", name));
      }
      auto element = ParseGroupingElement(
          kind == GroupingElement::Kind::kSets ? ElementPlace::kSets : ElementPlace::kRollup);
      if (!element) {
        return std::unexpected(std::move(element.error()));
      }
      elements.push_back(*std::move(element));
      if (Peek().kind != TokenKind::kComma) {
        break;
      }
      const SourceSpan comma = Take().span;
      if (Peek().kind == TokenKind::kRightParen) {  // DuckDB accepts it; GROUP BY's own is refused
        return Unsupported(comma,
                           std::format("a trailing comma in {} (...) is not supported", name));
      }
    }
    if (Peek().kind != TokenKind::kRightParen) {
      return Syntax(Peek().span,
                    std::format("expected ) to close {} (, found {}", name, Describe(Peek())));
    }
    const SourceSpan close = Take().span;
    return GroupingElement{
        .kind = kind, .exprs = {}, .elements = std::move(elements), .span = Cover(keyword, close)};
  }

  // ORDER BY order_item (',' order_item)*, positioned at ORDER.
  Status ParseOrderBy(SelectStatement& stmt) {
    const std::size_t begin = Take().span.offset;
    if (!Peek().IsKeyword("BY")) {
      return Syntax(Peek().span, "expected BY after ORDER, found " + Describe(Peek()));
    }
    Take();
    if (Peek().IsKeyword("ALL")) {
      return Unsupported(Peek().span, "ORDER BY ALL is not supported");
    }
    while (true) {
      auto item = ParseOrderItem();
      if (!item) {
        return std::unexpected(std::move(item.error()));
      }
      stmt.order_by.push_back(std::move(*item));
      if (Peek().kind != TokenKind::kComma) {
        break;
      }
      const SourceSpan comma = Take().span;
      if (EndsList(Peek())) {
        return Unsupported(comma, "a trailing comma in ORDER BY is not supported");
      }
    }
    stmt.order_by_span = SourceSpan{.offset = begin, .length = last_end_ - begin};
    return {};
  }

  Expected<OrderItem> ParseOrderItem() {
    auto expr = ParseExpr(Context::kOrderBy);
    if (!expr) {
      return std::unexpected(std::move(expr.error()));
    }
    OrderItem item{.expr = *std::move(expr), .descending = false, .nulls = {}, .span = {}};
    item.span = item.expr.span();
    if (Peek().IsKeyword("USING")) {  // PostgreSQL's ORDER BY a USING <
      return Unsupported(Peek().span, "ORDER BY ... USING is not supported");
    }
    const bool asc = Peek().IsKeyword("ASC");
    if (asc || Peek().IsKeyword("DESC")) {
      item.descending = !asc;
      item.span = Cover(item.span, Take().span);
    }
    if (Peek().IsKeyword("NULLS")) {
      const Token& which = PeekAt(1);
      if (which.IsKeyword("FIRST")) {
        item.nulls = NullsOrder::kFirst;
      } else if (which.IsKeyword("LAST")) {
        item.nulls = NullsOrder::kLast;
      } else {
        return Syntax(which.span, "expected FIRST or LAST after NULLS, found " + Describe(which));
      }
      Take();
      item.span = Cover(item.span, Take().span);
    }
    return item;
  }
  // The integer after LIMIT or OFFSET (`clause`).
  Expected<std::int64_t> ParseLimit(std::string_view clause) {
    const std::string name(clause);
    const Token& token = Peek();
    if (token.kind == TokenKind::kInteger) {
      Token digits = Take();
      std::int64_t value = 0;
      const char* first = digits.text.data();
      const char* last = first + digits.text.size();
      const auto [ptr, ec] = std::from_chars(first, last, value);
      if (ec != std::errc() || ptr != last) {
        return Syntax(digits.span, name + " " + Clip(digits.text) +
                                       " is out of range (the maximum is 9223372036854775807)");
      }
      const Token& next = Peek();
      if (next.kind == TokenKind::kPercent || next.IsKeyword("PERCENT")) {
        return Unsupported(next.span, name + " with a percentage is not supported");
      }
      if (next.kind == TokenKind::kPlus || next.kind == TokenKind::kMinus ||
          next.kind == TokenKind::kStar || next.kind == TokenKind::kSlash ||
          next.kind == TokenKind::kDoubleColon ||
          (next.kind == TokenKind::kOperator && next.text == "//")) {
        return Unsupported(next.span,
                           name + " expressions are not supported (" + name + " takes an integer)");
      }
      if (auto error = UnsupportedOperator(); error.has_value()) {
        return std::unexpected(std::move(*error));
      }
      if (clause == "LIMIT" && Peek().kind == TokenKind::kComma) {
        return Unsupported(Peek().span, "LIMIT with an offset (LIMIT n, m) is not supported");
      }
      // SQL:2008's OFFSET n ROW[S], which DuckDB answers, next to a LIMIT too (DuckDB's syntax
      // error is LIMIT n ROW[S]).
      if (clause == "OFFSET" && (Peek().IsKeyword("ROW") || Peek().IsKeyword("ROWS"))) {
        return Unsupported(Peek().span, "OFFSET with ROW or ROWS (OFFSET n ROWS) is not supported");
      }
      return value;
    }
    const std::string keyword = KeywordOf(token);
    if (keyword == "ALL") {
      return Unsupported(token.span, name + " ALL is not supported");
    }
    if (token.kind == TokenKind::kMinus) {
      return Syntax(token.span, name + " must not be negative");
    }
    if (token.kind == TokenKind::kDecimal) {  // PostgreSQL and DuckDB round it
      return Unsupported(token.span, "non-integer " + name + " values are not supported");
    }
    if (auto construct = Find(kUnsupportedOperandKeywords, keyword); construct.has_value()) {
      return Unsupported(token.span, *construct);
    }
    switch (token.kind) {
      case TokenKind::kLeftParen:
      case TokenKind::kPlus:
      case TokenKind::kString:
      case TokenKind::kOperator:
      case TokenKind::kParameter:
      case TokenKind::kLeftBracket:
      case TokenKind::kLeftBrace:
        return Unsupported(token.span,
                           name + " expressions are not supported (" + name + " takes an integer)");
      default:
        break;
    }
    // A call or a typed literal, also of a quoted or a qualified name of at most three parts
    // (abs(5), "abs"(5), main.abs(5), system.main.abs(5), main.left('5', 1), integer '5',
    // "integer" E'5', main.integer $$5$$, and E'5' itself). A column (LIMIT a, LIMIT t.a,
    // LIMIT a.b.c), which DuckDB refuses when it binds, stays a syntax error, and so does a call
    // or a typed literal of a longer name (a.b.c.d(1), a.b.c.d '5'), which DuckDB does not parse.
    constexpr std::size_t kMaxNameParts = 3;  // catalog.schema.name
    const SourceSpan first = token.span;
    const std::string found = Describe(token);
    SourceSpan span = first;
    std::size_t parts = 1;
    if (IsName(token)) {
      // What follows a qualified name is beyond the three tokens of lookahead: take each part
      // before a dot and the dot first. A part after a dot may be a reserved word, as in
      // ParseQualifiedColumn.
      while (PeekAt(1).kind == TokenKind::kDot &&
             (PeekAt(2).kind == TokenKind::kIdentifier ||
              PeekAt(2).kind == TokenKind::kQuotedIdentifier)) {
        Take();
        Take();
        ++parts;
      }
    }
    const Token& head = Peek();  // the name, or its last part
    if (parts > 1) {
      if (IsStringPrefix(head, PeekAt(1))) {  // main.E'5': a string after the dot
        return Syntax(Cover(head.span, PeekAt(1).span),
                      "expected a name after '.', found " + Describe(PeekAt(1)));
      }
      span = Cover(first, head.span);
    }
    const bool call =
        (head.kind == TokenKind::kIdentifier || head.kind == TokenKind::kQuotedIdentifier) &&
        PeekAt(1).kind == TokenKind::kLeftParen;
    const bool typed_literal = IsName(head) && (PeekAt(1).kind == TokenKind::kString ||
                                                PrefixedStringAt(1) != PrefixedString::kNone);
    if ((call || typed_literal) && parts <= kMaxNameParts) {
      return Unsupported(span,
                         name + " expressions are not supported (" + name + " takes an integer)");
    }
    return Syntax(first, "expected a non-negative integer after " + name + ", found " + found);
  }

  // The end of a query: the end of the statement, after an optional ';' (kStatement), or the ')'
  // of a nested query, which is left for the caller (kParenthesis). A clause of
  // kUnsupportedClauses there is unsupported; anything else is a syntax error that names what may
  // still come -- the rest of `block`, the query's last block, a UNION ALL, and the rest of
  // `query`'s ORDER BY, LIMIT and OFFSET.
  Status ParseBlockEnd(const SelectStatement* block, const SelectStatement& query, BlockEnd end) {
    static_assert(kSelectStatementFields == 21, "revisit this walk");
    const Token& token = Peek();
    if (end == BlockEnd::kParenthesis && token.kind == TokenKind::kRightParen) {
      return {};
    }
    if (end == BlockEnd::kStatement && token.kind == TokenKind::kEnd) {
      return {};
    }
    if (end == BlockEnd::kStatement && token.kind == TokenKind::kSemicolon) {
      Take();
      if (Peek().kind != TokenKind::kEnd) {
        return Unsupported(Peek().span, "multiple statements are not supported");
      }
      return {};
    }
    const std::string keyword = KeywordOf(token);
    if (auto construct = Find(kUnsupportedClauses, keyword); construct.has_value()) {
      return Unsupported(token.span, *construct);
    }
    // A block's set operator is taken before its ORDER BY (ParseQuery), so one here follows the
    // tail: a syntax error, as in DuckDB.
    if (IsSetOperator(token)) {
      return Syntax(token.span, "unexpected " + keyword +
                                    " after ORDER BY, LIMIT or OFFSET; those come after the last "
                                    "query of a compound and apply to all of it, and a query with "
                                    "its own goes in parentheses");
    }
    // The clauses that could still follow, in grammar order: a set operator follows any primary
    // before the query's ORDER BY, LIMIT and OFFSET, and a block's clauses only its open block.
    const bool ordered_or_later =
        !query.order_by.empty() || query.limit.has_value() || query.offset.has_value();
    const bool grouped_or_later = block == nullptr || !block->group_by.empty() ||
                                  !block->grouping.empty() || !block->having.empty() ||
                                  ordered_or_later;
    std::vector<std::string_view> next;
    if (!grouped_or_later) {
      next.emplace_back(block->where.empty() ? "WHERE" : "AND");
      next.emplace_back("GROUP BY");
    }
    if (!ordered_or_later) {
      if (block != nullptr) {
        next.emplace_back(block->having.empty() ? "HAVING" : "AND");
      }
      next.emplace_back("UNION, INTERSECT, EXCEPT");
      next.emplace_back("ORDER BY");
    }
    if (!query.limit.has_value()) {
      next.emplace_back("LIMIT");
    }
    if (!query.offset.has_value()) {
      next.emplace_back("OFFSET");
    }
    std::string expected = "expected ";
    for (const std::string_view clause : next) {
      expected += std::string(clause) + ", ";
    }
    if (!next.empty()) {
      expected.replace(expected.size() - 2, 2, " or ");
    }
    expected += end == BlockEnd::kStatement ? "the end of the query" : "')'";
    return Syntax(token.span, "unexpected " + Describe(token) + "; " + expected);
  }

  // Lazily lexed lookahead. A lexer error becomes a kEnd token at the error offset (and is reported
  // by Run()). std::deque keeps references to buffered tokens valid while more are appended.
  const Token& PeekAt(std::size_t ahead) {
    while (tokens_.size() <= ahead && (tokens_.empty() || tokens_.back().kind != TokenKind::kEnd)) {
      auto next = lexer_.Next();
      if (next) {
        tokens_.push_back(std::move(*next));
      } else {
        const SourceSpan at{.offset = next.error().span.offset, .length = 0};
        lex_error_ = std::move(next.error());
        tokens_.push_back(Token{.kind = TokenKind::kEnd, .text = {}, .span = at});
      }
    }
    const Token& token = ahead < tokens_.size() ? tokens_[ahead] : tokens_.back();
    if (token.kind == TokenKind::kEnd && lookahead_error_) {
      lex_error_ = std::exchange(lookahead_error_, std::nullopt);
    }
    return token;
  }

  const Token& Peek() { return PeekAt(0); }

  // Consumes the next token (kEnd is never consumed). Invalidates references returned by Peek().
  Token Take() {
    const Token& front = Peek();
    if (front.kind == TokenKind::kEnd) {
      return front;
    }
    Token token = std::move(tokens_.front());
    tokens_.pop_front();
    last_end_ = token.span.offset + token.span.length;
    if (token.kind == TokenKind::kLeftParen) {
      ++open_parens_;
    } else if (token.kind == TokenKind::kRightParen && open_parens_ > 0) {
      --open_parens_;
    }
    return token;
  }

  // Whether some open subquery expression stands in a HAVING, a select list or an ORDER BY, where
  // an aggregate in its WHERE or ON may be an enclosing block's (ADR 0041's decision 23).
  [[nodiscard]] bool AggregateMayBeOuter() const {
    return std::ranges::any_of(subquery_contexts_, [](Context c) {
      return c == Context::kHaving || c == Context::kSelect || c == Context::kOrderBy;
    });
  }

  // Classify a call before parsing its arguments: window arguments may themselves contain
  // ordinary aggregates. Only balanced parentheses and the conventional modifiers are scanned.
  bool CallHasWindow() {
    const bool had_error = lex_error_.has_value();
    const bool result = LookAheadForWindow();
    if (!had_error && lex_error_) {
      // Classification must not replace an earlier argument error with a later lexer error.
      // Keep the error with its buffered end token so actual consumption still reports it.
      lookahead_error_ = std::exchange(lex_error_, std::nullopt);
      return false;
    }
    return result;
  }

  bool LookAheadForWindow() {
    std::size_t ahead = 1;
    const auto skip_parens = [&] {
      std::size_t open = 0;
      do {
        const Token& token = PeekAt(ahead++);
        if (token.kind == TokenKind::kEnd) {
          return false;
        }
        if (token.kind == TokenKind::kLeftParen) {
          ++open;
        }
        if (token.kind == TokenKind::kRightParen) {
          --open;
        }
      } while (open != 0);
      return true;
    };
    if (!skip_parens()) {
      return false;
    }
    if (PeekAt(ahead).IsKeyword("FILTER") && PeekAt(ahead + 1).kind == TokenKind::kLeftParen) {
      ++ahead;
      if (!skip_parens()) {
        return false;
      }
    }
    if (PeekAt(ahead).IsKeyword("FROM") &&
        (PeekAt(ahead + 1).IsKeyword("FIRST") || PeekAt(ahead + 1).IsKeyword("LAST"))) {
      ahead += 2;
    }
    if ((PeekAt(ahead).IsKeyword("RESPECT") || PeekAt(ahead).IsKeyword("IGNORE")) &&
        PeekAt(ahead + 1).IsKeyword("NULLS")) {
      ahead += 2;
    }
    return PeekAt(ahead).IsKeyword("OVER");
  }

  Lexer lexer_;
  std::deque<Token> tokens_;
  std::optional<ParseError> lex_error_;
  std::optional<ParseError> lookahead_error_;
  std::size_t last_end_ = 0;
  std::size_t open_parens_ = 0;  // '(' consumed minus ')' consumed
  std::size_t depth_ = 0;        // levels of the nested queries and the expression being parsed
  std::size_t peak_ = 0;  // the deepest level reached, with the levels the canonical form adds
  // The clause each open subquery expression stands in, outermost first (ADR 0041's decision 23).
  std::vector<Context> subquery_contexts_;
  // How many derived tables and CTE bodies being parsed stand inside a subquery in HAVING, the
  // select list or ORDER BY (AggregateMayBeOuter).
  std::size_t outer_aggregates_outside_ = 0;
  bool minus_operand_ = false;  // the next prefix is a unary minus's operand, which -(x) wraps
  BlockEnd block_end_ = BlockEnd::kStatement;  // where the block being parsed ends
};

}  // namespace

std::expected<SelectStatement, ParseError> Parse(std::string_view text) {
  return Parser(text).Run();
}

bool IsReservedWord(std::string_view word) {
  if (word.size() > kMaxKeywordLength) {
    return false;  // also keeps KeywordOf from copying long names
  }
  const Token token{.kind = TokenKind::kIdentifier, .text = std::string(word), .span = {}};
  return IsReservedKeyword(KeywordOf(token));
}

}  // namespace antb1::sql
