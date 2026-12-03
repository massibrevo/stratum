#include "sql/ast.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

#include "io/numeric.hpp"
#include "stratum/error.hpp"

namespace stratum::detail {
namespace {

constexpr std::size_t max_tokens = 100000;
constexpr std::size_t max_depth = 96;
constexpr std::size_t max_sources = 16;
constexpr std::size_t max_query_depth = 16;
constexpr std::size_t max_common_tables = 32;

enum class TokenKind { word, identifier, string, number, symbol, end };

struct Token {
    TokenKind kind;
    std::string text;
    std::size_t offset;
};

[[noreturn]] void syntax(std::size_t offset, std::string_view message) {
    throw Error(ErrorCode::sql_syntax,
                "SQL at byte " + std::to_string(offset + 1) + ": " + std::string(message));
}

bool digit(char value) { return value >= '0' && value <= '9'; }
bool letter(char value) {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || value == '_';
}

std::vector<Token> lex(std::string_view input) {
    if (input.size() > max_sql_bytes) {
        syntax(0, "statement exceeds 1 MiB");
    }
    std::vector<Token> tokens;
    for (std::size_t pos = 0; pos < input.size();) {
        const auto start = pos;
        const auto ch = input[pos++];
        const auto next = [&]() { return pos < input.size() ? input[pos] : '\0'; };
        if (ch == ' ' || ch == '\r' || ch == '\n' || ch == '\t') {
            continue;
        }
        if (ch == '-' && next() == '-') {
            while (pos < input.size() && input[pos] != '\n') {
                ++pos;
            }
            continue;
        }
        if (ch == '/' && next() == '*') {
            const auto end = input.find("*/", pos + 1);
            if (end == std::string_view::npos) {
                syntax(start, "unterminated block comment");
            }
            pos = end + 2;
            continue;
        }
        if (tokens.size() >= max_tokens) {
            syntax(start, "statement has too many tokens");
        }
        if (ch == '\'' || ch == '"') {
            std::string value;
            bool closed = false;
            while (pos < input.size()) {
                const auto byte = input[pos++];
                if (byte == ch) {
                    if (next() != ch) {
                        closed = true;
                        break;
                    }
                    ++pos;
                }
                value.push_back(byte);
            }
            if (!closed || (ch == '"' && value.empty())) {
                syntax(start, closed ? "empty quoted identifier" : "unterminated quoted value");
            }
            tokens.push_back(
                {ch == '\'' ? TokenKind::string : TokenKind::identifier, std::move(value), start});
        } else if (letter(ch)) {
            while (letter(next()) || digit(next())) {
                ++pos;
            }
            std::string value(input.substr(start, pos - start));
            for (auto& byte : value) {
                if (byte >= 'A' && byte <= 'Z') {
                    byte = static_cast<char>(byte + ('a' - 'A'));
                }
            }
            tokens.push_back({TokenKind::word, std::move(value), start});
        } else if (digit(ch) || (ch == '.' && digit(next()))) {
            while (digit(next())) {
                ++pos;
            }
            if (ch != '.' && next() == '.') {
                ++pos;
                while (digit(next())) {
                    ++pos;
                }
            }
            if (next() == 'e' || next() == 'E') {
                ++pos;
                if (next() == '+' || next() == '-') {
                    ++pos;
                }
                if (!digit(next())) {
                    syntax(start, "expected digits in numeric exponent");
                }
                while (digit(next())) {
                    ++pos;
                }
            }
            tokens.push_back(
                {TokenKind::number, std::string(input.substr(start, pos - start)), start});
        } else {
            const auto pair = input.substr(start, 2);
            if (pair == "<=" || pair == ">=" || pair == "<>" || pair == "!=" || pair == "||" ||
                pair == "::") {
                ++pos;
            } else if (std::string_view("(),.;+-*/%=<>[]").find(ch) == std::string_view::npos) {
                syntax(start, "unexpected character");
            }
            tokens.push_back(
                {TokenKind::symbol, std::string(input.substr(start, pos - start)), start});
        }
    }
    tokens.push_back({TokenKind::end, "", input.size()});
    return tokens;
}

Expr make_expr(ExprKind kind, std::size_t offset, std::string text = {},
               std::vector<Expr> args = {}) {
    Expr result;
    result.kind = kind;
    result.offset = offset;
    result.text = std::move(text);
    result.args = std::move(args);
    for (const auto& arg : result.args) {
        result.depth = std::max(result.depth, arg.depth + 1);
    }
    if (result.depth > max_depth) {
        syntax(offset, "expression is too deeply nested");
    }
    return result;
}

bool clause(const Token& token) {
    if (token.kind != TokenKind::word) {
        return false;
    }
    constexpr std::array words{"from",      "where",       "group",  "having",    "order",  "limit",
                               "offset",    "join",        "inner",  "left",      "right",  "full",
                               "cross",     "on",          "union",  "intersect", "except", "as",
                               "returning", "approximate", "qualify"};
    return std::ranges::find(words, token.text) != words.end();
}

int precedence(const Token& token) {
    if (token.kind == TokenKind::word) {
        if (token.text == "or")
            return 1;
        if (token.text == "and")
            return 2;
        if (token.text == "is" || token.text == "like" || token.text == "in" ||
            token.text == "between")
            return 4;
    }
    if (token.kind == TokenKind::symbol) {
        if (token.text == "=" || token.text == "!=" || token.text == "<>" || token.text == "<" ||
            token.text == "<=" || token.text == ">" || token.text == ">=")
            return 4;
        if (token.text == "+" || token.text == "-" || token.text == "||")
            return 5;
        if (token.text == "*" || token.text == "/" || token.text == "%")
            return 6;
    }
    return 0;
}

class Parser {
  public:
    explicit Parser(std::string_view text) : tokens_(lex(text)) {}

    Statement parse() {
        auto result = statement();
        match(";");
        if (current().kind != TokenKind::end) {
            fail("unexpected token '" + current().text + "' after the statement");
        }
        return result;
    }

    std::vector<Statement> script() {
        std::vector<Statement> result;
        while (current().kind != TokenKind::end) {
            if (match(";"))
                continue;
            result.push_back(statement());
            if (current().kind != TokenKind::end)
                expect(";");
        }
        if (result.empty())
            fail("expected a statement");
        return result;
    }

  private:
    const Token& current() const { return tokens_[position_]; }
    bool at(std::string_view text) const {
        return (current().kind == TokenKind::word || current().kind == TokenKind::symbol) &&
               current().text == text;
    }
    Token take() {
        if (current().kind == TokenKind::end) {
            fail("unexpected end of statement");
        }
        return std::move(tokens_[position_++]);
    }
    bool match(std::string_view text) {
        if (!at(text)) {
            return false;
        }
        ++position_;
        return true;
    }
    void expect(std::string_view name) {
        if (!match(name)) {
            fail("expected '" + std::string(name) + "'");
        }
    }
    [[noreturn]] void fail(std::string_view message) const { syntax(current().offset, message); }
    bool name_at() const {
        return current().kind == TokenKind::word || current().kind == TokenKind::identifier;
    }
    std::string name() {
        if (!name_at()) {
            fail("expected an identifier");
        }
        return take().text;
    }

    Statement statement() {
        if (at("select") || at("with") || at("("))
            return query();
        if (match("begin")) {
            match("transaction");
            return TransactionStatement::begin;
        }
        if (match("commit") || match("end")) {
            match("transaction");
            return TransactionStatement::commit;
        }
        if (match("rollback")) {
            match("transaction");
            return TransactionStatement::rollback;
        }
        if (match("explain")) {
            auto explained = query();
            explained.explain = true;
            return explained;
        }
        if (match("create")) {
            const bool replace = match("or");
            if (replace)
                expect("replace");
            if (match("index"))
                return vector_index(replace);
            if (replace)
                fail("CREATE OR REPLACE here requires INDEX");
            return create();
        }
        if (match("drop")) {
            if (match("index")) {
                const bool if_exists = match("if");
                if (if_exists)
                    expect("exists");
                return DropIndex{name(), if_exists};
            }
            expect("table");
            const bool if_exists = match("if");
            if (if_exists)
                expect("exists");
            return Drop{name(), if_exists};
        }
        if (match("refresh")) {
            expect("index");
            return RefreshIndex{name()};
        }
        if (match("insert"))
            return insert();
        if (match("update"))
            return update();
        if (match("delete")) {
            expect("from");
            Delete result{name(), std::nullopt};
            if (match("where"))
                result.where = expression();
            return result;
        }
        if (match("show")) {
            if (match("indexes"))
                return ShowIndexes{};
            expect("tables");
            return ShowTables{};
        }
        if (match("describe") || match("desc"))
            return Describe{name()};
        fail("expected SELECT, WITH, EXPLAIN, CREATE, DROP, REFRESH INDEX, INSERT, UPDATE, "
             "DELETE, SHOW, or DESCRIBE");
    }

    std::pair<DataType, std::size_t> column_type() {
        const auto token = take();
        if (token.kind == TokenKind::word) {
            const std::string_view value = token.text;
            if (value == "int" || value == "int64" || value == "integer" || value == "bigint")
                return {DataType::int64, 0};
            if (value == "double" || value == "real" || value == "float") {
                if (match("["))
                    return {DataType::vector, vector_width("]")};
                return {DataType::double_precision, 0};
            }
            if (value == "boolean" || value == "bool")
                return {DataType::boolean, 0};
            if (value == "text" || value == "string" || value == "varchar")
                return {DataType::string, 0};
            if (value == "vector")
                return {DataType::vector, match("(") ? vector_width(")") : 0};
        }
        syntax(token.offset, "expected INT64, DOUBLE, BOOLEAN, TEXT, or VECTOR");
    }

    std::size_t vector_width(std::string_view closing) {
        const auto width = count();
        if (width == 0 || width > max_vector_dimensions)
            fail("vector dimensions must be between 1 and 16384");
        expect(closing);
        return width;
    }

    Expr make_cast(Expr child, std::size_t offset) {
        const auto [type, dimensions] = column_type();
        std::vector<Expr> args;
        args.push_back(std::move(child));
        auto result = make_expr(ExprKind::call, offset, "cast", std::move(args));
        result.type = type;
        result.dimensions = dimensions;
        return result;
    }

    CreateVectorIndex vector_index(bool replace) {
        CreateVectorIndex request;
        request.name = name();
        request.replace = replace;
        expect("on");
        request.table = name();
        expect("using");
        expect("ivf");
        expect("(");
        request.column = name();
        expect(")");
        if (match("with")) {
            expect("(");
            bool metric = false;
            bool lists = false;
            do {
                const auto option = name();
                expect("=");
                if (option == "metric" && !metric && current().kind == TokenKind::string) {
                    request.metric = take().text;
                    metric = true;
                } else if (option == "lists" && !lists) {
                    request.lists = count();
                    lists = true;
                } else {
                    fail("expected a metric string or a list count, once per option");
                }
            } while (match(","));
            expect(")");
        }
        return request;
    }

    Create create() {
        expect("table");
        Create result;
        if (match("if")) {
            expect("not");
            expect("exists");
            result.if_not_exists = true;
        }
        result.table = name();
        if (match("as")) {
            result.select = query();
            return result;
        }
        expect("(");
        do {
            auto column_name = name();
            const auto [type, dimensions] = column_type();
            ColumnDefinition column{std::move(column_name), type, true, dimensions};
            if (match("not")) {
                expect("null");
                column.nullable = false;
            } else {
                match("null");
            }
            result.columns.push_back(std::move(column));
        } while (match(","));
        expect(")");
        return result;
    }

    Insert insert() {
        expect("into");
        Insert result;
        result.table = name();
        if (match("(")) {
            do {
                result.columns.push_back(name());
            } while (match(","));
            expect(")");
        }
        if (at("select") || at("with") || at("(")) {
            result.select = query();
            return result;
        }
        expect("values");
        do {
            expect("(");
            result.rows.push_back(expressions());
            expect(")");
        } while (match(","));
        return result;
    }

    Update update() {
        Update result;
        result.table = name();
        expect("set");
        do {
            auto column = name();
            expect("=");
            result.assignments.push_back({std::move(column), expression()});
        } while (match(","));
        if (match("where"))
            result.where = expression();
        return result;
    }

    std::size_t count() {
        if (current().kind != TokenKind::number) {
            fail("expected a nonnegative integer");
        }
        auto token = take();
        std::int64_t value{};
        if (decimal_integer(token.text, value) != std::errc{} || value < 0 ||
            static_cast<std::uint64_t>(value) > std::numeric_limits<std::size_t>::max()) {
            syntax(token.offset, "expected a nonnegative integer in range");
        }
        return static_cast<std::size_t>(value);
    }

    Source source(std::size_t depth) {
        Source item;
        if (match("(")) {
            item.query = std::make_unique<Select>(query(depth + 1));
            expect(")");
        } else {
            item.table = name();
        }
        if (match("as") || (name_at() && !clause(current())))
            item.alias = name();
        if (item.query && item.alias.empty())
            fail("a derived table requires an alias");
        return item;
    }

    Select query(std::size_t depth = 0) {
        if (depth >= max_query_depth)
            fail("query nesting is too deep");
        std::vector<CommonTable> definitions;
        if (match("with")) {
            if (at("recursive"))
                fail("WITH RECURSIVE is not supported");
            do {
                if (definitions.size() == max_common_tables)
                    fail("too many common tables");
                CommonTable definition;
                definition.name = name();
                if (match("(")) {
                    do {
                        definition.columns.push_back(name());
                    } while (match(","));
                    expect(")");
                }
                expect("as");
                expect("(");
                definition.query = std::make_unique<Select>(query(depth + 1));
                expect(")");
                definitions.push_back(std::move(definition));
            } while (match(","));
        }
        std::size_t operations = 0;
        auto result = set_expression(depth, operations);
        if (result.combination)
            result = select_rows(std::move(result));
        query_tail(result);
        result.common_tables = std::move(definitions);
        return result;
    }

    static Select select_rows(Select inner) {
        Select outer;
        outer.projections.push_back({make_expr(ExprKind::star, 0), {}});
        outer.from = Source{{}, "_set_result", std::make_unique<Select>(std::move(inner))};
        return outer;
    }

    Select set_expression(std::size_t depth, std::size_t& operations, int minimum = 1) {
        Select left;
        if (match("(")) {
            left = select_rows(query(depth + 1));
            expect(")");
        } else {
            expect("select");
            left = select_core(depth);
        }
        while (at("union") || at("intersect") || at("except")) {
            const auto precedence = at("intersect") ? 2 : 1;
            if (precedence < minimum)
                break;
            if (++operations > 16)
                fail("too many set operators in one query");
            const auto spelling = take().text;
            const auto kind = spelling == "union"       ? SetKind::unite
                              : spelling == "intersect" ? SetKind::intersect
                                                        : SetKind::except;
            const auto all = match("all");
            if (!all)
                match("distinct");
            auto right = set_expression(depth, operations, precedence + 1);
            Select combined;
            combined.combination = SetQuery{kind, all, std::make_unique<Select>(std::move(left)),
                                            std::make_unique<Select>(std::move(right))};
            left = std::move(combined);
        }
        return left;
    }

    Select select_core(std::size_t depth) {
        Select result;
        result.distinct = match("distinct");
        if (!result.distinct)
            match("all");
        do {
            Projection item{expression(), {}};
            if (match("as") || (name_at() && !clause(current()))) {
                item.alias = name();
            }
            result.projections.push_back(std::move(item));
        } while (match(","));
        if (match("from")) {
            result.from = source(depth);
            while (at("join") || at("inner") || at("left") || at("right") || at("full") ||
                   at("cross")) {
                if (result.joins.size() + 1 >= max_sources)
                    fail("too many joined tables");
                auto kind = JoinKind::inner;
                if (match("left"))
                    kind = JoinKind::left;
                else if (match("right"))
                    kind = JoinKind::right;
                else if (match("full"))
                    kind = JoinKind::full;
                else if (match("cross"))
                    kind = JoinKind::cross;
                else
                    match("inner");
                if (kind == JoinKind::left || kind == JoinKind::right || kind == JoinKind::full)
                    match("outer");
                expect("join");
                auto right = source(depth);
                Expr condition;
                if (kind == JoinKind::cross)
                    condition.literal = Boolean::true_value;
                else {
                    expect("on");
                    condition = expression();
                }
                result.joins.push_back({std::move(right), std::move(condition), kind});
            }
        }
        if (match("where"))
            result.where = expression();
        if (match("group")) {
            expect("by");
            result.group_by = expressions();
        }
        if (match("having"))
            result.having = expression();
        if (match("qualify"))
            result.qualify = expression();
        return result;
    }

    SortDirection direction() {
        SortDirection ordering;
        ordering.descending = match("desc");
        if (!ordering.descending)
            match("asc");
        if (match("nulls")) {
            ordering.nulls_first = match("first");
            if (!ordering.nulls_first)
                expect("last");
        }
        return ordering;
    }

    void query_tail(Select& result) {
        if (match("order")) {
            expect("by");
            do {
                auto key = expression();
                const auto sort = direction();
                result.order_by.push_back(
                    {std::move(key), sort.descending, sort.nulls_first, std::nullopt});
            } while (match(","));
        }
        if (match("limit"))
            result.limit = count();
        if (match("offset"))
            result.offset = count();
        if (match("approximate")) {
            expect("using");
            expect("index");
            auto index = name();
            expect("probes");
            result.approximate = ApproximateSearch{std::move(index), count()};
        }
    }

    std::vector<Expr> expressions(std::size_t depth = 0) {
        std::vector<Expr> values;
        do {
            values.push_back(expression(1, depth));
        } while (match(","));
        return values;
    }

    Expr subquery(SubqueryKind kind, std::size_t offset, std::vector<Expr> args = {}) {
        if (++subquery_depth_ > max_query_depth)
            fail("expression subqueries are too deeply nested");
        auto nested = query();
        --subquery_depth_;
        expect(")");
        auto result = make_expr(ExprKind::subquery, offset, {}, std::move(args));
        result.subquery = std::make_shared<ExpressionSubquery>(
            ExpressionSubquery{kind, std::move(nested), {}, {}});
        return result;
    }

    Expr expression(int lowest = 1, std::size_t depth = 0) {
        if (depth >= max_depth) {
            fail("expression is too deeply nested");
        }
        auto lhs = prefix(depth + 1);
        while (at("::")) {
            const auto offset = take().offset;
            lhs = make_cast(std::move(lhs), offset);
        }
        while (true) {
            const auto negate_comparison =
                at("not") && position_ + 1 < tokens_.size() &&
                tokens_[position_ + 1].kind == TokenKind::word &&
                (tokens_[position_ + 1].text == "in" || tokens_[position_ + 1].text == "like" ||
                 tokens_[position_ + 1].text == "between");
            const auto priority = negate_comparison ? 4 : precedence(current());
            if (priority < lowest) {
                break;
            }
            if (negate_comparison)
                take();
            auto op = take();
            std::vector<Expr> args;
            args.push_back(std::move(lhs));
            if (op.text == "is") {
                const bool negate = match("not");
                expect("null");
                lhs = make_expr(ExprKind::unary, op.offset, negate ? "is not null" : "is null",
                                std::move(args));
                continue;
            }
            if (op.text == "in") {
                expect("(");
                if (at("select") || at("with")) {
                    lhs = subquery(SubqueryKind::membership, op.offset, std::move(args));
                    if (negate_comparison)
                        lhs = make_expr(ExprKind::unary, op.offset, "not", {std::move(lhs)});
                    continue;
                }
                auto list = expressions(depth + 1);
                expect(")");
                for (auto& value : list)
                    args.push_back(std::move(value));
            } else {
                args.push_back(expression(priority + 1, depth + 1));
                if (op.text == "between") {
                    expect("and");
                    args.push_back(expression(priority + 1, depth + 1));
                }
            }
            lhs = make_expr(ExprKind::binary, op.offset, std::move(op.text), std::move(args));
            if (negate_comparison) {
                std::vector<Expr> child;
                child.push_back(std::move(lhs));
                lhs = make_expr(ExprKind::unary, op.offset, "not", std::move(child));
            }
        }
        return lhs;
    }

    Expr number(Token token) {
        auto value = make_expr(ExprKind::literal, token.offset, token.text);
        if (token.text.find_first_of(".eE") == std::string::npos) {
            std::int64_t integer{};
            if (decimal_integer(token.text, integer) != std::errc{}) {
                syntax(token.offset, "integer is outside the INT64 range");
            }
            value.literal = integer;
        } else {
            const auto floating = decimal_double(token.text);
            if (!floating)
                syntax(token.offset, "expected a finite DOUBLE in range");
            value.literal = *floating;
        }
        return value;
    }

    FrameBound frame_bound() {
        using enum FrameBoundary;
        if (match("unbounded")) {
            if (match("preceding"))
                return {unbounded_preceding};
            expect("following");
            return {unbounded_following};
        }
        if (match("current")) {
            expect("row");
            return {current};
        }
        const auto offset = count();
        if (match("preceding"))
            return {preceding, offset};
        expect("following");
        return {following, offset};
    }

    WindowFrame window_frame() {
        WindowFrame frame;
        if (match("rows"))
            frame.unit = FrameUnit::rows;
        else if (match("groups"))
            frame.unit = FrameUnit::groups;
        else if (!match("range"))
            return frame;
        const auto between = match("between");
        frame.first = frame_bound();
        if (between) {
            expect("and");
            frame.last = frame_bound();
        }
        return frame;
    }

    Expr window(Token token, std::vector<Expr> args, bool distinct, bool filtered,
                std::size_t depth) {
        expect("(");
        const auto argument_count = args.size();
        if (match("partition")) {
            expect("by");
            for (auto& key : expressions(depth))
                args.push_back(std::move(key));
        }
        const auto partition_keys = args.size() - argument_count;
        std::vector<SortDirection> sorting;
        if (match("order")) {
            expect("by");
            do {
                args.push_back(expression(1, depth));
                sorting.push_back(direction());
            } while (match(","));
        }
        const auto frame = window_frame();
        expect(")");
        auto result =
            make_expr(ExprKind::window, token.offset, std::move(token.text), std::move(args));
        result.partition_keys = partition_keys;
        result.window_arguments = argument_count;
        result.window_order = std::move(sorting);
        result.window_frame = frame;
        result.distinct = distinct;
        result.filtered = filtered;
        return result;
    }

    Expr prefix(std::size_t depth) {
        auto token = take();
        if (token.kind == TokenKind::symbol && token.text == "(") {
            if (at("select") || at("with"))
                return subquery(SubqueryKind::scalar, token.offset);
            auto expr = expression(1, depth);
            expect(")");
            return expr;
        }
        if (token.kind == TokenKind::symbol && token.text == "[") {
            std::vector<Expr> args;
            if (!at("]"))
                args = expressions(depth);
            expect("]");
            return make_expr(ExprKind::call, token.offset, "vector", std::move(args));
        }
        if ((token.kind == TokenKind::word && token.text == "not") ||
            (token.kind == TokenKind::symbol && (token.text == "+" || token.text == "-"))) {
            if (token.text != "not" && current().kind == TokenKind::number) {
                auto literal = take();
                literal.offset = token.offset;
                literal.text.insert(0, token.text);
                return number(std::move(literal));
            }
            std::vector<Expr> args;
            args.push_back(expression(token.text == "not" ? 3 : 7, depth));
            return make_expr(ExprKind::unary, token.offset, std::move(token.text), std::move(args));
        }
        if (token.kind == TokenKind::number)
            return number(std::move(token));
        if (token.kind == TokenKind::string) {
            auto expr = make_expr(ExprKind::literal, token.offset);
            expr.literal = std::move(token.text);
            return expr;
        }
        if (token.kind == TokenKind::symbol && token.text == "*") {
            return make_expr(ExprKind::star, token.offset);
        }
        if (token.kind == TokenKind::word &&
            (token.text == "null" || token.text == "true" || token.text == "false")) {
            auto expr = make_expr(ExprKind::literal, token.offset, token.text);
            if (token.text != "null") {
                expr.literal = token.text == "true" ? Boolean::true_value : Boolean::false_value;
            }
            return expr;
        }
        if (token.kind == TokenKind::word && token.text == "case") {
            std::vector<Expr> args;
            do {
                expect("when");
                args.push_back(expression(1, depth));
                expect("then");
                args.push_back(expression(1, depth));
            } while (at("when"));
            args.push_back(match("else") ? expression(1, depth) : Expr{});
            expect("end");
            return make_expr(ExprKind::call, token.offset, "case", std::move(args));
        }
        if (token.kind != TokenKind::word && token.kind != TokenKind::identifier) {
            syntax(token.offset, "expected an expression");
        }
        if (token.kind == TokenKind::word && token.text == "exists" && match("("))
            return subquery(SubqueryKind::exists, token.offset);
        if (token.kind == TokenKind::word && match("(")) {
            std::vector<Expr> args;
            if (token.text == "cast") {
                auto child = expression(1, depth);
                expect("as");
                auto result = make_cast(std::move(child), token.offset);
                expect(")");
                return result;
            }
            const auto distinct = match("distinct");
            if (!at(")"))
                args = expressions(depth);
            expect(")");
            const auto filtered = at("filter") && position_ + 1 < tokens_.size() &&
                                  tokens_[position_ + 1].kind == TokenKind::symbol &&
                                  tokens_[position_ + 1].text == "(";
            if (filtered) {
                take();
                expect("(");
                expect("where");
                args.push_back(expression(1, depth));
                expect(")");
            }
            if (match("over"))
                return window(std::move(token), std::move(args), distinct, filtered, depth);
            auto result =
                make_expr(ExprKind::call, token.offset, std::move(token.text), std::move(args));
            result.distinct = distinct;
            result.filtered = filtered;
            return result;
        }
        if (match(".")) {
            auto expr = match("*") ? make_expr(ExprKind::star, token.offset)
                                   : make_expr(ExprKind::column, token.offset, name());
            expr.qualifier = std::move(token.text);
            return expr;
        }
        return make_expr(ExprKind::column, token.offset, std::move(token.text));
    }

    std::vector<Token> tokens_;
    std::size_t position_ = 0;
    std::size_t subquery_depth_ = 0;
};

} // namespace

Statement parse_sql(std::string_view sql) { return Parser(sql).parse(); }
std::vector<Statement> parse_sql_script(std::string_view sql) { return Parser(sql).script(); }

} // namespace stratum::detail
