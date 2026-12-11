# uniorm

[中文文档](README.zh.md)

A C++20 database access layer with a driver-neutral core, aiming to give the
code above it a single, easy-to-use, high-performance path to the database.
By design, uniorm wraps the database clients (ODBC, OCI, libpq) as backends
and stays backend-neutral itself: the scheme in a connection string selects
the backend, which is then loaded dynamically as a plugin. Three backends
ship: ODBC, built by default, with Oracle OCI and libpq behind build options.
The core handles entity mapping, a member-pointer query builder,
transactions, connection pooling, a statement cache, and async; the backend
handles the actual connections and statement operations.

The full API reference is [docs/design.md](docs/design.md).

## Features

- **Exceptions** — every failure throws from the `uniorm_error` tree
  (`column_not_found`, `type_mismatch`, `mapping_error`, `pool_timeout`); a
  backend failure arrives as `backend::backend_error` carrying the native
  diagnostics (`SQLSTATE` and message on ODBC), and a read no backend can
  serve as `backend::capability_not_supported`
- **UTF-8 internally** — strings travel as narrow bytes (`SQL_C_CHAR` on
  ODBC); conversion from whatever encoding the server speaks stays in the
  backend
- **An optional log hook** (`log.hpp`) — the application sets one sink and the
  library hands it records (`level`, `site`, `message`) for what it absorbs
  instead of throwing, and for the choices it makes in the caller's place: a
  driver's `SQL_SUCCESS_WITH_INFO` diagnostics, a rollback that failed in a
  destructor, a pool connection retired by a failed heartbeat, a libpq session
  that lost a parse, a session the server would not let go, the route a batch
  write took. Nothing is produced until a sink is set, and a bound value never
  reaches one
- **Prepared statements + bind variables** — user values always go through the
  backend's bind call (`SQLBindParameter` on ODBC), never string
  interpolation
- **Statement cache** — LRU keyed by SQL text; `statement_cache_hits()`,
  `statement_cache_misses()`, `statement_cache_size()`,
  `clear_statement_cache()`. A checked-out handle is reset before reuse, and
  ODBC closes a cursor only on a handle that can have left one open, so a
  single-row write pays no extra round trip per call. A streaming
  `result_set` may outlive the
  `connection` that produced it: its check-in closure keeps the backend
  connection alive until the statement is freed, so the handle always releases
  against a live parent (server resources stay until the `result_set` is done)
- **Three access levels** — raw SQL (`execute` / `execute_update` with
  `params`), aggregate projection (`db.query<Row>(sql)`, zero registration),
  entity mapping (`db.query<T>()`)
- **Direct entity binding** — `query<T>::all()/one()` bind result columns
  straight onto entity fields (`SQLBindCol` on ODBC), skipping row
  materialization. Oracle's ODBC driver rejects `SQL_C_SBIGINT`, so int64
  columns there bind and read as decimal text (`SQL_C_CHAR`) and convert in
  the backend; other drivers keep the zero-copy `SQL_C_SBIGINT` path
- **LONG values read whole** — an Oracle `LONG` / `LONG RAW` column describes
  no length, so the OCI backend fetches it one row at a time into a buffer
  that grows and re-executes the query until the value fits, instead of
  truncating it to a fixed define buffer; the length comes back in four bytes
  (`OCIDefineByPos2`), so a value past 65535 bytes is not capped. That growth
  re-read re-executes and skips back by position, which assumes a stable row
  order: a wide LONG query (one that triggers the growth) should carry
  `ORDER BY`, since without it SQL guarantees no order and the skip could land
  on the wrong row
- **Read-ahead that follows the block** — on OCI a fetch of N rows only skips
  the round trip when those N rows are already across the wire, so the fetch
  block is also what the client is asked to hold: `OCI_ATTR_PREFETCH_ROWS` is
  written as each cursor opens, floored at one default block so a one-row-at-a
  time read stays survivable, and set to 1 for a `LONG` cursor. The other two
  backends have no round trip per fetch to shorten, so nothing is asked there
- **Custom type mapping** — specializing `uniorm::converter<T>` names the SQL
  representation a domain type binds as; strict `validate()` compares it
  against the live column type
- **Exact decimals** — `uniorm::decimal_t` holds a fixed-point value (digits
  plus scale), compares by value, allocates nothing per value; DECIMAL/NUMERIC
  columns default to a lossless `std::string` member and a per-column
  `cpp_type` override swaps in `decimal_t`
- **Batch writes** — `db.insert(rows)` and batch `update` / `remove`: one row
  of placeholders sent as an array of parameter sets
  (`SQL_ATTR_PARAMSET_SIZE` on ODBC, the iteration count of one
  `OCIStmtExecute` on OCI), chunked by `paramset_size`, wrapped in a
  transaction when the connection autocommits. A batch `update` / `remove` on
  a server whose array execute counts short of the whole block (psqlODBC),
  costs a round trip per set (libpq), or cannot execute the array write at all
  (the MySQL-wire ODBC connectors, Oracle's ODBC driver) goes as one folded
  statement per
  chunk instead, its rows arriving as seeded `UNION ALL` tuples, as a `VALUES`
  constructor on SQL Server 2008+ and Oracle 23ai+, or, on PostgreSQL 9.4+ over
  a backend that names column types, as one array per column with the values
  written into the text; `docs/design.md` §4.5.2 keeps the shape of each family.
  `batch_write_policy` picks the route by hand
  (`automatic` / `folded` / `columnar`); the columnar route on psqlODBC returns
  a row count short of the rows written
- **RAII transactions** — automatic rollback on destruction
- **Async** (`async.hpp`) — the same synchronous calls as
  `uniorm::async::task<T>`: one session runs one operation at a time, three
  drive actions (`co_await`, `block()`, `start()`), and the four CRUD names also
  take a plain callback
- **Connection pool** — lazy creation, checkout timeout, one shared
  single-threaded maintainer for heartbeats and idle reclamation
- **Schema introspection** — `orm::schema()` and `connection::schema()` hand
  out a `uniorm::schema_meta`: the database name, the tables, and per table its
  columns, primary key, foreign keys and indexes
- **Dialect adaptation** — identifier quoting and paging syntax inferred from
  what the server reports about itself (`SQL_DBMS_NAME` on ODBC: backticks +
  LIMIT/OFFSET for MySQL/MariaDB, ANSI otherwise), plus an identifier spelling
  policy: `keep` (default), `lower` or `upper`
- **Code generation** — `uniorm-gen` reads a live schema, or a DDL file, and
  generates entity structs plus registration functions (TOML overrides for
  types, class names, skipped tables)
- **Pluggable backends** — the connection-string scheme selects the backend
  (`odbc://...`, `oracle://...`, `postgresql://...`, or a bare ODBC string for
  compatibility). A `connection_spec` — scheme, target, user, password — is the
  alternative spelling, handed to that backend unfilled so it writes its own
  dialect's words. Catalog reads are part of the same interface.

## Requirements

- A C++20 compiler; the build asks for nothing but `cxx_std_20`
- CMake ≥ 3.21
- unixODBC (`find_package(ODBC)`) and an ODBC driver for the target database,
  only while `UNIORM_BACKEND_ODBC=ON`
- Oracle Call Interface (an Instant Client, or a full client's SDK), only while
  `UNIORM_BACKEND_ORACLE_OCI=ON`; `OCI_ROOT` or `ORACLE_HOME` points at the tree
- libpq (`find_package(PostgreSQL)`), only while `UNIORM_BACKEND_LIBPQ=ON`

## Building

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
```

| Option | Default | Description |
| --- | --- | --- |
| `CMAKE_BUILD_TYPE` | `Debug` | Debug / Release / RelWithDebInfo / MinSizeRel |
| `UNIORM_BUILD_TESTS` | `ON` | Build unit/integration/perf tests |
| `UNIORM_BUILD_TOOLS` | `ON` | Build tools (`uniorm-gen`) |
| `UNIORM_BACKEND_ODBC` | `ON` | Build the ODBC backend plugin (`libuniorm_odbc.so`); off leaves a core-only library with no backend, and `UNIORM_BUILD_TOOLS=ON` is then a configure error |
| `UNIORM_BACKEND_ORACLE_OCI` | `OFF` | Build the Oracle OCI backend (target `uniorm_oracle_oci`, loaded as `libuniorm_oracle`); needs Oracle Call Interface on the machine configuring it |
| `UNIORM_BACKEND_LIBPQ` | `OFF` | Build the PostgreSQL backend (target `uniorm_libpq`, loaded as `libuniorm_postgresql`); needs libpq on the machine configuring it |

The product is a shared library, `libuniorm.so` (headers in
`include/uniorm/`), `VERSION` 0.4.0 and `SOVERSION` 0.4. Each enabled backend
is a library of its own, `libuniorm_<scheme>.so`, and the core links no driver.
The SONAME and the plugin ABI gate move together on `major.minor`, so a plugin
built against another minor is refused at load — rebuild consumers and
third-party backends with the core rather than mixing binaries.

### Installing

```sh
cmake --install build --prefix /path/to/prefix
```

That puts the versioned library (plus its `SOVERSION` symlinks; on Windows the
DLL and its import library) in `<libdir>/`, each enabled backend in
`<libdir>/uniorm/backends/` (`<bindir>/uniorm/backends/` on Windows), every
public header in `<prefix>/include/uniorm/`, a package config in
`<libdir>/cmake/uniorm/`, and the `uniorm-gen` CLI in `<bindir>/`. A consumer
needs nothing else:

```cmake
find_package(uniorm REQUIRED CONFIG)
target_link_libraries(my_app PRIVATE uniorm::uniorm)
```

The C++20 requirement travels with the target, so no `CMAKE_CXX_STANDARD` of
the consumer's own. Which backend loads is decided at run time by the scheme,
from that `uniorm/backends/` directory; `UNIORM_PLUGIN_PATH` overrides where
the loader looks. Source integration is unchanged: `add_subdirectory` or
FetchContent hands over the same target and installs nothing. The install rules
apply only when uniorm is the top-level project, and the CLI installs only with
`UNIORM_BUILD_TOOLS=ON`.

## Quick start

### Connection and raw SQL

```cpp
#include <uniorm/uniorm.hpp>

uniorm::orm db("DSN=mydb;UID=user;PWD=secret");
// Equivalent: "odbc://DSN=mydb;UID=user;PWD=secret". The scheme before ://
// selects the backend; a schemeless string is an ODBC connection string, so a
// build with the ODBC backend off throws unknown_scheme.
//
// The string is also a pool key: this constructor leases from a process-wide
// pool keyed on DSN and UID. A string this parse reads no DSN from keys on
// the whole string instead -- a bare URI ("postgresql://user:pwd@host/db"),
// or a DSN-less one naming its server in DRIVER=/SERVERNAME= -- so distinct
// databases never collapse into one pool; a semicolon inside braces belongs
// to the value. Pass a connection_pool of your own to choose the size,
// timeouts and maintainer instead.

// The same database, without writing one backend's string:
uniorm::orm pieces(uniorm::connection_spec{
    "odbc",                       // the only field uniorm itself reads
    "mydb",                       // where: a DSN name, a host:port/db, ...
    "user", "secret"});           // empty = no credential supplied

auto rs = db.execute("SELECT id, name FROM users WHERE age > ?",
                     uniorm::params{18});
while (rs.next()) {
    uniorm::row r = rs.current();   // before next(), current() throws
    // r.get<std::int64_t>(0), r.get<std::string>("name")
}

std::size_t n = db.execute_update(
    "UPDATE users SET name = ? WHERE id = ?",
    uniorm::params{"alice", std::int64_t{1}});
```

The `connection_spec` is handed to the backend that owns the scheme, because
only that backend knows how its pieces must be spelled: the ODBC one writes
`DSN=` / `UID=` / `PWD=` and braces a value that needs it; the libpq one
brackets an IPv6 host in both of its grammars, so `fe80::1/app` and
`[::1]:5432/app` reach the server as addresses rather than as a host chopped
at the first colon.
`orm::connect(...)` takes the same shape. It claims no completeness — a
backend's own keyword, a port, a TLS policy all belong to the string form,
which stays the primitive every backend implements. A spec and a string that
reach the same server keep separate pools.

### Aggregate projection (zero registration)

```cpp
struct user_row {
    std::int64_t id;
    std::string name;
    std::optional<std::int32_t> age;
};

auto rows = db.query<user_row>(
    "SELECT id, name, age FROM users WHERE age > ?", uniorm::params{18});
```

### Entity mapping + query builder

```cpp
struct User {
    std::int64_t id;
    std::string name;
    std::optional<std::int32_t> age;
};

db.map<User>("users")
    .primary_key("id", &User::id)
    .column("name", &User::name)
    .column("age", &User::age);

db.validate();  // against the live schema; strict by default: a missing table
                // or column, a type the member cannot bind, or a nullable
                // column behind a non-optional member throws
// db.validate(uniorm::validation_mode::lenient);  // existence only

using namespace uniorm;
auto adults = db.query<User>()
                .where(gt(&User::age, 18) && like(&User::name, "a%"))
                .order_by(&User::id, direction::desc)
                .limit(10)
                .all();  // direct binding onto User fields
```

### Schema introspection

```cpp
uniorm::schema_meta& md = db.schema();  // capability_not_supported if none

for (auto const& tbl : md.tables("", "public")) {  // "" = not restricted
    uniorm::schema_meta::table_ref ref{tbl.catalog, tbl.schema, tbl.name};
    for (auto const& c : md.table_columns(ref)) {
        // c.shape.name / c.shape.type / c.shape.nullable — what a mapping is
        // checked against — plus c.type_name, c.size, c.decimals and
        // c.default_value, which only a live read can carry
    }
    auto keys = md.primary_key(ref);      // column names, key order
    auto fks  = md.foreign_keys(ref);     // one row per column pair
    auto idx  = md.indexes(ref);          // name, columns, unique
}

// The one read validate() makes, reduced to the checked subset:
uniorm::table_shape shape = md.shape({{}, {}, "users"});
if (auto const* id = uniorm::find_column(shape, "id")) {
    bool nullable = id->nullable;
}
```

A `table_ref` with an empty catalog and schema asks for the name wherever the
connection can see it, so a name carried by two schemas comes back as one
merged shape; name the schema in `ref` when that matters. The reference belongs
to the leased connection — take it afresh rather than caching it across a
`disconnect()` or a re-lease.

ODBC answers these reads from the driver's catalog procedures and libpq from
`pg_catalog`, the latter reading inside the session's open transaction so it
sees uncommitted DDL too; names come back as the exact bytes the server stores.
Oracle OCI does not answer them yet.

### Identifier spelling

```cpp
db.identifier_case(uniorm::dialect::identifier_case::upper);  // default: unset
```

Left unset, the SQL follows the server's own dialect: Oracle folds unquoted
names to upper case and PostgreSQL folds them to lower, so neither needs a
declaration; every other server keeps declared names verbatim — declaring
`keep` is a decision of its own, not the absence of one. `lower` and `upper`
fold ASCII letters and nothing else. Set it once after connecting; the `orm`
re-applies it to every connection it leases. The fold runs wherever a backend
reaches that server, over ODBC as well as over libpq: a schema whose names were
created quoted and mixed-case is answered by `keep` or by resolution, not by the
default. `validate()` asks the catalog
under the same policy, and a miss names the spelling the catalog has:

    table not found: USER_ACCOUNTS (only case differs from 'user_accounts')

A fold emits the spelling it produces, not the one declared: where a schema
holds both `"Users"` and `"users"`, a declared `Users` reads the lower-cased
table under `lower`, and `validate()` calls that a hit. Naming the table that
was actually written takes resolution, below.

A single fold cannot reconcile every mapping — MariaDB may store tables
lowercase but preserve uppercase column spellings. Resolve each name explicitly
after registration instead:

```cpp
db.resolve_identifiers("app_db", "public");  // PostgreSQL
// db.resolve_identifiers("app_db", "");    // MySQL / MariaDB
db.validate();
```

Resolution selects an exact name first, then a unique ASCII-case variant; a
missing or ambiguous name throws `mapping_error`, and all mappings install
together or none change. Resolved mappings use the actual quoted names and
ignore `identifier_case`. PostgreSQL requires its current database and an
explicit schema; MySQL/MariaDB require a database and an empty schema. Only
ordinary tables are supported, and unsupported backends fail explicitly — the
Oracle OCI backend answers no catalog reads, so on that leg both `schema()` and
`validate()` raise.
`clear_identifier_resolution()` restores normal folding; connect and disconnect
clear results too. Hand-written SQL is never rewritten, and dynamic table
builders stay on the connection's spelling policy.

### Batch writes

```cpp
std::vector<User> users = /* ... */;
std::size_t n = db.insert(users);   // NULLs and chunking by paramset_size
                                    // handled; one transaction when the
                                    // connection autocommits
std::size_t u = db.update(users);   // matched on the whole primary key
std::size_t r = db.remove(users);   // same; pass where_fields to override

// Single rows take the same overload set without the vector. The fields to
// match on are column names, and they apply to the batch forms too.
std::size_t one = db.remove(users.front(), { "name" });  // name alone

// Writes to a table with no entity mapping go through the dynamic builders
// (there is no dynamic insert: a table nobody maps has no column set to take).
// Chained where() calls accumulate and AND, matching query<T>::where.
std::size_t m = db.update("users")
                  .set("age", 31)
                  .where("id = ?", uniorm::params{ std::int64_t{ 2 } })
                  .where("name = ?", uniorm::params{ std::string("bob") })
                  .execute();
std::size_t d = db.remove("users")
                  .where("id = ?", uniorm::params{ std::int64_t{ 2 } })
                  .execute();
```

A batch `update` writes every column its entity maps. To change only some
columns per row, map a narrower entity to the same table; the sweep sets just
those columns and leaves the rest of each row as it was:

```cpp
struct UserAge { std::int64_t id; std::optional<std::int32_t> age; };
db.map<UserAge>("users")
    .primary_key("id", &UserAge::id)
    .column("age", &UserAge::age);
std::vector<UserAge> ages = /* ... */;
db.update(ages);   // SET age only; name is untouched
```

Two sizes are settable on the `orm` and clamped if you hand them a zero:
`paramset_size` (default 1000) rows per bound execute, and `row_array_size`
(default 100) rows per fetch on every read path.

On the OCI backend that same block is also the read-ahead. A fetch of N rows
only skips the round trip when those N rows are already across the wire, so the
plugin writes `OCI_ATTR_PREFETCH_ROWS` on the statement handle as each cursor
opens, at the block width with a floor of one default block — narrowing the
block changes how rows are copied, it does not turn a read into one round trip
per row. Wanting a row at a time off the wire is not offered. The byte limit
is left where the client put it: writing 0 there is not switching it off, it
is a smaller limit, and the same read came out a quarter slower at the default
block with it, at the same peak. A `LONG` / `LONG RAW` cursor gets 1 row,
since that path fetches a row at a time and re-executes on truncation, so
held-ahead rows would only be rows the fetch throws away. Statement handles
are cached and come back holding whatever their last cursor was given, so the
row count is written on every open; a client that will not take it is logged
at `debug` under `oci.statement`, not raised.

The other two backends have nothing to shorten. One `PQexecPrepared` brings the
whole result to the client, so libpq reads from memory; on ODBC the rows one
fetch turns over *is* `SQL_ATTR_ROW_ARRAY_SIZE`, the block the driver is already
told. Reading the same 20000-row table of 60-byte text through
`db.query<Row>().all()` at block sizes 1 / 100 / 4000, one session, the best of
four passes: 16 / 11 / 12 ms over MariaDB's ODBC driver and 115 / 111 / 91 ms
over libpq — flat, the shape of a result already in memory. Over OCI the same
three blocks read 1217 / 702 / 142 ms, against 83317 / 1752 / 147 ms when the
block width is not carried to the client: the first cell is two hundred round
trips instead of twenty thousand, and the last one is five round trips either
way, which is why the widest block gains nothing. Wide rows flatten the curve —
5000 rows of 3901 bytes read 1701 ms at block 100 and 1335 ms at block 4000 —
and the read-ahead is paid for in memory: peak resident size went from 84 MiB
after the write to 152 MiB across the read, where the same read with no
read-ahead stops at 121 MiB, the result vector alone being some 20 MiB.

A folded statement carries the whole chunk in its own text. Seeded tuples
repeat one `UNION ALL` row per row, so `paramset_size` is only how far it may
reach: the server's ceiling on parameters per statement caps it first, and a
chunk's tail is a different statement. SQL Server 2008 and up, and Oracle 23ai
and up, answer with a `VALUES` constructor instead — `(VALUES (?, ?), (?, ?))
AS uo_batch_rows(id, name)` (Oracle drops the `AS`) — which trades the `UNION
ALL` chain and its dead seed scan for one list; the binds are still one group
per row, so the same parameter ceiling caps it. PostgreSQL 9.4 and up answer
the same chunk with one array per column — `unnest(?::int8[], ?::text[])` — for
as long as the backend can name a column's type: that text does not grow with
the rows, so there is no parameter ceiling to reach and one statement serves
every chunk, and the types come from the names the catalog gives rather than
from a seed row. Either way a returned row count is one number per chunk summed
over chunks, and rows whose match columns repeat inside one batch write once,
with the last row's values — a per-row sweep would leave exactly that.

Which shape a batch `update` / `remove` takes is settable on the `orm`:

```cpp
db.batch_write_policy(uniorm::orm::batch_policy::automatic);  // the default
// db.batch_write_policy(uniorm::orm::batch_policy::folded);
// db.batch_write_policy(uniorm::orm::batch_policy::columnar);
```

`automatic` lets the backend's capabilities decide: fold when the array execute
would count short of the block, cost a round trip per set, or the driver cannot
execute the array write at all; otherwise send the array. Where the array is
unexecutable and the server has no fold shape, it goes one parameter set at a
time. `folded` forces one folded statement per chunk and throws `uniorm_error`
when the server has no fold shape. `columnar` forces the array-of-parameter-sets
path and never folds; it throws `uniorm_error` when the driver cannot execute
that array write, rather than silently dropping rows. Insert ignores the policy
— it never folds and counts the rows it bound. The same knob is forwarded on
`async::orm`.

Whichever route a batch write takes, it says so before any row moves: one
`debug` record on the `core.batch` site naming the channel, the row count, how
many rows one execute carried, and the condition that settled the choice — an
unexecutable array write, an array execute that answers one set's count, or the
caller's own `folded` / `columnar` asking. The record carries no value from any
row, and below a `debug` threshold nothing is assembled (see Logging).

**The columnar path on psqlODBC returns a short count.** psqlODBC reports one
parameter set's row count for an execute that ran the whole array, so a batch
`update` / `remove` forced to `columnar` returns that single set's count instead
of the rows actually written: every row is written, only the return value is
wrong. `automatic` avoids this — it folds on psqlODBC, and where a server has no
fold shape it goes one set at a time — so choose `columnar` only when you do not
rely on the returned count. This is the driver's own behavior; the library cannot
correct a count it is handed short.

**How array-write executability is decided (ODBC).** Whether a driver can actually
run an array INSERT/UPDATE/DELETE is not taken from its self-report: ODBC's
`SQL_BATCH_SUPPORT` describes multi-result-set batching, not parameter-set DML, and
has lied in both directions. The ODBC backend looks the driver and server up by name
and version in a versioned compatibility table seeded by effect-level measurement —
a scratch-table probe that runs `PARAMSET_SIZE=N` and verifies the rows by SELECT. A
known combo gets the table's per-op bits. An unknown combo is probed once on the
connecting handle (the same scratch-table probe, N=8); a conclusive verdict is cached
process-wide by driver and server name+version — not the connection string — so later
connections of that identity reuse it. An inconclusive probe (a connection-level error,
or no privilege to create the scratch table) leaves the combo at conservative deny
(fold, or one parameter set at a time) and caches nothing, because DDL privilege is
per-connection. Grants are pinned to measured driver versions, and CI re-measures
every leg and asserts the table equals the probe in both directions: a grant
measurement contradicts, or a denial measurement passes, reddens the leg — so a
driver version bump forces a re-measure and re-pin rather than silently drifting.
The native OCI and libpq backends hardcode the three executability bits true.

### Transactions and connection pool

```cpp
{
    auto txn = db.begin();
    db.execute_update("INSERT INTO logs (msg) VALUES (?)",
                      uniorm::params{"x"});
    txn.commit();  // no commit -> rollback on destruction
}

db.auto_commit(false);            // the connection's autocommit attribute:
db.execute_update("DELETE FROM logs", uniorm::params{});
                                  // nothing is durable until...
db.commit();                      // the caller commits, batch writes included

uniorm::pool_options opts;
opts.target = "DSN=mydb;UID=user;PWD=secret";
                                  // or the four pieces:
                                  // opts.target = uniorm::connection_spec{
                                  //     "odbc", "mydb", "user", "secret" };
opts.size = 8;                    // connections the pool may hold
opts.acquire_timeout = std::chrono::seconds{ 5 };
opts.heartbeat_interval = std::chrono::seconds{ 30 };  // 0 = no maintainer
opts.max_idle_time = std::chrono::minutes{ 10 };
opts.heartbeat_sql = "SELECT 1";
uniorm::connection_pool pool(opts);  // connections are made lazily, on demand

{
    uniorm::orm leased(pool);       // acquires now, returns on destruction;
    leased.execute_update("...");   // throws pool_timeout if none is free
}

auto slot = pool.acquire();         // the same lease without the orm layer:
                                    // a move-only handle that returns the
                                    // connection when it dies
slot->execute_update("...");        // get() / operator-> reach the connection
                                    // while slot lives; a temporary lease is
                                    // rejected at compile time
std::size_t held = pool.capacity(); // also idle_count() and
                                    // heartbeats_executed()
```

`get()` / `operator->` throw when the lease was moved from, and access through a
temporary lease does not compile: a lease must be named so it outlives the
connection use. A transaction begun through a lease keeps it checked out until
the transaction ends (committed, rolled back, or destroyed), even if the lease
itself goes out of scope first; with the lease gone, the connection returns as
soon as the transaction ends. Moving the connection out of a lease leaves a
shell whose `get()` / `operator->` throw; the pool retires it rather than
handing it on.

On the libpq backend `commit()` reads the session's state rather than
trusting the answer to `COMMIT`: PostgreSQL serves a `COMMIT` that lands on
an already-aborted transaction as a roll back and still reports success. In
that state uniorm issues the `ROLLBACK` and throws, so a `commit()` that
returns clean means the work was actually kept.

Every pool shares **one** background scheduler thread, started for a pool whose
`heartbeat_interval` is nonzero: it heartbeats idle connections, drops any whose
heartbeat fails, and releases those idle beyond `max_idle_time` — which
`acquire()` also enforces on what it hands out. `acquire()` additionally asks
the backend's own `is_open()` and retires a connection that died while idle.
That answer is cached: one confirmation covers a 25 ms window, and the driver
is asked again — ODBC's connection-dead attribute, libpq's `PQstatus` — only
once the window has run out or once a call on the handle has failed. Caching
matters because being asked is itself a round trip for some drivers: MariaDB's
Connector/ODBC answers it with a COM_PING, which cost 131 µs on every call an
ORM entry point makes. OCI has no cheap probe at all, so silent death there is
left to the heartbeat. A connection coming back is reset first; if that fails
the pool retires it rather than handing out a dirty handle. The pool must
outlive every connection still checked out from it.

`orm("DSN=…")` needs no pool of yours: it leases from a process-wide registry
keyed on DSN and UID -- on the whole string when no DSN token can be read out
of it -- each built with default `pool_options`. Call
`connection_pool_registry::configure()` for that connection string to change
them.

### Async

Nothing here is a second database path: a task body *is* the synchronous call
it wraps — `orm::execute_update`, the fetch loop, a whole batch sweep — on a
thread the caller does not wait on. ODBC connectors expose no native async
entry points, so this is emulation; a backend that does have them replaces the
layer with no caller changing a line.

```cpp
#include <uniorm/async.hpp>

uniorm::async::task<void> rename(uniorm::async::orm& db) {
    auto tx = co_await db.begin();
    co_await db.execute_update("UPDATE users SET name = ? WHERE id = ?",
                               uniorm::params{"Ada", 7});
    co_await tx.commit();   // dropping without it rolls back, and that blocks
}

int main() {
    uniorm::async::orm db;
    db.map<User>("users")                  // configuration is forwarded by name
        .primary_key("id", &User::id)
        .column("name", &User::name);
    db.connect("DSN=mydb;UID=user;PWD=secret").block();

    rename(db).block();                    // park this thread until it is over
    db.execute_update("DELETE FROM visits", uniorm::params{})
      .start([](std::exception_ptr bad) {  // hand it over and keep going
        if (bad) { /* the write is lost; this handler is the only trace */ }
      });
    auto names = db.query<User>().all().block();
}                                          // ~orm waits for handed-over work
```

What the shape guarantees:

- **The worker count is the ceiling.** `default_executor_size(n)` before the
  first task decides it; afterwards the pool only grows. Parallelism is more
  sessions, never more tasks on one.
- **A session runs one operation at a time.** `co_await`, `block()` and
  `start()` share one FIFO per session; a request waiting its turn holds no
  thread. Past `submit_limit()` (1024 to start with) the drive action throws
  `submit_overflow` and leaves the task undriven, so trying again later is
  legal. `pending()` counts the queue.
- **A failure has exactly one exit.** `start()` calls its `on_failure` for
  nothing else; `block()` and `co_await` rethrow the same `exception_ptr`.
- **Outliving the session is safe.** An undriven task and a transaction handle
  may both outlive the `orm` that made them: `~orm()` rolls back whatever handle
  is still open while its connection is alive, and a later drive of the task —
  or `commit()`/`rollback()` on the handle — throws `uniorm_error` instead of
  reaching into the queue and executors the session owned.
- **A continuation changes threads by default.** `run_on(executor&)` says where
  blocking work goes, `resume_on(executor&)` where it comes back to; a one-off
  script names neither.
- **Four points block on purpose:** the catalog reads that stayed synchronous
  (`validate()`, `schema()`, `resolve_identifiers()`, reached through `sync()`),
  the rollback `~async::transaction` takes as a fallback, and the wait `~orm()`
  performs — `wait_all_operations()` is the same wait by name. Closing a
  transaction handle from inside a callback on the same session is the one
  re-entrant case: that fallback wait sees the only turn in flight is its own and
  returns, so the rollback goes ahead instead of deadlocking.

The four CRUD names also take a plain callback, for a caller who wants one call
and one answer:

```cpp
db.insert(users, [](std::size_t added, std::exception_ptr bad) {
    if (bad) { /* added is 0 here, not a partial count */ return; }
    std::printf("%zu rows in\n", added);
});

db.query<User>("SELECT id, name FROM users WHERE id > ?",
               uniorm::params{std::int64_t{9000}},
               [](std::vector<User> rows, std::exception_ptr bad) {
    if (bad) { return; }
    use(rows);
});
```

**Check the second argument first**: on failure the first is `R{}`. The callback
answers on the thread that ran the operation while that operation still holds
its turn, so a slow callback holds up the next request on the same session — and
that is why `~orm()` waits for every callback it owes, which makes capturing
locals by reference legal. Covers the four CRUD names only; the builder
terminals, `connect` and `begin` stay task-shaped.

### Logging

```cpp
#include <uniorm/log.hpp>

uniorm::set_log_sink([](uniorm::log_record const& record) {
  my_log(static_cast<int>(record.level), std::string(record.site),
    std::string(record.message));
});
uniorm::set_log_level(uniorm::log_level::debug);  // the default is info
```

The library carries no logger and links none: it hands one sink the failures it
absorbs rather than throws — a driver's warning, a roll back a destructor could
not finish, a worker's closure that threw with nobody to catch it, a log off or
a `DEALLOCATE` the server refused — and the work it chose about, such as which
route a batch write took, and the sink decides where they go. Until a
sink is set nothing is produced — assembling a message is never paid for, and a
driver's diagnostic read is never made. A record names its `site` (`core.pool`,
`core.async`, `core.batch`, `odbc.diagnostics`, `oci.statement`,
`libpq.statement`, …) and says what happened, in one sentence; a bound value
never reaches it. The sink is
called from whichever thread the work happened on, destructors included, so it
has to hold up under concurrency; an exception out of it is dropped, and a
failure already handed over as an exception is not also logged.
`uniorm::set_log_sink({})` stops it.

### Code generation (uniorm-gen)

```sh
uniorm-gen --dsn=mydb --user=u --password=p \
           --config=uniorm.toml --out=build/gen [--tables=a,b]
uniorm-gen --input-ddl=schema.sql --out=build/gen [--name=app]
```

Exactly one of `--dsn`, `--connection-string`, `--input-ddl` is required, as
is `--out`. `--catalog` and `--schema` narrow where tables are looked for:
each name is matched by name, not as a wildcard pattern, so a `%` there
matches nothing (left empty, the connection decides). `--name` renames the
output unit and `--tables` takes a comma-separated list.

`--input-ddl` reads a create-table script instead of a live server, so that run
opens no connection. It takes the MySQL and PostgreSQL spellings of
`CREATE TABLE` (columns and table-level keys), `CREATE INDEX` and the adding
forms of `ALTER TABLE`; anything it recognizes that carries no mapping (`DROP`,
`MODIFY`, storage clauses) is counted into one warning rather than failing the
run. `USE app;` supplies the default unit name.

Writes `build/gen/<name>_schema.hpp`: one struct per table (nullable columns
become `std::optional`, DECIMAL/NUMERIC arrive as a lossless `std::string`),
PK/FK/index metadata as comments, and a
`register_<name>_schema(uniorm::orm&)` function; `<name>` defaults to the
database name, or `db` when nothing in it is nameable. The TOML config supports
global and per-column C++ type overrides, class renames, and skipped tables:

```toml
[types]                        # global SQL type -> C++ type overrides
"NUMERIC(10,2)" = "std::int64_t"

[tables.t_user]
class = "User"                 # class name override
skip = false

[tables.t_user.columns.status]
cpp_type = "std::string"       # per-column type override
```

Overrides are restricted to types the registry can bind. Config keys match
regardless of case; a section naming no table or column fails the run instead of
being ignored, and so do two tables that end up sharing one class name. See
design doc §6 for the full specification.

## Testing

```sh
ctest --test-dir build --output-on-failure
```

- **unit_tests** — in-memory tests over a fake backend and a fake catalog;
  links no backend library, so a driver type leaking into the public API fails
  to compile. Carries the generator's config and output tests too, the folded
  batch statement for the families no server here reaches — in all three
  row-source shapes: seeded tuples, the `VALUES` constructor, and one array per
  column — and the log hook's own cases:
  delivery, the threshold gating assembly, silence with no sink, a throwing
  sink, the words each batch route records for itself, and two real emit points
  — a transaction destructor and a pool connection whose reset failed
- **odbc_unit_tests** — the private ODBC handle layer, its error translation,
  the catalog's name re-filter, the compat table's matching (family aliases, a
  version group that overflows clamps instead of wrapping, an open-ended upper
  bound), and the row-wise batch's column-shape check (driver manager only, no
  DSN required)
- **oracle_oci_unit_tests** — the placeholder rewrite, Oracle's type table,
  connect-string splitting (client library only, no server required)
- **libpq_unit_tests** — the placeholder rewrite, which statement texts fold
  into one multi-row VALUES list and how the fold expands, PostgreSQL's type
  table, connect-string splitting including the brackets an IPv6 host needs in
  either of libpq's two grammars (client library only, no server required)
- **integration_tests** — needs a reachable ODBC DSN; reads `UNIORM_IT_DSN`,
  `UNIORM_IT_USER`, `UNIORM_IT_PWD` (all required), and ctest SKIPs when any is
  unset or the database is unreachable
- **integration_tests_oracle** — the same suite over the Oracle plugin, with
  `UNIORM_IT_BACKEND=oracle` and the target read as `host[:port]/service`
  instead of a DSN; its catalog stages report themselves skipped
- **integration_tests_postgresql** — the same suite over the libpq plugin, with
  `UNIORM_IT_BACKEND=postgresql` and the target read as `host[:port]/dbname`
  instead of a DSN; its catalog stages report themselves skipped, and the stage
  that drops a prepared statement reports itself skipped on the legs that do
  not hold one by name
- **perf_tests** (label `perf`) — the ODBC leg: batch writes and the three
  materialization paths beside a hand-called ODBC baseline paired with them
  case by case; row count via `UNIORM_PERF_ROWS` (default 10000); skip with
  `ctest -LE perf`
- **perf_tests_oracle** — the same uniorm cases over the Oracle plugin beside
  OCI called by hand, where its array rows stand beside a row prefetch set on
  the statement handle by hand — the same attribute the plugin now writes for
  its own reads off the fetch block, which these cases set to 1000 rows; the
  array shape that writes its row count on the bind is refused by this client
  and server pair, so it goes unmeasured, and the target is read as
  `host[:port]/service`
- **perf_tests_libpq** — the same uniorm cases over the libpq plugin beside
  libpq called by hand, where a batch is one prepared statement per row; the
  one statement carrying a thousand rows' VALUES lists stands on its own — the
  plugin's own insert shape, save that the rows it puts on a statement come
  from the server's parameter ceiling rather than from a fixed thousand — and
  the target is read as `host[:port]/dbname`
- **gen_e2e_tests** — generated code compared with a checked-in golden header
  (comments excluded), which is itself compiled, registered and
  `validate(strict)`ed; needs a DSN
- **install_smoke** — `cmake --install` into a throwaway prefix, then an outside
  project (`tests/install/`) configures, builds and runs through
  `find_package(uniorm CONFIG)` without setting a C++ standard of its own

The three DSN-reading targets exist only while `UNIORM_BACKEND_ODBC=ON`, and
`gen_e2e_tests` only while `UNIORM_BUILD_TOOLS=ON` too.

## Directory layout

```
include/uniorm/       public headers (the only include root consumers need)
  backend/            driver-neutral backend interface, registry, errors
  detail/             pfr-lite, projection bindings, chrono helpers
  mapping/            entity mapping registry
  builder/            predicate expressions and the fluent builders
  schema.hpp          the introspection contract every backend answers to
  async.hpp           task<T>, executor, async::orm, async::transaction
                        (not in the umbrella header, so coroutines stay opt-in)
src/                  implementation (built into libuniorm.so)
  async/              the default worker pool, the session FIFO
  backend/            scheme parsing, the registry, the plugin loader
  statement_cache.hpp prepared-statement LRU cache
  orm_mapping.hpp     what an entity write matches on and assigns
backends/odbc/        ODBC backend (the only <sql.h> in the tree)
backends/oracle_oci/  Oracle OCI backend (the only <oci.h>; built on request)
backends/libpq/       libpq backend (the only <libpq-fe.h>; built on request)
cmake/                the package config template find_package reads
tools/uniorm-gen      code-generation CLI
tests/unit            unit tests
tests/integration     database integration tests (+ golden header)
tests/install         external consumer project
tests/perf            performance benchmarks
docs/design.md        design document (authoritative API reference)
```

## Status

v1 is complete and verified against a live database: the three access paths,
batch writes, transactions, the pool, the dialect layer, `uniorm::decimal_t`,
and the `uniorm-gen` end-to-end flow. The same suite passes on MariaDB, on MySQL
through Connector/ODBC with server-side prepares, and on PostgreSQL through
psqlODBC.

v2 is underway, with the pieces landed on top of v1: the driver-neutral backend
abstraction — each backend now a separate plugin the core loads by scheme at
run time — introspection as a public contract, identifier spelling as a
deployment policy, `connection_spec`, the async layer, and two more backends
(Oracle OCI, libpq) built on that same contract.

CI runs five job definitions, seven instances: `core`, `core-windows`,
`oracle-oci` and `libpq` stand alone, while `driver` carries three legs, each
pairing a connector with the server it is used against. Every instance also
compiles one translation unit per installed header, so a public header that
only parses behind a neighbour's include fails here instead of in a consumer's
project, and a leg whose tests skip fails, so a green leg means the server was
really reached. The six written down before the libpq leg are green on the
runner; that leg is green against a live container replayed by hand, and the
runner's own half of it — apt's libpq, the image pull, the health gate — is
unconfirmed.

Open: in the Oracle OCI backend, the catalog reads it has yet to answer — see
design doc §5.4 and §9.

## License

MIT — see [LICENSE](LICENSE).
