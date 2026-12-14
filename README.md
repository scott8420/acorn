# Acorn

**Databases you design by drawing them.** A FileMaker-style database designer
for GNOME, written in C++23 with gtkmm 4.

You draw tables and the relationships between them, lay out forms by drag and
drop, find records by filling in the form itself, and print reports and labels.
Underneath sit real SQL engines -- SQLite, MariaDB / MySQL, PostgreSQL and DuckDB --
so your data is never locked in Acorn's format. The *solution* (layouts,
scripts, reports, labels) lives in its own document, beside the data, and can
point at any engine.

Acorns grow into trees. So do schemas.

> **Status:** connect to SQLite, MySQL / MariaDB, PostgreSQL or DuckDB. Acorn only
> reads a database it didn't make. A database Acorn made -- an SQLite file
> (File -> New Database File, Ctrl+N) or a database on a server (pick the
> server engine, type a name in Database, New Database) -- opens with changes
> allowed, every one through the journal and undoable. Neither ever
> overwrites anything that is already there. Recent connections are
> remembered; server passwords go to the GNOME keyring (libsecret), never to
> a file.

## Engines

Each engine is a plugin, `acorn-engine-<id>.so`, built over that engine's own
C client library and installed to `<prefix>/lib/acorn/engines/`. An engine
whose client library isn't installed simply isn't offered.
To add another database type, see [ENGINES.md](ENGINES.md) (also in the app:
Menu -> How to Add a Database Type).

| Engine | Plugin | Status |
|---|---|---|
| SQLite | `acorn-engine-sqlite.so` (libsqlite3) | working |
| MySQL / MariaDB | `acorn-engine-mariadb.so` (MariaDB Connector/C) | working |
| PostgreSQL | `acorn-engine-postgres.so` (libpq) | working |
| DuckDB | `acorn-engine-duckdb.so` (libduckdb) | read-only: open and browse `.duckdb` files |

DuckDB has no Fedora package: download `libduckdb-linux-amd64.zip` (or
`-arm64`) from [DuckDB's releases](https://github.com/duckdb/duckdb/releases),
put `duckdb.h` in `/usr/local/include` and `libduckdb.so` in `/usr/local/lib`,
run `sudo ldconfig`, then build. Without it the DuckDB plugin is simply skipped.

How Acorn knows it made a database: an SQLite file carries
`PRAGMA application_id` 'Acor'; a server database carries a one-row table,
`acorn_stamp` (`made_by = 'Acorn'`), which Acorn never shows. The stamp is
read on a read-only connection before anything is opened for writing.

The MySQL / MariaDB plugin tells the two apart when it connects and uses the
right SQL for each (accounts differ the most). Tested with MySQL 8.0 and
MariaDB 10.11.

Acorn SQL uses `?` placeholders on every engine (rewritten to `$n` for
PostgreSQL), and values are always bound, never spliced into the SQL.

### Passwords

A typed server password stays in its box while Acorn is open (so a retry
needs no retyping) and is never written to a file. With
"Remember the password in the GNOME keyring" ticked, it is stored in the
Secret Service under `io.github.scott8420.Acorn.Connection` -- visible and
deletable in Seahorse ("Passwords and Keys"). The recent-connections list
(`~/.local/share/acorn/connections.json`) holds engine, host, port, database
and user only. Forgetting a recent (its x) also removes its stored password.
`ACORN_TEST_KEYRING=1 ./build/acorn_selftest` adds a keyring round-trip (one
test entry, user `acorn_selftest`, removed again).

### Testing against servers

`./build/acorn_selftest` runs the db suite on SQLite always, and on a server
only when you name one:

```bash
ACORN_TEST_MARIADB="host=127.0.0.1 port=3306 user=acorn password=..." \
ACORN_TEST_POSTGRES="host=127.0.0.1 port=5432 user=acorn password=..." \
./build/acorn_selftest
```

`ACORN_TEST_MARIADB` takes a MySQL server too. Name the account `acorn`:
the Accounts tests look for it. The user needs the right to create databases. The test creates
`acorn_selftest_<pid>` (and, for New Database, `acorn_selftest_<pid>_new`),
works only inside them, and drops them. Without a
variable that engine is reported *skipped*.

## Build

```bash
# Fedora
sudo dnf install gtkmm4.0-devel spdlog-devel libsecret-devel cmake gcc-c++ ninja-build \
                 sqlite-devel mariadb-connector-c-devel libpq-devel
./build.sh
./build/acorn_selftest
```

## Install

```bash
./install.sh            # to ~/.local, no sudo
./install.sh --system   # to /usr/local
./uninstall.sh          # removes exactly what install.sh wrote
```

## License

MIT. See `LICENSE`.
