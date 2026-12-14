// acorn-engine-duckdb -- DuckDB files over libduckdb's C API. Links only
// libduckdb + acorn_db.
//
// A DuckDB database is one file, like SQLite: Connect uses `path`. Read-only
// is DuckDB's own access_mode=READ_ONLY, which refuses every write. Values are
// always bound (DuckDB takes `?` itself), and duckdb_prepare refuses a second
// statement in one string.
//
// Result values: integers -> Integer (UBIGINT past INT64_MAX and HUGEINT ->
// Text), FLOAT/DOUBLE -> Real, BLOB -> Blob, VARCHAR -> Text; DECIMAL, dates
// and times -> Text in DuckDB's own spelling (DECIMAL stays exact, as on the
// servers). Anything more exotic (LIST, STRUCT, ...) -> Text naming its type.
#include "db/Engine.hpp"
#include "db/Plugin.hpp"
#include "db/Types.hpp"

#include <duckdb.h>

#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstring>
#include <map>

namespace acorn::db::duckdb {
namespace {

Error::Code code_for(duckdb_error_type t, const std::string& msg) {
    switch (t) {
    case DUCKDB_ERROR_CONSTRAINT: return Error::Code::Constraint;
    case DUCKDB_ERROR_TRANSACTION: return Error::Code::Busy;
    case DUCKDB_ERROR_PARSER: case DUCKDB_ERROR_CATALOG: case DUCKDB_ERROR_BINDER: return Error::Code::Syntax;
    case DUCKDB_ERROR_IO: return Error::Code::Open;
    case DUCKDB_ERROR_PERMISSION: return Error::Code::ReadOnly;
    default: break;
    }
    if (msg.find("read-only") != std::string::npos || msg.find("read only") != std::string::npos)
        return Error::Code::ReadOnly;
    if (msg.find("Constraint Error") != std::string::npos) return Error::Code::Constraint;
    // A failed prepare carries no type, only the words: "Parser Error: ...".
    for (const char* w : {"Parser Error", "Catalog Error", "Binder Error"})
        if (msg.rfind(w, 0) == 0) return Error::Code::Syntax;
    return Error::Code::Internal;
}

std::string two(int v) { char b[8]; std::snprintf(b, sizeof b, "%02d", v); return b; }

std::string date_text(duckdb_date d) {
    auto s = duckdb_from_date(d);
    char b[24];
    std::snprintf(b, sizeof b, "%04d-%02d-%02d", static_cast<int>(s.year), static_cast<int>(s.month),
                  static_cast<int>(s.day));
    return b;
}
std::string time_text(duckdb_time t) {
    auto s = duckdb_from_time(t);
    std::string out = two(s.hour) + ":" + two(s.min) + ":" + two(s.sec);
    if (s.micros) { char b[16]; std::snprintf(b, sizeof b, ".%06d", static_cast<int>(s.micros)); out += b; }
    return out;
}
std::string timestamp_text(duckdb_timestamp ts) {
    auto s = duckdb_from_timestamp(ts);
    duckdb_date d;
    (void)d;
    char b[24];
    std::snprintf(b, sizeof b, "%04d-%02d-%02d ", static_cast<int>(s.date.year), static_cast<int>(s.date.month),
                  static_cast<int>(s.date.day));
    std::string out = b + two(s.time.hour) + ":" + two(s.time.min) + ":" + two(s.time.sec);
    if (s.time.micros) { std::snprintf(b, sizeof b, ".%06d", static_cast<int>(s.time.micros)); out += b; }
    return out;
}

// A 128-bit integer in decimal.
std::string int128_text(std::uint64_t lo, std::int64_t hi) {
    const bool neg = hi < 0;
    unsigned __int128 v = (static_cast<unsigned __int128>(static_cast<std::uint64_t>(hi)) << 64) | lo;
    if (neg) v = ~v + 1;
    if (v == 0) return "0";
    std::string s;
    while (v) { s.insert(s.begin(), static_cast<char>('0' + static_cast<int>(v % 10))); v /= 10; }
    return neg ? "-" + s : s;
}

std::string with_scale(std::string digits, int scale) {
    if (scale <= 0) return digits;
    bool neg = !digits.empty() && digits[0] == '-';
    if (neg) digits.erase(0, 1);
    while (static_cast<int>(digits.size()) <= scale) digits.insert(digits.begin(), '0');
    digits.insert(digits.end() - scale, '.');
    return neg ? "-" + digits : digits;
}

std::string str_of(duckdb_string_t& s) {
    return std::string(duckdb_string_t_data(&s), duckdb_string_t_length(s));
}

const char* type_name(duckdb_type t) {
    switch (t) {
    case DUCKDB_TYPE_BOOLEAN: return "boolean";
    case DUCKDB_TYPE_TINYINT: return "tinyint"; case DUCKDB_TYPE_SMALLINT: return "smallint";
    case DUCKDB_TYPE_INTEGER: return "integer"; case DUCKDB_TYPE_BIGINT: return "bigint";
    case DUCKDB_TYPE_UTINYINT: return "utinyint"; case DUCKDB_TYPE_USMALLINT: return "usmallint";
    case DUCKDB_TYPE_UINTEGER: return "uinteger"; case DUCKDB_TYPE_UBIGINT: return "ubigint";
    case DUCKDB_TYPE_HUGEINT: return "hugeint";
    case DUCKDB_TYPE_FLOAT: return "float"; case DUCKDB_TYPE_DOUBLE: return "double";
    case DUCKDB_TYPE_DECIMAL: return "decimal";
    case DUCKDB_TYPE_VARCHAR: return "varchar"; case DUCKDB_TYPE_BLOB: return "blob";
    case DUCKDB_TYPE_DATE: return "date"; case DUCKDB_TYPE_TIME: return "time";
    case DUCKDB_TYPE_TIMESTAMP: return "timestamp";
    default: return "";
    }
}

class DuckConnection final : public Connection {
public:
    DuckConnection(duckdb_database db, duckdb_connection c, bool ro) : db_(db), c_(c), ro_(ro) {}
    ~DuckConnection() override { duckdb_disconnect(&c_); duckdb_close(&db_); }

    bool read_only() const override { return ro_; }
    std::string quote_ident(const std::string& n) const override { return quote_ident_with('"', n); }

    std::expected<Result, Error> query(const std::string& sql, const std::vector<Value>& params) override {
        duckdb_prepared_statement st = nullptr;
        struct Guard {
            duckdb_prepared_statement* s;
            ~Guard() { duckdb_destroy_prepare(s); }
        } g{&st};
        if (duckdb_prepare(c_, sql.c_str(), &st) == DuckDBError) {
            const std::string m = st && duckdb_prepare_error(st) ? duckdb_prepare_error(st) : "could not prepare";
            return std::unexpected(Error{code_for(DUCKDB_ERROR_INVALID, m), m});
        }
        const idx_t want = duckdb_nparams(st);
        if (want != params.size())
            return std::unexpected(Error{Error::Code::Syntax, "statement has " + std::to_string(want) +
                                                              " parameter(s), " + std::to_string(params.size()) + " given"});
        for (idx_t i = 0; i < want; ++i) {
            const Value& v = params[i];
            duckdb_state ok = DuckDBSuccess;
            switch (v.kind()) {
            case Value::Kind::Null: ok = duckdb_bind_null(st, i + 1); break;
            case Value::Kind::Integer: ok = duckdb_bind_int64(st, i + 1, *v.as_int()); break;
            case Value::Kind::Real: ok = duckdb_bind_double(st, i + 1, *v.as_real()); break;
            case Value::Kind::Text:
                ok = duckdb_bind_varchar_length(st, i + 1, v.as_text()->data(), v.as_text()->size()); break;
            case Value::Kind::Blob:
                ok = duckdb_bind_blob(st, i + 1, v.as_blob()->data(), v.as_blob()->size()); break;
            }
            if (ok == DuckDBError) return std::unexpected(Error{Error::Code::Syntax, "could not bind value " + std::to_string(i + 1)});
        }
        duckdb_result res;
        if (duckdb_execute_prepared(st, &res) == DuckDBError) {
            const std::string m = duckdb_result_error(&res) ? duckdb_result_error(&res) : "failed";
            const auto t = duckdb_result_error_type(&res);
            duckdb_destroy_result(&res);
            return std::unexpected(Error{code_for(t, m), m});
        }
        Result r;
        const idx_t n = duckdb_column_count(&res);
        // A statement that returns no rows of its own (INSERT, CREATE ...)
        // reports one "Count" column; rows_changed says how many.
        r.affected = static_cast<std::int64_t>(duckdb_rows_changed(&res));
        const bool counted = n == 1 && std::strcmp(duckdb_column_name(&res, 0), "Count") == 0 &&
                             !starts_select(sql);
        if (counted) { duckdb_destroy_result(&res); return r; }

        std::vector<duckdb_type> types(n);
        std::vector<duckdb_logical_type> logical(n);
        for (idx_t c = 0; c < n; ++c) {
            types[c] = duckdb_column_type(&res, c);
            logical[c] = duckdb_column_logical_type(&res, c);
            r.columns.push_back({duckdb_column_name(&res, c), type_name(types[c])});
        }
        for (;;) {
            duckdb_data_chunk chunk = duckdb_fetch_chunk(res);
            if (!chunk) break;
            const idx_t rows = duckdb_data_chunk_get_size(chunk);
            if (rows == 0) { duckdb_destroy_data_chunk(&chunk); break; }
            const std::size_t base = r.rows.size();
            r.rows.resize(base + rows);
            for (idx_t c = 0; c < n; ++c) {
                duckdb_vector vec = duckdb_data_chunk_get_vector(chunk, c);
                void* data = duckdb_vector_get_data(vec);
                std::uint64_t* valid = duckdb_vector_get_validity(vec);
                for (idx_t row = 0; row < rows; ++row) {
                    Row& out = r.rows[base + row];
                    if (out.size() < n) out.reserve(n);
                    if (valid && !duckdb_validity_row_is_valid(valid, row)) { out.emplace_back(); continue; }
                    out.push_back(cell(types[c], logical[c], data, row));
                }
            }
            duckdb_destroy_data_chunk(&chunk);
        }
        for (auto& l : logical) duckdb_destroy_logical_type(&l);
        duckdb_destroy_result(&res);
        return r;
    }

    std::expected<Schema, Error> introspect() override;

private:
    static bool starts_select(const std::string& sql) {
        std::size_t i = sql.find_first_not_of(" \t\r\n(");
        if (i == std::string::npos) return false;
        auto w = sql.substr(i, 6);
        for (auto& ch : w) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return w.rfind("SELECT", 0) == 0 || w.rfind("WITH", 0) == 0 || w.rfind("PRAGMA", 0) == 0 ||
               w.rfind("SHOW", 0) == 0 || w.rfind("VALUES", 0) == 0 || w.rfind("FROM", 0) == 0;
    }

    static Value cell(duckdb_type t, duckdb_logical_type lt, void* data, idx_t row) {
        switch (t) {
        case DUCKDB_TYPE_BOOLEAN: return Value(std::int64_t{static_cast<bool*>(data)[row] ? 1 : 0});
        case DUCKDB_TYPE_TINYINT: return Value(std::int64_t{static_cast<std::int8_t*>(data)[row]});
        case DUCKDB_TYPE_SMALLINT: return Value(std::int64_t{static_cast<std::int16_t*>(data)[row]});
        case DUCKDB_TYPE_INTEGER: return Value(std::int64_t{static_cast<std::int32_t*>(data)[row]});
        case DUCKDB_TYPE_BIGINT: return Value(std::int64_t{static_cast<std::int64_t*>(data)[row]});
        case DUCKDB_TYPE_UTINYINT: return Value(std::int64_t{static_cast<std::uint8_t*>(data)[row]});
        case DUCKDB_TYPE_USMALLINT: return Value(std::int64_t{static_cast<std::uint16_t*>(data)[row]});
        case DUCKDB_TYPE_UINTEGER: return Value(std::int64_t{static_cast<std::uint32_t*>(data)[row]});
        case DUCKDB_TYPE_UBIGINT: {
            const auto u = static_cast<std::uint64_t*>(data)[row];
            if (u > static_cast<std::uint64_t>(INT64_MAX)) return Value(std::to_string(u));
            return Value(static_cast<std::int64_t>(u));
        }
        case DUCKDB_TYPE_HUGEINT: {
            const auto h = static_cast<duckdb_hugeint*>(data)[row];
            return Value(int128_text(h.lower, h.upper));
        }
        case DUCKDB_TYPE_FLOAT: return Value(double{static_cast<float*>(data)[row]});
        case DUCKDB_TYPE_DOUBLE: return Value(static_cast<double*>(data)[row]);
        case DUCKDB_TYPE_DECIMAL: {
            const int scale = duckdb_decimal_scale(lt);
            switch (duckdb_decimal_internal_type(lt)) {
            case DUCKDB_TYPE_SMALLINT: return Value(with_scale(std::to_string(static_cast<std::int16_t*>(data)[row]), scale));
            case DUCKDB_TYPE_INTEGER: return Value(with_scale(std::to_string(static_cast<std::int32_t*>(data)[row]), scale));
            case DUCKDB_TYPE_BIGINT: return Value(with_scale(std::to_string(static_cast<std::int64_t*>(data)[row]), scale));
            default: {
                const auto h = static_cast<duckdb_hugeint*>(data)[row];
                return Value(with_scale(int128_text(h.lower, h.upper), scale));
            }
            }
        }
        case DUCKDB_TYPE_VARCHAR: return Value(str_of(static_cast<duckdb_string_t*>(data)[row]));
        case DUCKDB_TYPE_BLOB: {
            const std::string s = str_of(static_cast<duckdb_string_t*>(data)[row]);
            return Value(Blob(s.begin(), s.end()));
        }
        case DUCKDB_TYPE_DATE: return Value(date_text(static_cast<duckdb_date*>(data)[row]));
        case DUCKDB_TYPE_TIME: return Value(time_text(static_cast<duckdb_time*>(data)[row]));
        case DUCKDB_TYPE_TIMESTAMP: return Value(timestamp_text(static_cast<duckdb_timestamp*>(data)[row]));
        case DUCKDB_TYPE_ENUM: {
            idx_t i = 0;
            switch (duckdb_enum_internal_type(lt)) {
            case DUCKDB_TYPE_UTINYINT: i = static_cast<std::uint8_t*>(data)[row]; break;
            case DUCKDB_TYPE_USMALLINT: i = static_cast<std::uint16_t*>(data)[row]; break;
            default: i = static_cast<std::uint32_t*>(data)[row]; break;
            }
            char* s = duckdb_enum_dictionary_value(lt, i);
            Value v(std::string(s ? s : ""));
            duckdb_free(s);
            return v;
        }
        default: return Value(std::string("(a DuckDB value Acorn can't show)"));
        }
    }

    duckdb_database db_;
    duckdb_connection c_;
    bool ro_;
};

// Tables, columns, keys and links from DuckDB's own catalog functions, four
// queries for the whole database. The stamp table (acorn_stamp) is left out.
std::expected<Schema, Error> DuckConnection::introspect() {
    Schema s;
    auto objs = query(
        "SELECT table_name, 'table' FROM duckdb_tables() "
        "WHERE database_name = current_database() AND schema_name = current_schema() AND NOT internal "
        "AND table_name <> 'acorn_stamp' "
        "UNION ALL SELECT view_name, 'view' FROM duckdb_views() "
        "WHERE database_name = current_database() AND schema_name = current_schema() AND NOT internal "
        "ORDER BY 2, 1", {});
    if (!objs) return std::unexpected(objs.error());
    std::map<std::string, std::size_t> at;
    for (auto& o : objs->rows) {
        Table t;
        t.name = *o[0].as_text();
        t.kind = *o[1].as_text() == "view" ? Table::Kind::View : Table::Kind::Table;
        at[t.name] = s.tables.size();
        s.tables.push_back(std::move(t));
    }
    if (s.tables.empty()) return s;
    auto find = [&](const Value& v) -> Table* {
        const auto* n = v.as_text();
        auto it = n ? at.find(*n) : at.end();
        return it == at.end() ? nullptr : &s.tables[it->second];
    };

    auto cols = query(
        "SELECT table_name, column_name, data_type, is_nullable, column_default FROM duckdb_columns() "
        "WHERE database_name = current_database() AND schema_name = current_schema() AND NOT internal "
        "ORDER BY table_name, column_index", {});
    if (!cols) return std::unexpected(cols.error());
    for (auto& c : cols->rows) {
        Table* t = find(c[0]);
        if (!t) continue;
        Column col;
        col.name = *c[1].as_text();
        col.decl_type = *c[2].as_text();
        col.type = map_type(Dialect::DuckDB, col.decl_type);
        col.nullable = c[3].as_int().value_or(1) != 0;
        if (auto d = c[4].as_text()) col.default_sql = *d;
        col.auto_increment = col.default_sql && col.default_sql->rfind("nextval(", 0) == 0;
        t->columns.push_back(std::move(col));
    }

    // Keys and links: one row per column of each constraint, in order.
    auto cons = query(
        "SELECT table_name, constraint_type, constraint_name, "
        "       unnest(constraint_column_names), generate_subscripts(constraint_column_names, 1), "
        "       referenced_table, unnest(referenced_column_names) "
        "FROM duckdb_constraints() "
        "WHERE database_name = current_database() AND schema_name = current_schema() "
        "  AND constraint_type IN ('PRIMARY KEY', 'FOREIGN KEY', 'UNIQUE') "
        "ORDER BY table_name, constraint_type, constraint_name, 5", {});
    if (!cons) return std::unexpected(cons.error());
    for (auto& k : cons->rows) {
        Table* t = find(k[0]);
        if (!t || t->kind != Table::Kind::Table) continue;
        const std::string type = *k[1].as_text();
        const std::string name = k[2].as_text() ? *k[2].as_text() : "";
        const std::string col = k[3].as_text() ? *k[3].as_text() : "";
        const int pos = static_cast<int>(k[4].as_int().value_or(0));
        if (type == "PRIMARY KEY") {
            for (auto& c : t->columns) if (c.name == col) c.pk_position = pos;
            // The key's own index: duckdb_indexes() leaves it out.
            if (t->indexes.empty() || t->indexes.back().name != name) {
                Index ix;
                ix.name = name;
                ix.unique = true;
                ix.primary = true;
                t->indexes.push_back(std::move(ix));
            }
            t->indexes.back().columns.push_back(col);
        } else if (type == "UNIQUE") {
            if (t->indexes.empty() || t->indexes.back().name != name) {
                Index ix;
                ix.name = name;
                ix.unique = true;
                t->indexes.push_back(std::move(ix));
            }
            t->indexes.back().columns.push_back(col);
        } else {
            if (t->foreign_keys.empty() || t->foreign_keys.back().name != name) {
                ForeignKey fk;
                fk.name = name;
                fk.ref_table = k[5].as_text() ? *k[5].as_text() : "";
                fk.on_update = "NO ACTION";   // DuckDB has no other rule
                fk.on_delete = "NO ACTION";
                t->foreign_keys.push_back(std::move(fk));
            }
            t->foreign_keys.back().columns.push_back(col);
            t->foreign_keys.back().ref_columns.push_back(k[6].as_text() ? *k[6].as_text() : "");
        }
    }

    // CREATE INDEX indexes: their columns from "expressions" ([a, "b c"]).
    auto idx = query(
        "SELECT table_name, index_name, is_unique, CAST(expressions AS VARCHAR) FROM duckdb_indexes() "
        "WHERE database_name = current_database() AND schema_name = current_schema() "
        "ORDER BY table_name, index_name", {});
    if (!idx) return std::unexpected(idx.error());
    for (auto& i : idx->rows) {
        Table* t = find(i[0]);
        if (!t || t->kind != Table::Kind::Table) continue;
        Index ix;
        ix.name = *i[1].as_text();
        ix.unique = i[2].as_int().value_or(0) != 0;
        std::string e = i[3].as_text() ? *i[3].as_text() : "";
        if (!e.empty() && e.front() == '[') e = e.substr(1, e.size() - 2);
        std::size_t p = 0;
        while (p <= e.size()) {
            auto q = e.find(", ", p);
            std::string part = e.substr(p, q == std::string::npos ? std::string::npos : q - p);
            if (part.size() >= 2 && part.front() == '\'' && part.back() == '\'') part = part.substr(1, part.size() - 2);
            if (part.size() >= 2 && part.front() == '"' && part.back() == '"') {
                std::string un;
                for (std::size_t j = 1; j + 1 < part.size(); ++j) {
                    un += part[j];
                    if (part[j] == '"' && part[j + 1] == '"') ++j;
                }
                part = un;
            }
            if (!part.empty()) ix.columns.push_back(part);
            if (q == std::string::npos) break;
            p = q + 2;
        }
        t->indexes.push_back(std::move(ix));
    }
    return s;
}

class DuckEngine final : public Engine {
public:
    std::string id() const override { return "duckdb"; }
    std::string name() const override { return "DuckDB"; }
    std::string version() const override { return duckdb_library_version(); }
    Dialect dialect() const override { return Dialect::DuckDB; }
    Capabilities caps() const override {
        Capabilities c;
        c.needs_server = false;
        c.transactional_ddl = true;
        c.returning = true;
        c.schemas = true;
        c.users_privileges = false;
        c.strict_types = true;
        c.named_foreign_keys = false;
        c.partial_indexes = false;
        c.ident_quote = '"';
        c.autoincrement = "DEFAULT nextval(...)";
        return c;
    }

    std::expected<std::unique_ptr<Connection>, Error> open(const ConnectParams& p) override {
        if (p.path.empty()) return std::unexpected(Error{Error::Code::NotFound, "no file name"});
        const bool ro = p.read_only && !p.create;
        if (!p.create) {   // never make a file by accident: a missing one is NotFound
            if (std::FILE* f = std::fopen(p.path.c_str(), "rb")) std::fclose(f);
            else return std::unexpected(Error{Error::Code::NotFound, p.path + ": no such file"});
        }
        duckdb_config cfg = nullptr;
        if (duckdb_create_config(&cfg) == DuckDBError) return std::unexpected(Error{Error::Code::Internal, "no config"});
        duckdb_set_config(cfg, "access_mode", ro ? "READ_ONLY" : "READ_WRITE");
        duckdb_set_config(cfg, "autoinstall_known_extensions", "false");
        duckdb_set_config(cfg, "autoload_known_extensions", "false");
        duckdb_database db = nullptr;
        char* err = nullptr;
        const auto st = duckdb_open_ext(p.path.c_str(), &db, cfg, &err);
        duckdb_destroy_config(&cfg);
        if (st == DuckDBError) {
            std::string m = err ? err : "could not open";
            duckdb_free(err);
            return std::unexpected(Error{Error::Code::Open, p.path + ": " + m});
        }
        duckdb_connection c = nullptr;
        if (duckdb_connect(db, &c) == DuckDBError) {
            duckdb_close(&db);
            return std::unexpected(Error{Error::Code::Open, p.path + ": could not connect"});
        }
        return std::make_unique<DuckConnection>(db, c, ro);
    }
};

Engine* create() { return new DuckEngine; }
void destroy(Engine* e) { delete e; }

const AcornEngineEntry kEntry{ACORN_ENGINE_ABI, "duckdb", &create, &destroy};

} // namespace
} // namespace acorn::db::duckdb

ACORN_EXPORT const AcornEngineEntry* acorn_engine_entry(void) {
    return &acorn::db::duckdb::kEntry;
}
