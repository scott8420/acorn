# How to add a database type

Acorn talks to every database through a plugin, a small shared library named
`acorn-engine-<id>.so`. SQLite, MySQL / MariaDB, PostgreSQL, DuckDB and SQL Server
are five such plugins. This page shows how to write another.

There are two cases, and it helps to know which one you're in first:

- **Same SQL, another door.** The database speaks SQL that one of Acorn's
  dialects already covers. For example, a server that is wire-compatible
  with PostgreSQL, or a different client library for MySQL. You only write a
  plugin. Nothing else in Acorn changes.
- **A new flavour of SQL.** The database has its own way of creating tables,
  quoting names, counting keys or handling transactions (DuckDB, Firebird,
  Microsoft SQL Server and so on). You write a plugin, and you also teach
  Acorn's core the new dialect. That second part is listed in step 6.

## 1. What a plugin is

A plugin implements two C++ classes from `include/db/Engine.hpp` and exports
one C function.

- **db::Engine** describes the database and opens connections:
  `id()` ("duckdb"), `name()` ("DuckDB", shown in Connect), `version()` (the
  client library's version), `dialect()`, `caps()` and `open(ConnectParams)`.
- **db::Connection** is one open connection:
  `query(sql, params)`, `introspect()`, `read_only()` and `quote_ident(name)`.

The plugin links only its own client library and `acorn_db`. It never sees
GTK or the rest of the app.

## 2. Start from the closest plugin

Copy the plugin nearest to yours and rename it:

```
engines/sqlite/SqliteEngine.cpp      a file database (libsqlite3)
engines/mariadb/MariadbEngine.cpp    a server, MySQL protocol (libmariadb)
engines/postgres/PostgresEngine.cpp  a server, PostgreSQL protocol (libpq)
engines/duckdb/DuckdbEngine.cpp      a file database with its own dialect (libduckdb)
engines/mssql/MssqlEngine.cpp        a server, SQL Server's TDS protocol (FreeTDS)
```

Each one is a few hundred lines and reads top to bottom: error codes, value
conversion, the Connection, introspection, then the Engine and its entry
point.

## 3. The rules a plugin must keep

- **Values are always bound.** `query()` gets SQL with `?` placeholders and
  a list of values. Bind them through the client library's parameter API;
  never paste a value into the SQL text. If your database wants `$1`, `:a` or
  `@p1`, rewrite the `?` marks the way the PostgreSQL plugin does.
- **One statement per call.** A second statement in one string must fail.
- **Read-only is enforced by the database, not by Acorn.** When
  `ConnectParams::read_only` is true, open the connection so that the server
  or library itself refuses writes (a read-only file open, a read-only
  session, `default_transaction_read_only`). Acorn opens every database this
  way first.
- **Map errors to `Error::Code`.** At least `Open` (can't connect), `NotFound`
  (no such database or file), `ReadOnly`, `Constraint` (unique, not null,
  foreign key) and `Busy`. The journal and the UI use these codes.
- **Return values as `db::Value`:** Null, Integer, Real, Text or Blob. Keep
  exact decimals as Text, like the other plugins do.
- **`introspect()`** reads every table and view in the current database or
  schema: columns (name, declared type, nullable, default, key position,
  auto-increment), the primary key, foreign keys with their ON DELETE and ON
  UPDATE rules, and indexes. It must leave out the table `acorn_stamp`, which
  is Acorn's own mark on a database it made.
- **`caps()`** says what differs: whether it needs a server, whether DDL rolls
  back inside a transaction, `RETURNING`, the identifier quote character and
  the auto-increment words. Acorn reads these instead of checking engine
  names.

## 4. The entry point

At the bottom of the file:

```cpp
Engine* create() { return new MyEngine; }
void destroy(Engine* e) { delete e; }
const AcornEngineEntry kEntry{ACORN_ENGINE_ABI, "mydb", &create, &destroy};

ACORN_EXPORT const AcornEngineEntry* acorn_engine_entry(void) { return &kEntry; }
```

The loader opens every `acorn-engine-*.so` it finds and refuses one whose
`abi` doesn't match `ACORN_ENGINE_ABI` (`include/db/Plugin.hpp`). If you
change the shape of `Engine.hpp`, `Value.hpp` or `Schema.hpp`, bump that
number.

## 5. Build it

In `CMakeLists.txt`, next to the other engines:

```cmake
pkg_check_modules(MYDB IMPORTED_TARGET mydb-client)
if(MYDB_FOUND)
    acorn_engine(mydb engines/mydb/MydbEngine.cpp)
    target_link_libraries(acorn-engine-mydb PRIVATE PkgConfig::MYDB)
else()
    message(STATUS "mydb-client not found -- the MyDB engine will not be built")
endif()
```

A missing client library just means that engine isn't built and isn't
offered. `./build.sh` puts the plugin in `build/engines/`, where the app finds
it; `install.sh` copies it to `<prefix>/lib/acorn/engines/`. You can also
point `ACORN_ENGINE_PATH` at a folder of plugins.

## 6. A new flavour of SQL

If `dialect()` can return one of the existing dialects, skip this step.
Otherwise add your dialect to `enum class Dialect` in `include/db/Types.hpp`,
then build: the compiler will point at most of the places below.

- `src/db/Types.cpp`: its name, and how its declared types ("varchar(40)",
  "numeric") map to Acorn's field kinds and back (`decl_for`).
- `src/db/Journal.cpp`: creating and changing tables (`create_table_sql`,
  `plan_alter`), dropping indexes, starting a transaction, how a new
  record's key comes back.
- `src/db/Convert.cpp`: how a default value is written in SQL.
- `src/db/NewFile.cpp`: making a new database and stamping it (a file
  engine stamps the file; a server engine gets the `acorn_stamp` table), and
  `acorn_made`, which reads that stamp.
- `src/db/Accounts.cpp` and `src/db/JournalAccounts.cpp`: the Accounts page.
  A database without users can say so, as SQLite does.
- `src/Shell_connect.cpp`: the default port shown in Connect.

A plugin may also smooth over small spelling differences itself: the SQL
Server plugin turns Acorn's `LIMIT n OFFSET m` into `OFFSET m ROWS FETCH NEXT
n ROWS ONLY`, so the rest of Acorn needn't know.

A new dialect can start read-only, as DuckDB and SQL Server do: `acorn_made` returns
false for it, so Acorn opens, browses, finds and prints, but never writes.
Then only `Types.cpp` and the plugin itself need work; the rest can follow.

## 7. Test it

`./build/acorn_selftest` runs the same database tests on every engine it
finds. A server engine runs only when you give it a server, for example:

```bash
ACORN_TEST_MARIADB="host=127.0.0.1 port=3306 user=acorn password=..." ./build/acorn_selftest
```

For a new engine, add a line like the MariaDB and PostgreSQL ones near the end
of `src/selftest_db.cpp` (`test_server(e, "ACORN_TEST_MYDB", ...)`). The test
makes a throwaway database, runs every check inside it and drops it again.
When it ends with `0 fail`, the engine is ready.
