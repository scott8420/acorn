# Acorn

**Databases you design by drawing them.** A FileMaker-style database designer
for GNOME, written in C++23 with gtkmm 4.

You draw tables and the relationships between them, lay out forms by drag and
drop, find records by filling in the form itself, and print reports and labels.
Underneath sit real SQL engines -- SQLite, MariaDB / MySQL, PostgreSQL, DuckDB
and SQL Server --
so your data is never locked in Acorn's format. The *solution* (layouts,
scripts, reports, labels) lives in its own document, beside the data, and can
point at any engine.

Acorns grow into trees. So do schemas.

> **Status:** connect to SQLite, MySQL / MariaDB, PostgreSQL, DuckDB or SQL Server. Acorn only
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
| SQL Server | `acorn-engine-mssql.so` (FreeTDS) | read-only: list, open and browse databases |

DuckDB and SQL Server are read-only for now: Acorn opens, browses, finds,
prints and exports, but never changes them or makes new ones. SQL Server
itself has no ARM build, so on a Raspberry Pi Acorn connects to one running
on another machine. Build steps for every engine are under [Build](#build).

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
ACORN_TEST_MSSQL="host=127.0.0.1 port=1433 user=acorn password=..." \
./build/acorn_selftest
```

`ACORN_TEST_MARIADB` takes a MySQL server too. Name the account `acorn`:
the Accounts tests look for it. The user needs the right to create databases. The test creates
`acorn_selftest_<pid>` (and, for New Database, `acorn_selftest_<pid>_new`),
works only inside them, and drops them. Without a
variable that engine is reported *skipped*.

## Build

The app itself needs gtkmm 4, spdlog and libsecret. Each database engine is a
plugin with its own client library, and each one is optional: leave a library
out and that engine simply isn't built.

**Fedora**

```bash
# the app
sudo dnf install gtkmm4.0-devel spdlog-devel libsecret-devel cmake gcc-c++ ninja-build pkgconf-pkg-config
# the engines you want
sudo dnf install sqlite-devel                  # SQLite
sudo dnf install mariadb-connector-c-devel     # MySQL / MariaDB
sudo dnf install libpq-devel                   # PostgreSQL
sudo dnf install freetds-devel                 # SQL Server
```

**Ubuntu / Debian**

```bash
# the app
sudo apt install libgtkmm-4.0-dev libspdlog-dev libsecret-1-dev cmake g++ ninja-build pkg-config
# the engines you want
sudo apt install libsqlite3-dev                # SQLite
sudo apt install libmariadb-dev                # MySQL / MariaDB
sudo apt install libpq-dev                     # PostgreSQL
sudo apt install freetds-dev                   # SQL Server
```

**DuckDB** (either distro): there is no package, so take the library from
[DuckDB's releases](https://github.com/duckdb/duckdb/releases). Acorn is
tested with 1.5.6. Use `arm64` instead of `amd64` on a Raspberry Pi or other
ARM machine.

```bash
curl -LO https://github.com/duckdb/duckdb/releases/download/v1.5.6/libduckdb-linux-amd64.zip
unzip libduckdb-linux-amd64.zip duckdb.h libduckdb.so
sudo install -m 644 duckdb.h /usr/local/include/
sudo install -m 755 libduckdb.so /usr/local/lib/
sudo ldconfig
```

Then build and test:

```bash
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
