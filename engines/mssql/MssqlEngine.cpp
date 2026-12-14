// acorn-engine-mssql -- Microsoft SQL Server over FreeTDS's DB-Library
// (libsybdb). Links only libsybdb + acorn_db.
//
// Values are always bound: each statement goes to the server as
// sp_executesql with typed parameters, Acorn's `?` marks rewritten to @p1,
// @p2, ... (skipping '...', "...", [...] and comments). A NULL or an empty
// string / blob is written as the constant NULL, N'' or 0x instead -- a
// constant, never a value spliced in -- because DB-Library can't send an empty
// value, and a NULL has no type that fits every column.
//
// Text goes as UTF-16 bytes in a varbinary(max) and is read back with
// CAST(@pN AS nvarchar(max)): DB-Library's own text parameters stop at 8000
// bytes, and past 4000 letters lose anything outside the server's code page.
//
// Read-only: SQL Server has no read-only session, so this plugin keeps one
// itself. Only a SELECT / WITH statement is sent at all, and the session runs
// with IMPLICIT_TRANSACTIONS ON and rolls back after every statement, so even
// a write hidden inside one (SELECT ... INTO) is undone.
//
// Result values: integers and BIT -> Integer, FLOAT/REAL -> Real, binary ->
// Blob, text -> Text (UTF-8; FreeTDS converts), DECIMAL/MONEY -> Text (exact,
// as on the other servers), dates and times -> Text as 2026-01-31 12:34:56.
#define MSDBLIB 1
#include "db/Engine.hpp"
#include "db/Plugin.hpp"
#include "db/Types.hpp"

#include <sybfront.h>
#include <sybdb.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>

namespace acorn::db::mssql {
namespace {

// ── Errors ────────────────────────────────────────────────────────────────────
// DB-Library reports through two process-wide callbacks. Each call into the
// library is synchronous on the calling thread, so the thread's current sink
// collects what they say.
struct Sink {
    std::string msg;
    int         msgno = 0;
    int         severity = 0;
};
thread_local Sink* t_sink = nullptr;

int on_msg(DBPROCESS*, DBINT no, int, int severity, char* text, char*, char*, int) {
    if (t_sink && severity > 10 && t_sink->msg.empty()) {   // the first real error is the useful one
        t_sink->msg = text ? text : "";
        t_sink->msgno = static_cast<int>(no);
        t_sink->severity = severity;
    }
    return 0;
}
int on_err(DBPROCESS*, int, int dberr, int, char* text, char* ostext) {
    // 20018 = "check messages from the server": the server's own words came to on_msg.
    if (t_sink && t_sink->msg.empty() && dberr != SYBESMSG) {
        t_sink->msg = text ? text : "DB-Library error";
        if (ostext && *ostext) t_sink->msg += std::string(" (") + ostext + ")";
        t_sink->msgno = -dberr;
    }
    return INT_CANCEL;
}

void init_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        dbinit();
        dberrhandle(on_err);
        dbmsghandle(on_msg);
        dbsetlogintime(10);
    });
}

Error::Code code_for(const Sink& s) {
    switch (s.msgno) {
    case 2627: case 2601: case 547: case 515: case 8152: case 2628: return Error::Code::Constraint;
    case 4060: case 911: return Error::Code::NotFound;               // no such database
    case 18456: case 18452: return Error::Code::Open;                // login failed
    case 1205: case 1222: return Error::Code::Busy;                  // deadlock, lock timeout
    case 3906: case 3908: return Error::Code::ReadOnly;              // a read-only database
    case 1801: return Error::Code::Exists;                           // database already exists
    default: break;
    }
    if (s.msgno < 0) return Error::Code::Open;   // DB-Library itself: the link, not the SQL
    return s.severity == 15 || s.severity == 16 ? Error::Code::Syntax : Error::Code::Internal;
}

Error error_of(const Sink& s, const char* fallback) {
    return Error{code_for(s), s.msg.empty() ? fallback : s.msg};
}

// ── SQL text ──────────────────────────────────────────────────────────────────
// Walk `in`, calling `mark(i)` for each `?` outside quotes, brackets and
// comments. Returns false when a `;` is followed by more SQL: one statement
// per call, as on every engine.
template <class F> bool scan(const std::string& in, F&& mark) {
    const std::size_t N = in.size();
    bool after_semicolon = false;
    for (std::size_t i = 0; i < N;) {
        const char c = in[i];
        if (c == '\'' || c == '"' || c == '[') {
            const char close = c == '[' ? ']' : c;
            if (after_semicolon) return false;
            ++i;
            while (i < N) {
                if (in[i] == close) {
                    if (i + 1 < N && in[i + 1] == close) { i += 2; continue; }   // doubled
                    ++i;
                    break;
                }
                ++i;
            }
        } else if (c == '-' && i + 1 < N && in[i + 1] == '-') {
            while (i < N && in[i] != '\n') ++i;
        } else if (c == '/' && i + 1 < N && in[i + 1] == '*') {
            int depth = 0;   // T-SQL comments nest
            do {
                if (in.compare(i, 2, "/*") == 0) { ++depth; i += 2; }
                else if (in.compare(i, 2, "*/") == 0) { --depth; i += 2; }
                else ++i;
            } while (i < N && depth > 0);
        } else if (c == ';') {
            after_semicolon = true;
            ++i;
        } else {
            if (!std::isspace(static_cast<unsigned char>(c))) {
                if (after_semicolon) return false;
                if (c == '?') mark(i);
            }
            ++i;
        }
    }
    return true;
}

// The statement's first word, upper-cased, past spaces, comments and '('.
std::string first_keyword(const std::string& s) {
    std::size_t i = 0;
    const std::size_t N = s.size();
    while (i < N) {
        if (std::isspace(static_cast<unsigned char>(s[i])) || s[i] == '(') { ++i; continue; }
        if (s.compare(i, 2, "--") == 0) { while (i < N && s[i] != '\n') ++i; continue; }
        if (s.compare(i, 2, "/*") == 0) {
            int depth = 0;
            do {
                if (s.compare(i, 2, "/*") == 0) { ++depth; i += 2; }
                else if (s.compare(i, 2, "*/") == 0) { --depth; i += 2; }
                else ++i;
            } while (i < N && depth > 0);
            continue;
        }
        break;
    }
    std::string w;
    while (i < N && (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '_'))
        w += static_cast<char>(std::toupper(static_cast<unsigned char>(s[i++])));
    return w;
}

// Acorn's paging is written the way the other engines take it, "... LIMIT n
// [OFFSET m]" at the end. SQL Server says OFFSET m ROWS FETCH NEXT n ROWS
// ONLY, which needs an ORDER BY (any order will do when there is none).
std::string tsql_paging(const std::string& sql) {
    static const std::regex tail(R"(\s+LIMIT\s+(\d+)(?:\s+OFFSET\s+(\d+))?\s*;?\s*$)", std::regex::icase);
    std::smatch m;
    if (!std::regex_search(sql, m, tail)) return sql;
    std::string head = sql.substr(0, static_cast<std::size_t>(m.position(0)));
    std::string up = head;
    for (auto& ch : up) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (up.find("ORDER BY") == std::string::npos) head += " ORDER BY (SELECT NULL)";
    return head + " OFFSET " + (m[2].matched ? m[2].str() : std::string("0")) + " ROWS FETCH NEXT " + m[1].str() +
           " ROWS ONLY";
}

// ── Values ────────────────────────────────────────────────────────────────────
// UTF-8 -> UTF-16LE bytes; a broken sequence becomes U+FFFD.
std::string to_utf16le(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    auto put = [&](unsigned u) { out += static_cast<char>(u & 0xFF); out += static_cast<char>(u >> 8); };
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const std::size_t N = s.size();
    for (std::size_t i = 0; i < N;) {
        unsigned c = p[i], cp = 0xFFFD;
        std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > N) { put(0xFFFD); ++i; continue; }
        bool good = true;
        for (std::size_t j = 1; j < len; ++j) good = good && (p[i + j] & 0xC0) == 0x80;
        if (good) {
            cp = len == 1 ? c : len == 2 ? c & 0x1F : len == 3 ? c & 0x0F : c & 0x07;
            for (std::size_t j = 1; j < len; ++j) cp = (cp << 6) | (p[i + j] & 0x3F);
        }
        i += good ? len : 1;
        if (!good) cp = 0xFFFD;
        if (cp >= 0x10000) { cp -= 0x10000; put(0xD800 + (cp >> 10)); put(0xDC00 + (cp & 0x3FF)); }
        else put(cp);
    }
    return out;
}

std::string two(int v) { char b[8]; std::snprintf(b, sizeof b, "%02d", v); return b; }

std::string date_part(const DBDATEREC2& d) {
    char b[16];
    std::snprintf(b, sizeof b, "%04d-%02d-%02d", static_cast<int>(d.year), static_cast<int>(d.month),
                  static_cast<int>(d.day));
    return b;
}
std::string time_part(const DBDATEREC2& d) {
    std::string out = two(d.hour) + ":" + two(d.minute) + ":" + two(d.second);
    if (d.nanosecond) {
        char b[16];
        std::snprintf(b, sizeof b, ".%06d", static_cast<int>(d.nanosecond / 1000));
        out += b;
        while (out.back() == '0') out.pop_back();
    }
    return out;
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    return s.substr(b);
}

std::string as_text(DBPROCESS* p, int type, const BYTE* data, DBINT len) {
    char buf[512];
    const DBINT n = dbconvert(p, type, data, len, SYBCHAR, reinterpret_cast<BYTE*>(buf), sizeof buf - 1);
    if (n < 0) return {};
    buf[n] = 0;
    return trim(buf);
}

Value read_value(DBPROCESS* p, int col) {
    const BYTE* data = dbdata(p, col);
    const DBINT len = dbdatlen(p, col);
    if (!data) return Value();
    const int type = dbcoltype(p, col);
    auto signed_int = [&]() -> std::int64_t {
        switch (len) {
        case 1: return *reinterpret_cast<const std::uint8_t*>(data);   // TINYINT is unsigned
        case 2: { std::int16_t v; std::memcpy(&v, data, 2); return v; }
        case 4: { std::int32_t v; std::memcpy(&v, data, 4); return v; }
        default: { std::int64_t v; std::memcpy(&v, data, 8); return v; }
        }
    };
    switch (type) {
    case SYBINT1: case SYBINT2: case SYBINT4: case SYBINT8: case SYBINTN:
        return Value(signed_int());
    case SYBBIT: case SYBBITN:
        return Value(std::int64_t{*data ? 1 : 0});
    case SYBFLT8: case SYBREAL: case SYBFLTN: {
        if (len == 4) { float f; std::memcpy(&f, data, 4); return Value(static_cast<double>(f)); }
        double d; std::memcpy(&d, data, 8); return Value(d);
    }
    case SYBCHAR: case SYBVARCHAR: case SYBTEXT: case SYBNTEXT: case SYBNVARCHAR:
        return Value(std::string(reinterpret_cast<const char*>(data), static_cast<std::size_t>(len)));
    case SYBBINARY: case SYBVARBINARY: case SYBIMAGE:
        return Value(Blob(data, data + len));
    case SYBDATETIME: case SYBDATETIME4: case SYBDATETIMN: case SYBMSDATETIME2: case SYBMSDATETIMEOFFSET:
    case SYBMSDATE: case SYBMSTIME: {
        DBDATEREC2 d{};
        if (dbanydatecrack(p, &d, type, data) != SUCCEED) return Value(as_text(p, type, data, len));
        if (type == SYBMSDATE) return Value(date_part(d));
        if (type == SYBMSTIME) return Value(time_part(d));
        return Value(date_part(d) + " " + time_part(d));
    }
    default:   // DECIMAL, NUMERIC, MONEY, UNIQUEIDENTIFIER, ...: the server's own spelling
        return Value(as_text(p, type, data, len));
    }
}

const char* type_name(int t) {
    const char* n = dbprtype(t);
    return n ? n : "";
}

// ── The connection ────────────────────────────────────────────────────────────
class MsConnection final : public Connection {
public:
    MsConnection(DBPROCESS* p, bool ro) : p_(p), ro_(ro) {}
    ~MsConnection() override { dbclose(p_); }

    bool read_only() const override { return ro_; }
    std::string quote_ident(const std::string& n) const override { return quote_ident_with('"', n); }

    // A plain batch, no parameters: session settings and the read-only rollback.
    bool plain(const std::string& sql, Sink& s) {
        t_sink = &s;
        bool ok = dbcmd(p_, sql.c_str()) == SUCCEED && dbsqlexec(p_) == SUCCEED;
        while (ok) {
            const RETCODE r = dbresults(p_);
            if (r == NO_MORE_RESULTS) break;
            if (r != SUCCEED) { ok = false; break; }
            while (dbnextrow(p_) != NO_MORE_ROWS) {}
        }
        t_sink = nullptr;
        return ok && s.msg.empty();
    }

    std::expected<Result, Error> query(const std::string& sql_in, const std::vector<Value>& params) override {
        const std::string kw = first_keyword(sql_in);
        const std::string sql = kw == "SELECT" || kw == "WITH" ? tsql_paging(sql_in) : sql_in;
        if (ro_ && kw != "SELECT" && kw != "WITH")
            return std::unexpected(Error{Error::Code::ReadOnly,
                                         "this connection is read-only: only SELECT statements run"});

        // `?` -> @pN, or a constant where DB-Library can't carry the value.
        std::vector<std::size_t> marks;
        if (!scan(sql, [&](std::size_t i) { marks.push_back(i); }))
            return std::unexpected(Error{Error::Code::Syntax, "one statement at a time, please"});
        if (marks.size() != params.size())
            return std::unexpected(Error{Error::Code::Syntax, "statement has " + std::to_string(marks.size()) +
                                         " placeholders, " + std::to_string(params.size()) + " values given"});
        std::string stmt, decl;
        std::vector<std::pair<std::string, const Value*>> bound;
        std::size_t from = 0;
        for (std::size_t k = 0; k < marks.size(); ++k) {
            stmt += sql.substr(from, marks[k] - from);
            from = marks[k] + 1;
            const Value& v = params[k];
            const std::string name = "@p" + std::to_string(k + 1);
            const char* type = nullptr;
            switch (v.kind()) {
            case Value::Kind::Null: stmt += "NULL"; continue;
            case Value::Kind::Integer: type = "bigint"; break;
            case Value::Kind::Real: type = "float"; break;
            case Value::Kind::Text:
                if (v.as_text()->empty()) { stmt += "N''"; continue; }
                stmt += "CAST(" + name + " AS nvarchar(max))";
                decl += (decl.empty() ? "" : ", ") + name + " varbinary(max)";
                bound.emplace_back(name, &v);
                continue;
            case Value::Kind::Blob:
                if (v.as_blob()->empty()) { stmt += "0x"; continue; }
                type = "varbinary(max)";
                break;
            }
            stmt += name;
            decl += (decl.empty() ? "" : ", ") + name + " " + type;
            bound.emplace_back(name, &v);
        }
        stmt += sql.substr(from);
        // Rows changed and the new key, read in the same batch (SCOPE_IDENTITY()
        // sees nothing outside it): one trailing row after a write.
        const bool dml = kw == "INSERT" || kw == "UPDATE" || kw == "DELETE" || kw == "MERGE";
        if (dml) stmt += "\n;SELECT @@ROWCOUNT AS acorn_rows, CAST(SCOPE_IDENTITY() AS BIGINT) AS acorn_last_insert_id";

        // @stmt and @params must be nvarchar, which DB-Library carries only up
        // to 4000 letters. A longer statement travels as UTF-16 bytes and an
        // inner sp_executesql runs it.
        std::string wrapped_bytes;
        if (stmt.size() > 4000) {
            wrapped_bytes = to_utf16le(stmt);
            std::string outer = "DECLARE @acorn_sql nvarchar(max) = CAST(@acorn_stmt AS nvarchar(max)); "
                                "EXEC sp_executesql @acorn_sql";
            if (!bound.empty()) {
                outer += ", N'" + decl + "'";
                for (auto& b : bound) outer += ", " + b.first + " = " + b.first;
            }
            stmt = std::move(outer);
            decl = "@acorn_stmt varbinary(max)" + (decl.empty() ? std::string() : ", " + decl);
        }
        if (stmt.size() > 4000 || decl.size() > 4000)
            return std::unexpected(Error{Error::Code::Unsupported, "too many values in one statement for SQL Server"});

        Sink s;
        t_sink = &s;
        bool ok = dbrpcinit(p_, const_cast<char*>("sp_executesql"), 0) == SUCCEED;
        auto text_param = [&](const char* n, const std::string& t) {
            return dbrpcparam(p_, const_cast<char*>(n), 0, SYBVARCHAR, -1, static_cast<DBINT>(t.size()),
                              reinterpret_cast<BYTE*>(const_cast<char*>(t.data()))) == SUCCEED;
        };
        ok = ok && text_param("@stmt", stmt);
        if (!decl.empty()) ok = ok && text_param("@params", decl);
        if (!wrapped_bytes.empty())
            ok = ok && dbrpcparam(p_, const_cast<char*>("@acorn_stmt"), 0, SYBIMAGE, -1,
                                  static_cast<DBINT>(wrapped_bytes.size()),
                                  reinterpret_cast<BYTE*>(wrapped_bytes.data())) == SUCCEED;
        std::vector<std::int64_t> ints(bound.size());
        std::vector<double> reals(bound.size());
        std::vector<std::string> utf16(bound.size());
        for (std::size_t k = 0; ok && k < bound.size(); ++k) {
            char* n = const_cast<char*>(bound[k].first.c_str());
            const Value& v = *bound[k].second;
            switch (v.kind()) {
            case Value::Kind::Integer:
                ints[k] = *v.as_int();
                ok = dbrpcparam(p_, n, 0, SYBINT8, -1, -1, reinterpret_cast<BYTE*>(&ints[k])) == SUCCEED;
                break;
            case Value::Kind::Real:
                reals[k] = *v.as_real();
                ok = dbrpcparam(p_, n, 0, SYBFLT8, -1, -1, reinterpret_cast<BYTE*>(&reals[k])) == SUCCEED;
                break;
            case Value::Kind::Text:
                utf16[k] = to_utf16le(*v.as_text());
                ok = dbrpcparam(p_, n, 0, SYBIMAGE, -1, static_cast<DBINT>(utf16[k].size()),
                                reinterpret_cast<BYTE*>(utf16[k].data())) == SUCCEED;
                break;
            case Value::Kind::Blob: {   // SYBIMAGE: SYBVARBINARY would stop at 8000 bytes
                const Blob& b = *v.as_blob();
                ok = dbrpcparam(p_, n, 0, SYBIMAGE, -1, static_cast<DBINT>(b.size()),
                                const_cast<BYTE*>(b.data())) == SUCCEED;
                break;
            }
            case Value::Kind::Null: break;
            }
        }
        ok = ok && dbrpcsend(p_) == SUCCEED && dbsqlok(p_) == SUCCEED;

        Result out;
        bool got_count = false, tail = false;
        while (ok) {
            const RETCODE r = dbresults(p_);
            if (r == NO_MORE_RESULTS) break;
            if (r != SUCCEED) { ok = false; break; }
            const int n = dbnumcols(p_);
            if (dml && n == 2 && std::strcmp(dbcolname(p_, 1), "acorn_rows") == 0 &&
                std::strcmp(dbcolname(p_, 2), "acorn_last_insert_id") == 0) {
                while (dbnextrow(p_) != NO_MORE_ROWS) {
                    out.affected = read_value(p_, 1).as_int().value_or(0);
                    if (kw == "INSERT") out.last_insert_id = read_value(p_, 2).as_int();
                }
                tail = true;
                continue;
            }
            if (n > 0 && out.columns.empty()) {
                for (int c = 1; c <= n; ++c)
                    out.columns.push_back({dbcolname(p_, c), type_name(dbcoltype(p_, c))});
                while (dbnextrow(p_) == REG_ROW) {
                    Row row;
                    row.reserve(static_cast<std::size_t>(n));
                    for (int c = 1; c <= n; ++c) row.push_back(read_value(p_, c));
                    out.rows.push_back(std::move(row));
                }
            } else {
                while (dbnextrow(p_) != NO_MORE_ROWS) {}
            }
            if (!got_count && DBCOUNT(p_) >= 0) { out.affected = DBCOUNT(p_); got_count = true; }
        }
        if (dbhasretstat(p_) && dbretstatus(p_) != 0 && s.msg.empty()) s.msg = "the statement failed";
        t_sink = nullptr;
        if (ro_) { Sink rb; plain("IF @@TRANCOUNT > 0 ROLLBACK", rb); }
        if (!ok || !s.msg.empty()) {
            dbcancel(p_);
            return std::unexpected(error_of(s, "SQL Server refused the statement"));
        }
        if (!out.columns.empty() && !tail) out.affected = 0;   // a SELECT: rows, not changes
        return out;
    }

    std::expected<Schema, Error> introspect() override;

private:
    DBPROCESS* p_;
    bool       ro_;
};

std::string text_of(const Value& v) { return v.as_text() ? *v.as_text() : std::string(); }
std::int64_t int_of(const Value& v) { return v.as_int().value_or(0); }

// "((0))" -> "0", "(getdate())" -> "getdate()": SQL Server wraps every default.
std::string unwrap(std::string s) {
    while (s.size() >= 2 && s.front() == '(' && s.back() == ')') {
        int depth = 0;
        bool whole = true;
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '(') ++depth;
            else if (s[i] == ')' && --depth == 0 && i + 1 < s.size()) { whole = false; break; }
        }
        if (!whole) break;
        s = s.substr(1, s.size() - 2);
    }
    return s;
}

// The declared type as one would write it: varchar(80), nvarchar(max), decimal(10,2).
std::string decl_of(const std::string& t, std::int64_t max_len, std::int64_t prec, std::int64_t scale) {
    if (t == "varchar" || t == "char" || t == "varbinary" || t == "binary")
        return t + "(" + (max_len < 0 ? std::string("max") : std::to_string(max_len)) + ")";
    if (t == "nvarchar" || t == "nchar")
        return t + "(" + (max_len < 0 ? std::string("max") : std::to_string(max_len / 2)) + ")";
    if (t == "decimal" || t == "numeric")
        return t + "(" + std::to_string(prec) + "," + std::to_string(scale) + ")";
    return t;
}

std::string rule(std::string r) {   // NO_ACTION -> NO ACTION
    for (auto& c : r) if (c == '_') c = ' ';
    return r;
}

std::expected<Schema, Error> MsConnection::introspect() {
    // Four queries in all, whatever the size of the database.
    Schema s;
    std::map<std::int64_t, std::size_t> at;   // object_id -> index in s.tables
    auto tabs = query(
        "SELECT o.object_id, o.name, CASE o.type WHEN 'V' THEN 1 ELSE 0 END AS is_view "
        "FROM sys.objects o WHERE o.schema_id = SCHEMA_ID() AND o.type IN ('U', 'V') "
        "  AND o.is_ms_shipped = 0 AND o.name NOT IN ('acorn_stamp', 'sysdiagrams') "
        "ORDER BY is_view, o.name COLLATE Latin1_General_BIN2", {});
    if (!tabs) return std::unexpected(tabs.error());
    for (auto& r : tabs->rows) {
        Table t;
        t.name = text_of(r[1]);
        t.kind = int_of(r[2]) ? Table::Kind::View : Table::Kind::Table;
        at[int_of(r[0])] = s.tables.size();
        s.tables.push_back(std::move(t));
    }
    auto find = [&](const Value& id) -> Table* {
        auto it = at.find(int_of(id));
        return it == at.end() ? nullptr : &s.tables[it->second];
    };

    auto cols = query(
        "SELECT c.object_id, c.name, t.name, c.max_length, c.precision, c.scale, c.is_nullable, "
        "       c.is_identity, OBJECT_DEFINITION(c.default_object_id) "
        "FROM sys.columns c JOIN sys.types t ON t.user_type_id = c.user_type_id "
        "JOIN sys.objects o ON o.object_id = c.object_id "
        "WHERE o.schema_id = SCHEMA_ID() AND o.type IN ('U', 'V') "
        "ORDER BY c.object_id, c.column_id", {});
    if (!cols) return std::unexpected(cols.error());
    for (auto& c : cols->rows) {
        Table* t = find(c[0]);
        if (!t) continue;
        Column col;
        col.name = text_of(c[1]);
        col.decl_type = decl_of(text_of(c[2]), int_of(c[3]), int_of(c[4]), int_of(c[5]));
        col.type = map_type(Dialect::SQLServer, col.decl_type);
        col.nullable = int_of(c[6]) != 0;
        col.auto_increment = int_of(c[7]) != 0;
        if (c[8].as_text()) col.default_sql = unwrap(*c[8].as_text());
        t->columns.push_back(std::move(col));
    }

    auto idx = query(
        "SELECT i.object_id, i.name, i.is_primary_key, i.is_unique, i.has_filter, "
        "       COL_NAME(ic.object_id, ic.column_id) "
        "FROM sys.indexes i JOIN sys.index_columns ic ON ic.object_id = i.object_id AND ic.index_id = i.index_id "
        "JOIN sys.objects o ON o.object_id = i.object_id "
        "WHERE o.schema_id = SCHEMA_ID() AND o.type = 'U' AND i.type > 0 AND ic.is_included_column = 0 "
        "ORDER BY i.object_id, i.index_id, ic.key_ordinal", {});
    if (!idx) return std::unexpected(idx.error());
    for (auto& r : idx->rows) {
        Table* t = find(r[0]);
        if (!t) continue;
        const std::string name = text_of(r[1]);
        if (t->indexes.empty() || t->indexes.back().name != name) {
            Index ix;
            ix.name = name;
            ix.primary = int_of(r[2]) != 0;
            ix.unique = int_of(r[3]) != 0;
            ix.partial = int_of(r[4]) != 0;
            t->indexes.push_back(std::move(ix));
        }
        Index& ix = t->indexes.back();
        ix.columns.push_back(text_of(r[5]));
        if (ix.primary)
            for (auto& c : t->columns)
                if (c.name == ix.columns.back()) c.pk_position = static_cast<int>(ix.columns.size());
    }

    auto fks = query(
        "SELECT fk.parent_object_id, fk.name, OBJECT_NAME(fk.referenced_object_id), "
        "       COL_NAME(fkc.parent_object_id, fkc.parent_column_id), "
        "       COL_NAME(fkc.referenced_object_id, fkc.referenced_column_id), "
        "       fk.update_referential_action_desc, fk.delete_referential_action_desc "
        "FROM sys.foreign_keys fk JOIN sys.foreign_key_columns fkc ON fkc.constraint_object_id = fk.object_id "
        "WHERE fk.schema_id = SCHEMA_ID() "
        "ORDER BY fk.parent_object_id, fk.name COLLATE Latin1_General_BIN2, fkc.constraint_column_id", {});
    if (!fks) return std::unexpected(fks.error());
    for (auto& r : fks->rows) {
        Table* t = find(r[0]);
        if (!t) continue;
        const std::string name = text_of(r[1]);
        if (t->foreign_keys.empty() || t->foreign_keys.back().name != name) {
            ForeignKey fk;
            fk.name = name;
            fk.ref_table = text_of(r[2]);
            fk.on_update = rule(text_of(r[5]));
            fk.on_delete = rule(text_of(r[6]));
            t->foreign_keys.push_back(std::move(fk));
        }
        t->foreign_keys.back().columns.push_back(text_of(r[3]));
        t->foreign_keys.back().ref_columns.push_back(text_of(r[4]));
    }
    return s;
}

// ── The engine ────────────────────────────────────────────────────────────────
class MsEngine final : public Engine {
public:
    std::string id() const override { return "mssql"; }
    std::string name() const override { return "SQL Server"; }
    std::string version() const override { init_once(); const char* v = dbversion(); return v ? v : "FreeTDS"; }
    Dialect dialect() const override { return Dialect::SQLServer; }
    Capabilities caps() const override {
        Capabilities c;
        c.needs_server = true;
        c.transactional_ddl = true;
        c.returning = false;   // OUTPUT INSERTED.x, not RETURNING
        c.schemas = true;
        c.users_privileges = true;
        c.strict_types = true;
        c.named_foreign_keys = true;
        c.partial_indexes = true;   // filtered indexes
        c.ident_quote = '"';        // with QUOTED_IDENTIFIER ON, which open() sets
        c.autoincrement = "IDENTITY";
        return c;
    }

    std::expected<std::unique_ptr<Connection>, Error> open(const ConnectParams& p) override {
        init_once();
        LOGINREC* login = dblogin();
        if (!login) return std::unexpected(Error{Error::Code::Internal, "no login record"});
        DBSETLUSER(login, p.user.c_str());
        DBSETLPWD(login, p.password.c_str());
        DBSETLAPP(login, "Acorn");
        DBSETLCHARSET(login, "UTF-8");
        if (!p.database.empty()) DBSETLDBNAME(login, p.database.c_str());
        dbsetlversion(login, DBVERSION_74);
        const std::string server = (p.host.empty() ? std::string("127.0.0.1") : p.host) + ":" +
                                   std::to_string(p.port > 0 ? p.port : 1433);
        Sink s;
        t_sink = &s;
        DBPROCESS* proc = dbopen(login, server.c_str());
        t_sink = nullptr;
        dbloginfree(login);
        if (!proc) {
            Error e = error_of(s, "could not connect");
            if (s.msgno == 4060) e.message = "Unknown database '" + p.database + "' -- " + e.message;
            return std::unexpected(std::move(e));
        }
        auto c = std::make_unique<MsConnection>(proc, p.read_only);
        // ANSI behaviour (what "double quotes are names" and indexed views
        // need) and no 4 KB cap on long text and blobs.
        std::string setup = "SET QUOTED_IDENTIFIER ON; SET ANSI_NULLS ON; SET ANSI_PADDING ON; "
                            "SET ANSI_WARNINGS ON; SET CONCAT_NULL_YIELDS_NULL ON; SET ARITHABORT ON; "
                            "SET ANSI_NULL_DFLT_ON ON; "   // a column says NOT NULL to be NOT NULL
                            "SET TEXTSIZE 2147483647;";
        if (p.read_only) setup += " SET IMPLICIT_TRANSACTIONS ON;";
        Sink ss;
        if (!c->plain(setup, ss)) return std::unexpected(error_of(ss, "could not set up the session"));
        return c;
    }
};

Engine* create() { return new MsEngine; }
void destroy(Engine* e) { delete e; }

const AcornEngineEntry kEntry{ACORN_ENGINE_ABI, "mssql", &create, &destroy};

} // namespace
} // namespace acorn::db::mssql

ACORN_EXPORT const AcornEngineEntry* acorn_engine_entry(void) {
    return &acorn::db::mssql::kEntry;
}
