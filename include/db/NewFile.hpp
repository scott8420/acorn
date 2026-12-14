// db/NewFile.hpp -- make a new, empty database file (s005a).
//
// The one place Acorn creates a database. It NEVER touches an existing file:
// if anything is at the path -- a database, an empty file, a directory -- it
// refuses with Error::Code::Exists and leaves it alone. On success the file
// is a valid, empty database stamped with Acorn's application id (so `file`
// and other tools see a real SQLite database, not a zero-byte file), and the
// connection that made it is closed again: the caller opens it the normal
// way. If the create fails part-way, a file it made is removed.
#pragma once

#include "db/Engine.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace acorn::db {

// SQLite's PRAGMA application_id for files Acorn made: 'A' 'c' 'o' 'r'.
inline constexpr int kAcornApplicationId = 0x41636F72;

std::expected<void, Error> new_file(Engine& engine, const std::filesystem::path& path);

// A server database Acorn made carries this one-row table (made_by =
// 'Acorn'): the server's version of the SQLite stamp. The server engines
// leave it out of the schema, so no page ever shows it.
inline constexpr const char* kStampTable = "acorn_stamp";

// Make a new, empty database on a server (MySQL / MariaDB / PostgreSQL) and
// stamp it. Like new_file it NEVER touches an existing database: a name that
// is taken is refused with Error::Code::Exists. `server` says where and as
// whom (its `database` is ignored); a database it made and couldn't stamp is
// dropped again. The caller opens it the normal way.
std::expected<void, Error> new_server_database(Engine& engine, ConnectParams server, const std::string& name);

// "" when `name` will do for a new database on `d`, else why not, in words.
std::string check_database_name(Dialect d, const std::string& name);

// Whether Acorn makes (and so may change) databases of this kind: SQLite files,
// MySQL / MariaDB and PostgreSQL. DuckDB and SQL Server are read-only for now.
inline bool can_make_databases(Dialect d) {
    return d == Dialect::SQLite || d == Dialect::MariaDB || d == Dialect::PostgreSQL;
}

// Did Acorn make this database? (SQLite: the application id; a server: the
// stamp table.) Asked on the read-only connection, before anything is opened
// writable -- the one gate between "only reads" and "changes allowed".
bool acorn_made(Connection& c, Dialect d);

// The databases on a server this account can open, system ones left out,
// sorted by name. `acorn` is known on MySQL / MariaDB (one query finds every
// stamp); on PostgreSQL it stays false (each database is its own connection).
struct DatabaseInfo {
    std::string name;
    bool        acorn = false;
    bool        known = true;    // false: Acorn didn't look (PostgreSQL)
};
std::expected<std::vector<DatabaseInfo>, Error> list_databases(Engine& engine, ConnectParams server);

} // namespace acorn::db
