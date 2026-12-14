#include "db/NewFile.hpp"

#include <cctype>
#include <system_error>

namespace acorn::db {

std::expected<void, Error> new_file(Engine& engine, const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    if (engine.caps().needs_server)
        return std::unexpected(Error{Error::Code::Unsupported, engine.name() + " databases live on a server, not in a file"});
    if (engine.dialect() != Dialect::SQLite)   // DuckDB: Acorn opens its files, read-only, but doesn't make them
        return std::unexpected(Error{Error::Code::Unsupported, "Acorn can open " + engine.name() +
                                     " files but can't make one yet -- New makes an SQLite file"});
    if (path.empty())
        return std::unexpected(Error{Error::Code::NotFound, "no file name"});
    std::error_code ec;
    if (fs::exists(fs::symlink_status(path, ec)) || fs::is_symlink(fs::symlink_status(path, ec)))
        return std::unexpected(Error{Error::Code::Exists, path.string() + " already exists -- Acorn will not overwrite it"});
    if (!path.parent_path().empty() && !fs::is_directory(path.parent_path(), ec))
        return std::unexpected(Error{Error::Code::NotFound, "no such folder: " + path.parent_path().string()});

    const auto drop = [&] { std::error_code e; fs::remove(path, e); };
    ConnectParams p;
    p.path = path.string();
    p.create = true;
    p.read_only = false;
    auto c = engine.open(p);
    if (!c) { drop(); return std::unexpected(c.error()); }
    if (engine.dialect() == Dialect::SQLite) {
        auto r = (*c)->query("PRAGMA application_id = " + std::to_string(kAcornApplicationId));
        if (!r) { c->reset(); drop(); return std::unexpected(r.error()); }
    }
    c->reset();   // closed; the caller opens it the normal way
    if (!fs::exists(path, ec)) return std::unexpected(Error{Error::Code::Internal, "the file was not created"});
    return {};
}

std::string check_database_name(Dialect d, const std::string& name) {
    if (name.empty()) return "Type a name for the new database in the Database box";
    if (std::isspace(static_cast<unsigned char>(name.front())) || std::isspace(static_cast<unsigned char>(name.back())))
        return "A database name can't start or end with a space";
    for (unsigned char ch : name)
        if (ch < 0x20 || ch == 0x7f) return "A database name can't hold a control character";
    if (d == Dialect::MariaDB) {
        if (name.size() > 64) return "A database name can be at most 64 letters";
        if (name.find_first_of("/\\.") != std::string::npos) return "A MySQL / MariaDB database name can't hold / \\ or .";
    } else if (name.size() > 63) {
        return "A database name can be at most 63 letters";
    }
    return {};
}

std::expected<void, Error> new_server_database(Engine& engine, ConnectParams server, const std::string& name) {
    if (!engine.caps().needs_server)
        return std::unexpected(Error{Error::Code::Unsupported, engine.name() + " databases are files -- use New Database File"});
    const Dialect d = engine.dialect();
    if (d != Dialect::MariaDB && d != Dialect::PostgreSQL)   // SQL Server: read-only for now
        return std::unexpected(Error{Error::Code::Unsupported, "Acorn reads " + engine.name() +
                                     " databases but can't make one yet"});
    if (auto why = check_database_name(d, name); !why.empty()) return std::unexpected(Error{Error::Code::Syntax, why});

    // Where to stand while making it: no database on MySQL / MariaDB; on
    // PostgreSQL the maintenance database (template1 if postgres is gone).
    server.read_only = false;
    server.create = false;
    server.database = d == Dialect::PostgreSQL ? "postgres" : "";
    auto admin = engine.open(server);
    if (!admin && d == Dialect::PostgreSQL) { server.database = "template1"; admin = engine.open(server); }
    if (!admin) return std::unexpected(admin.error());
    Connection& a = **admin;

    auto taken = a.query(d == Dialect::PostgreSQL ? "SELECT COUNT(*) FROM pg_database WHERE datname = ?"
                                                  : "SELECT COUNT(*) FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = ?",
                         {Value(name)});
    if (!taken) return std::unexpected(taken.error());
    if (!taken->rows.empty() && taken->rows[0][0].as_int().value_or(0) > 0)
        return std::unexpected(Error{Error::Code::Exists, "there is already a database named " + name +
                                                          " on this server -- Acorn will not touch it"});
    const std::string q = a.quote_ident(name);
    auto made = a.query("CREATE DATABASE " + q + (d == Dialect::PostgreSQL ? " ENCODING 'UTF8' TEMPLATE template0"
                                                                           : " CHARACTER SET utf8mb4"));
    if (!made) {   // a name made by someone else in between is refused by the server too
        if (made.error().code == Error::Code::Constraint || made.error().message.find("exists") != std::string::npos)
            return std::unexpected(Error{Error::Code::Exists, made.error().message});
        return std::unexpected(made.error());
    }

    // Stamp it, from inside. Anything fails: drop the database just made.
    auto stamp = [&]() -> std::expected<void, Error> {
        ConnectParams in = server;
        in.database = name;
        auto c = engine.open(in);
        if (!c) return std::unexpected(c.error());
        const std::string t = (*c)->quote_ident(kStampTable);
        if (auto r = (*c)->query("CREATE TABLE " + t + " (made_by VARCHAR(16) NOT NULL)"); !r) return std::unexpected(r.error());
        if (auto r = (*c)->query("INSERT INTO " + t + " (made_by) VALUES (?)", {Value(std::string("Acorn"))}); !r)
            return std::unexpected(r.error());
        return {};
    }();
    if (!stamp) {
        (void)a.query("DROP DATABASE " + q);
        return std::unexpected(stamp.error());
    }
    return {};
}

bool acorn_made(Connection& c, Dialect d) {
    // DuckDB can't do most of the designer's ALTERs (no CASCADE links, no key
    // changes, nothing altered while an index or link leans on it): read-only.
    if (d == Dialect::DuckDB || d == Dialect::SQLServer) return false;
    if (d == Dialect::SQLite) {
        auto id = c.query("PRAGMA application_id");
        return id && !id->rows.empty() && id->rows[0][0].as_int() == std::int64_t{kAcornApplicationId};
    }
    auto r = c.query("SELECT made_by FROM " + c.quote_ident(kStampTable));   // no table: an error, so not ours
    if (!r || r->rows.size() != 1) return false;
    const auto* t = r->rows[0][0].as_text();
    return t && *t == "Acorn";
}

std::expected<std::vector<DatabaseInfo>, Error> list_databases(Engine& engine, ConnectParams server) {
    if (!engine.caps().needs_server)
        return std::unexpected(Error{Error::Code::Unsupported, engine.name() + " databases are files"});
    const Dialect d = engine.dialect();
    server.read_only = true;
    server.create = false;
    server.database = d == Dialect::PostgreSQL ? "postgres" : d == Dialect::SQLServer ? "master" : "";
    auto c = engine.open(server);
    if (!c && d == Dialect::PostgreSQL) { server.database = "template1"; c = engine.open(server); }
    if (!c) return std::unexpected(c.error());
    auto r = (*c)->query(d == Dialect::SQLServer   // the user's databases (not master, tempdb, model, msdb)
        ? "SELECT name, 0 FROM sys.databases WHERE database_id > 4 AND state = 0 AND HAS_DBACCESS(name) = 1 "
          "ORDER BY name COLLATE Latin1_General_BIN2"
        : d == Dialect::PostgreSQL
        ? "SELECT datname::text, 0 FROM pg_database WHERE NOT datistemplate AND datallowconn "
          "AND has_database_privilege(datname, 'CONNECT') ORDER BY datname::text COLLATE \"C\""
        : "SELECT s.SCHEMA_NAME, EXISTS (SELECT 1 FROM information_schema.TABLES t "
          "  WHERE t.TABLE_SCHEMA = s.SCHEMA_NAME AND t.TABLE_NAME = 'acorn_stamp') "
          "FROM information_schema.SCHEMATA s "
          "WHERE s.SCHEMA_NAME NOT IN ('information_schema', 'mysql', 'performance_schema', 'sys') "
          "ORDER BY BINARY s.SCHEMA_NAME");
    if (!r) return std::unexpected(r.error());
    std::vector<DatabaseInfo> out;
    for (const auto& row : r->rows) {
        const auto* n = row[0].as_text();
        if (!n) continue;
        out.push_back({*n, row[1].as_int().value_or(0) != 0, d != Dialect::PostgreSQL});
    }
    return out;
}

} // namespace acorn::db
