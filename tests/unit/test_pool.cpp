#include "check.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <uniorm/backend/backend.hpp>
#include <uniorm/backend/error.hpp>
#include <uniorm/backend/registry.hpp>
#include <uniorm/orm.hpp>
#include <uniorm/pool.hpp>

namespace {

// Reports every transaction call the pool layer makes, so the state a lease
// leaves behind is observable without a driver in the picture.
class recording_connection : public uniorm::backend::connection_iface {
public:
  bool fail_rollback = false;
  int rollback_calls = 0;
  int commit_calls = 0;
  bool autocommit = true;
  bool dead = false;
  int spec_opens = 0;
  int string_opens = 0;
  std::string spec_target;

  void open(std::string_view) override {
    ++string_opens;
  }
  void open(uniorm::connection_spec const& spec) override {
    ++spec_opens;
    spec_target = spec.target;
  }
  void close() override {}
  bool is_open() const noexcept override {
    return !dead;
  }
  void set_autocommit(bool enabled) override {
    autocommit = enabled;
  }
  void commit() override {
    ++commit_calls;
  }
  void rollback() override {
    if (fail_rollback) {
      throw std::runtime_error("rollback failed");
    }
    ++rollback_calls;
  }
  uniorm::backend::capabilities caps() const noexcept override {
    return {};
  }
  std::string dbms_name() const override {
    return "recording";
  }
  std::unique_ptr<uniorm::backend::statement_iface>
  create_statement() override {
    return nullptr;
  }
  void* native_handle() noexcept override {
    return nullptr;
  }
};

recording_connection* current = nullptr;
bool fail_next_rollback = false;
int fake_created = 0;

uniorm::pool_options pool_options_for() {
  uniorm::pool_options opts;
  opts.target = "poolfake://x";
  opts.size = 1;
  opts.acquire_timeout = std::chrono::milliseconds(200);
  opts.heartbeat_interval = std::chrono::milliseconds(0);  // no maintainer
  return opts;
}

void register_fake_backend() {
  uniorm::backend::registry::instance().register_backend("poolfake", [] {
    auto conn = std::make_unique<recording_connection>();
    conn->fail_rollback = fail_next_rollback;
    current = conn.get();
    ++fake_created;
    return conn;
  });
}

void test_release_drops_the_previous_lease() {
  {
    uniorm::connection_pool pool(pool_options_for());
    {
      uniorm::orm db(pool);
      db.auto_commit(false);
      CHECK(current->autocommit == false);
      CHECK(current->rollback_calls == 0);
    }
    // The lease is gone, but its manual-commit mode and its uncommitted work
    // must not be.
    CHECK(current->rollback_calls == 1);
    CHECK(current->autocommit == true);
    CHECK(current->commit_calls == 0);  // dropped, not committed
    CHECK(pool.idle_count() == 1);

    uniorm::pooled_connection again = pool.acquire();
    CHECK(current->autocommit == true);
  }
}

void test_release_retires_an_unusable_connection() {
  fail_next_rollback = true;
  {
    uniorm::connection_pool pool(pool_options_for());
    {
      uniorm::orm db(pool);
      db.auto_commit(false);
    }
    // Resetting it failed, so the pool keeps rather than hands on a connection
    // it cannot vouch for; the freed slot has to let the next borrow through.
    CHECK(pool.idle_count() == 0);
    uniorm::pooled_connection fresh = pool.acquire();
    CHECK(bool(fresh));
    CHECK(current->rollback_calls == 0);  // a brand new connection
  }
  fail_next_rollback = false;
}

// A transaction begun on a lease keeps that lease checked out, so commit and
// rollback cannot run against a connection the pool has lent to someone else.
void test_transaction_keeps_its_lease_checked_out() {
  uniorm::connection_pool pool(pool_options_for());
  int const opened_before = fake_created;
  {
    uniorm::transaction txn = [&] {
      uniorm::pooled_connection lease = pool.acquire();
      return lease->begin();
    }();
    CHECK(txn.active());
    CHECK(fake_created == opened_before + 1);
    CHECK(pool.idle_count() == 0);
    txn.commit();
    CHECK(current->commit_calls == 1);
    CHECK(current->rollback_calls == 0);
    CHECK(pool.idle_count() == 1);
    // The finished handle no longer owns the lease: the slot is borrowable
    // while the handle is still alive.
    uniorm::pooled_connection reused = pool.acquire();
    CHECK(reused.is_open());
  }
  CHECK(pool.idle_count() == 1);
}

// The shape the keepalive exists for: the orm layer that began the
// transaction dies first, and commit still lands on the connection the orm
// borrowed before returning it to the pool.
void test_transaction_outlives_the_orm() {
  uniorm::connection_pool pool(pool_options_for());
  int const opened_before = fake_created;
  uniorm::transaction txn = [&] {
    uniorm::orm db(pool);
    return db.begin();
  }();
  CHECK(txn.active());
  CHECK(pool.idle_count() == 0);  // the orm is gone; the connection is not
  txn.commit();
  CHECK(current->commit_calls == 1);
  CHECK(current->rollback_calls == 0);
  CHECK(pool.idle_count() == 1);
  CHECK(fake_created == opened_before + 1);  // committed on the borrowed one
}

// Same shape without a commit: the transaction's death rolls back first and
// only then hands the connection back.
void test_transaction_death_returns_the_connection() {
  uniorm::connection_pool pool(pool_options_for());
  {
    uniorm::transaction txn = [&] {
      uniorm::orm db(pool);
      return db.begin();
    }();
    CHECK(pool.idle_count() == 0);
  }
  CHECK(current->rollback_calls == 1);
  CHECK(current->commit_calls == 0);
  CHECK(pool.idle_count() == 1);
}

// Moving the connection out leaves the lease holding a null shell. Handing it
// back must retire that shell instead of asking a moved-from handle to roll
// back.
void test_release_retires_a_connection_moved_out_of_the_lease() {
  uniorm::connection_pool pool(pool_options_for());
  int opened = 0;
  {
    uniorm::pooled_connection lease = pool.acquire();
    opened = fake_created;
    lease->set_autocommit(false);
    uniorm::connection stolen = std::move(lease.get());
    CHECK(stolen.is_open());
    CHECK(!lease.is_open());
    CHECK(!lease);
    CHECK_THROWS(lease.get(), uniorm::uniorm_error);
    CHECK_THROWS(lease.operator->(), uniorm::uniorm_error);
  }
  CHECK(pool.idle_count() == 0);

  uniorm::pooled_connection fresh = pool.acquire();
  CHECK(bool(fresh));
  CHECK(fresh.is_open());
  CHECK(fake_created == opened + 1);  // retired the shell, opened a fresh one
}

// A lease is the public entry to the raw connection, not only a slot
// reservation: both accessors name the connection the pool handed out.
void test_public_lease_access() {
  uniorm::connection_pool pool(pool_options_for());
  uniorm::pooled_connection lease = pool.acquire();
  CHECK(lease.get().is_open());
  CHECK(lease->is_open());
  CHECK(lease.operator->() == &lease.get());

  uniorm::pooled_connection const& fixed = lease;
  CHECK(fixed.get().is_open());
  CHECK(fixed->is_open());
  CHECK(fixed.operator->() == &fixed.get());

  uniorm::pooled_connection moved = std::move(lease);
  CHECK_THROWS(lease.get(), uniorm::uniorm_error);
  CHECK_THROWS(lease.operator->(), uniorm::uniorm_error);
  CHECK_THROWS(fixed.get(), uniorm::uniorm_error);
  CHECK_THROWS(fixed->is_open(), uniorm::uniorm_error);
  CHECK(moved.get().is_open());
}

// A returned lease must not pass its identifier policy to the next borrower.
void test_identifier_policy_does_not_follow_the_lease() {
  uniorm::connection_pool pool(pool_options_for());
  {
    uniorm::pooled_connection lease = pool.acquire();
    lease->identifier_case(uniorm::dialect::identifier_case::upper);
    CHECK(lease->identifier_case() == uniorm::dialect::identifier_case::upper);
    CHECK(lease->sql_dialect().identifiers ==
          uniorm::dialect::identifier_case::upper);
  }
  uniorm::pooled_connection next = pool.acquire();
  CHECK(!next->identifier_case());
  CHECK(
    next->sql_dialect().identifiers == uniorm::dialect::identifier_case::keep);
}

// A connection the server killed while it sat idle must not be handed to the
// next borrower: acquire asks the backend's own liveness answer and retires a
// dead one, opening a fresh connection in its place.
void test_acquire_retires_a_connection_that_died_idle() {
  uniorm::connection_pool pool(pool_options_for());
  {
    uniorm::pooled_connection lease = pool.acquire();
    CHECK(lease.is_open());
  }  // handed back, so it sits idle
  CHECK(pool.idle_count() == 1);
  current->dead = true;  // the server died while this connection was idle

  int const before = fake_created;
  uniorm::pooled_connection fresh = pool.acquire();
  CHECK(bool(fresh));
  CHECK(fresh.is_open());
  CHECK(fake_created == before + 1);  // retired the dead one, opened a fresh
  CHECK(pool.idle_count() == 0);
}

// The facade's introspection is the connection's, so a backend answering none
// is reported as that rather than as a missing lease.
void test_schema_reports_a_backend_without_introspection() {
  uniorm::connection_pool pool(pool_options_for());
  uniorm::orm db(pool);
  CHECK_THROWS(db.schema(), uniorm::backend::capability_not_supported);
}

void test_registry_leases_by_spec() {
  uniorm::connection_spec spec{ "poolfake", "pieces", "who", "first" };
  uniorm::pool_options opts = pool_options_for();
  opts.size = 1;
  uniorm::connection_pool_registry& registry =
    uniorm::connection_pool_registry::instance();
  registry.configure(spec, opts);

  {
    uniorm::pooled_connection held = registry.acquire(spec);
    CHECK(bool(held));
    CHECK(current->spec_opens == 1);
    CHECK(current->spec_target == "pieces");
  }
  // A password stays out of the key, so a spec differing only there reaches
  // the same pool and gets the connection back rather than a fresh open.
  uniorm::connection_spec same_place{ "poolfake", "pieces", "who", "second" };
  uniorm::pooled_connection again = registry.acquire(same_place);
  CHECK(bool(again));
  CHECK(current->spec_opens == 1);
}

void test_spec_pool_does_not_share_a_string_pool() {
  uniorm::connection_spec spec{ "poolfake", "split", "who", "" };
  std::string const spelled = "poolfake://DSN=split;UID=who";
  uniorm::pool_options opts = pool_options_for();
  opts.size = 1;
  uniorm::connection_pool_registry& registry =
    uniorm::connection_pool_registry::instance();
  registry.configure(spec, opts);
  registry.configure(spelled, opts);

  uniorm::pooled_connection by_spec = registry.acquire(spec);
  CHECK(bool(by_spec));
  // The same place reached by the same user, spelled as a string: still a
  // second pool, since deciding the two are one takes a driver's vocabulary.
  uniorm::pooled_connection by_string = registry.acquire(spelled);
  CHECK(bool(by_string));
  CHECK_THROWS(registry.acquire(spec), uniorm::pool_timeout);
}

void test_orm_leases_by_spec() {
  uniorm::connection_spec spec{ "poolfake", "ormpieces", "who", "" };
  uniorm::pool_options opts = pool_options_for();
  opts.size = 1;
  uniorm::connection_pool_registry::instance().configure(spec, opts);

  {
    uniorm::orm db(spec);
    db.auto_commit(false);
    CHECK(current->spec_opens == 1);
    CHECK(current->autocommit == false);
  }
  CHECK(current->rollback_calls == 1);
  CHECK(current->autocommit == true);
}

// Moving an orm that is already connected over to the pieces route: the lease
// is dropped first, since a size-1 pool cannot hand a second one out, and the
// connection that comes back is opened from the pieces rather than a string.
void test_orm_reconnects_by_spec() {
  uniorm::connection_spec spec{ "poolfake", "reconnect", "who", "secret" };
  std::string const spelled = "poolfake://x;DSN=reconnect;UID=who";
  uniorm::pool_options opts = pool_options_for();
  opts.size = 1;
  uniorm::connection_pool_registry& registry =
    uniorm::connection_pool_registry::instance();
  registry.configure(spelled, opts);
  registry.configure(spec, opts);

  uniorm::orm db(spelled);
  CHECK(current->string_opens == 1);
  CHECK(current->spec_opens == 0);
  db.disconnect();
  db.connect(spec);
  CHECK(current->string_opens == 0);
  CHECK(current->spec_opens == 1);
  CHECK(current->spec_target == "reconnect");
}

// A pool made from a spec keeps that recipe for the connections it has to make
// later, not just the first one.
void test_spec_pool_refills_from_the_spec() {
  uniorm::connection_spec spec{ "poolfake", "refill", "who", "secret" };
  uniorm::pool_options opts = pool_options_for();
  opts.target = spec;
  opts.size = 1;
  fail_next_rollback = true;
  {
    uniorm::connection_pool pool(opts);
    {
      uniorm::orm db(pool);
      CHECK(current->spec_opens == 1);
      CHECK(current->string_opens == 0);
      db.auto_commit(false);
    }
    // Retired on the way back, so the next borrow opens a fresh one from the
    // recipe the pool holds -- which for this pool is the pieces.
    uniorm::pooled_connection fresh = pool.acquire();
    CHECK(bool(fresh));
    CHECK(current->spec_opens == 1);
    CHECK(current->string_opens == 0);
    CHECK(current->spec_target == "refill");
  }
  fail_next_rollback = false;
}

// A full pool parks its waiter on that pool alone: the registry's lock is
// dropped before the wait, so a first lease of another key is not made to sit
// out someone else's acquire_timeout.
void test_registry_waiter_does_not_stall_other_keys() {
  uniorm::connection_pool_registry& registry =
    uniorm::connection_pool_registry::instance();
  std::string const full = "poolfake://x;DSN=stallfull;UID=who";
  std::string const open_key = "poolfake://x;DSN=stallother;UID=who";
  uniorm::pool_options tight = pool_options_for();
  tight.size = 1;
  tight.acquire_timeout = std::chrono::milliseconds(600);
  registry.configure(full, tight);

  uniorm::pooled_connection held = registry.acquire(full);
  CHECK(bool(held));
  bool waiter_timed_out = false;
  bool waiter_kept_a_lease = false;
  std::thread waiter([&] {
    try {
      uniorm::pooled_connection blocked = registry.acquire(full);
      waiter_kept_a_lease = bool(blocked);
    } catch (uniorm::pool_timeout const&) {
      waiter_timed_out = true;
    } catch (...) {
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));  // let it park

  auto started = std::chrono::steady_clock::now();
  uniorm::pooled_connection elsewhere = registry.acquire(open_key);
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - started)
                   .count();
  CHECK(bool(elsewhere));
  CHECK(elapsed < 300);

  waiter.join();
  CHECK(waiter_timed_out);
  CHECK(!waiter_kept_a_lease);
}

// A heartbeat is a real round trip through the connection layer, so the
// maintainer path needs a statement that answers: prepare, execute, describe
// as no columns (nothing here fetches) and reset on the way back into the
// connection's cache.
struct beat_state {
  std::atomic<unsigned long long> executes{ 0 };
};

class beat_statement : public uniorm::backend::statement_iface {
public:
  explicit beat_statement(std::shared_ptr<beat_state> state)
    : state_(std::move(state)) {}

  void prepare(std::string_view) override {}
  void execute() override {
    state_->executes.fetch_add(1, std::memory_order_relaxed);
  }
  void bind_parameter(std::size_t, uniorm::sql_value const&) override {}
  void bind_column(
    std::size_t, uniorm::backend::column_buffer const&) override {}
  void bind_batch_params(std::vector<uniorm::params> const&) override {}
  void set_row_array_size(std::size_t) override {}
  void set_paramset_size(std::size_t) override {}
  void reset() override {}
  bool fetch() override {
    return false;
  }
  std::size_t affected_rows() const override {
    return 0;
  }
  std::vector<uniorm::column_info> column_meta() const override {
    return {};
  }
  std::size_t rows_fetched() const override {
    return 0;
  }
  std::string read_long_text(std::size_t, std::size_t) override {
    throw std::logic_error("the heartbeat fake fetches no text");
  }
  std::vector<std::byte> read_long_bytes(std::size_t, std::size_t) override {
    throw std::logic_error("the heartbeat fake fetches no bytes");
  }
  uniorm::backend::batch_writer_iface& prepare_batch() override {
    throw std::logic_error("the heartbeat fake writes no batches");
  }

private:
  std::shared_ptr<beat_state> state_;
};

class beat_connection : public uniorm::backend::connection_iface {
public:
  explicit beat_connection(std::shared_ptr<beat_state> state)
    : state_(std::move(state)) {}

  void open(std::string_view) override {}
  void open(uniorm::connection_spec const&) override {}
  void close() override {}
  bool is_open() const noexcept override {
    return true;
  }
  void set_autocommit(bool) override {}
  void commit() override {}
  void rollback() override {}
  uniorm::backend::capabilities caps() const noexcept override {
    return {};
  }
  std::string dbms_name() const override {
    return "beat";
  }
  std::unique_ptr<uniorm::backend::statement_iface>
  create_statement() override {
    return std::make_unique<beat_statement>(state_);
  }
  void* native_handle() noexcept override {
    return nullptr;
  }

private:
  std::shared_ptr<beat_state> state_;
};

// Registration and maintenance are the two threads that meet over the
// scheduler's own bookkeeping: the worker walks every pool's next deadline
// while another thread is still adding one, and a pool added since the last
// pass may die before the pass that would have pruned it. No CHECK can see a
// torn deadline here, which is why the shape is worth keeping: it is the
// schedule a thread sanitizer gets to examine.
void test_registration_meets_the_maintainer() {
  auto state = std::make_shared<beat_state>();
  uniorm::backend::registry::instance().register_backend(
    "beat", [state] { return std::make_unique<beat_connection>(state); });

  uniorm::pool_options opts;
  opts.target = "beat://x";
  opts.size = 1;
  opts.acquire_timeout = std::chrono::milliseconds(500);
  opts.heartbeat_interval = std::chrono::milliseconds(1);

  uniorm::connection_pool kept(opts);
  {
    uniorm::pooled_connection lease = kept.acquire();
  }  // handed back, so there is an idle connection to heartbeat

  std::size_t latecomers_beat = 0;
  for (int round = 0; round < 32; ++round) {
    auto latecomer = std::make_unique<uniorm::connection_pool>(opts);
    {
      uniorm::pooled_connection lease = latecomer->acquire();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (latecomer->heartbeats_executed() > 0) {
      ++latecomers_beat;
    }
    latecomer.reset();
  }

  CHECK(kept.heartbeats_executed() >= 1);
  CHECK(latecomers_beat >= 1);
  CHECK(state->executes.load() >= 1);
}

// Two URI strings name two databases: neither carries the ;DSN=/UID= tokens
// the ODBC key reads, so they must not collapse onto one pool and hand one
// place's lease to the other.
void test_registry_keys_uri_strings_apart() {
  uniorm::connection_pool_registry& registry =
    uniorm::connection_pool_registry::instance();
  std::string const first = "poolfake://alice@host1/db";
  std::string const second = "poolfake://bob@host2/other";
  uniorm::pool_options opts = pool_options_for();
  opts.size = 1;
  registry.configure(first, opts);
  registry.configure(second, opts);

  uniorm::pooled_connection held = registry.acquire(first);
  CHECK(bool(held));
  // A second pool, not the full first one: this lease comes back at once
  // rather than sitting out the first pool's acquire_timeout.
  uniorm::pooled_connection other = registry.acquire(second);
  CHECK(bool(other));
}

// The key reads a string's place from its ;DSN= and UID= tokens. Two strings
// whose DSN differs only inside a braced value, and two that name their
// server in a token the parse never looks at, are four different
// destinations: none of them may share a pool. The fake backend takes any
// tail at all, so these carry the ODBC tokens under a scheme it owns.
void test_registry_keys_driver_strings_apart() {
  uniorm::connection_pool_registry& registry =
    uniorm::connection_pool_registry::instance();
  uniorm::pool_options opts = pool_options_for();
  opts.size = 1;

  // A semicolon inside braces belongs to the value, not to the string: cut
  // at it, both of these DSN values read the same up to that semicolon and
  // the two destinations collapse onto one key.
  std::string const braced_first = "poolfake://x;DSN={shared;one};UID=alice";
  std::string const braced_second = "poolfake://x;DSN={shared;two};UID=alice";
  registry.configure(braced_first, opts);
  registry.configure(braced_second, opts);
  uniorm::pooled_connection first = registry.acquire(braced_first);
  CHECK(bool(first));
  // Sharing one pool would park here for the whole acquire_timeout and come
  // back empty.
  uniorm::pooled_connection second = registry.acquire(braced_second);
  CHECK(bool(second));

  // A string with no DSN= token names its server where this parse does not
  // look: keying it by the UID alone would give two servers one pool.
  std::string const host_first =
    "poolfake://x;DRIVER={pg};SERVERNAME=host1;UID=alice";
  std::string const host_second =
    "poolfake://x;DRIVER={pg};SERVERNAME=host2;UID=alice";
  registry.configure(host_first, opts);
  registry.configure(host_second, opts);
  uniorm::pooled_connection one = registry.acquire(host_first);
  CHECK(bool(one));
  uniorm::pooled_connection other = registry.acquire(host_second);
  CHECK(bool(other));
}

// Two spellings of one destination are one pool: the key folds the token
// names and their spacing, so writing the same place differently must not
// open a second set of connections. The plain spelling is taken first and
// given back; the spaced one has to find that same connection idle.
void test_registry_keys_one_destination_shared() {
  uniorm::connection_pool_registry& registry =
    uniorm::connection_pool_registry::instance();
  std::string const plain = "poolfake://x;DSN=sharedone;UID=alice";
  std::string const spaced = "poolfake://x;dsn = sharedone ; uid=alice";
  uniorm::pool_options opts = pool_options_for();
  registry.configure(plain, opts);
  registry.configure(spaced, opts);

  int const before = fake_created;
  {
    uniorm::pooled_connection held = registry.acquire(plain);
    CHECK(bool(held));
    CHECK(fake_created == before + 1);
  }
  uniorm::backend::connection_iface* opened = current;
  int const opened_count = fake_created;

  uniorm::pooled_connection again = registry.acquire(spaced);
  CHECK(bool(again));
  // A second open, or a different connection object, is the two spellings
  // keying apart.
  CHECK(fake_created == opened_count);
  CHECK(current == opened);
}

// A pool of four under eight callers: nothing may be in two hands at once, no
// fifth connection may open, and no lease may go missing on the way back. The
// two ends of a hold are the calls the lease itself drives -- a caller taking
// the connection into manual mode, and the pool rolling that mode back before
// it puts the connection idle -- so a connection handed to two borrowers at
// the same time shows here as a second hold over one that was never given
// back.
class stress_connection : public uniorm::backend::connection_iface {
public:
  std::atomic<int> in_hands{ 0 };
  std::atomic<int> takes{ 0 };
  std::atomic<int> gives{ 0 };
  std::atomic<bool> over_held{ false };
  std::atomic<bool> over_released{ false };

  void open(std::string_view) override {}
  void open(uniorm::connection_spec const&) override {}
  void close() override {}
  bool is_open() const noexcept override {
    return true;
  }
  void set_autocommit(bool enabled) override {
    if (enabled) {
      return;
    }
    // A second take over a connection nobody gave back is the same connection
    // in two hands at once.
    if (in_hands.fetch_add(1) != 0) {
      over_held.store(true);
    }
    takes.fetch_add(1);
  }
  void commit() override {}
  void rollback() override {
    // The gauge reads zero already, so this lease came back twice.
    if (in_hands.fetch_sub(1) <= 0) {
      over_released.store(true);
    }
    gives.fetch_add(1);
  }
  uniorm::backend::capabilities caps() const noexcept override {
    return {};
  }
  std::string dbms_name() const override {
    return "stress";
  }
  std::unique_ptr<uniorm::backend::statement_iface>
  create_statement() override {
    return nullptr;
  }
  void* native_handle() noexcept override {
    return nullptr;
  }
};

struct stress_ledger {
  std::mutex mutex;
  std::vector<stress_connection*> made;
  std::atomic<int> openings{ 0 };

  void reset() {
    std::lock_guard lock(mutex);
    made.clear();
    openings.store(0);
  }
  void note(stress_connection* conn) {
    std::lock_guard lock(mutex);
    made.push_back(conn);
    openings.fetch_add(1);
  }
};

stress_ledger& ledger() {
  static stress_ledger state;
  return state;
}

// More callers than connections, for long enough that a waiter has to queue
// rather than find an idle one: eight threads against a pool of four, each
// taking every lease it can back into manual mode so the return path runs the
// same way every time.
void test_pool_holds_its_size_under_threads() {
  ledger().reset();
  uniorm::backend::registry::instance().register_backend("poolstress", [] {
    auto conn = std::make_unique<stress_connection>();
    ledger().note(conn.get());
    return conn;
  });

  uniorm::pool_options opts;
  opts.target = "poolstress://x";
  opts.size = 4;
  opts.acquire_timeout = std::chrono::seconds(5);
  opts.heartbeat_interval = std::chrono::milliseconds(0);

  std::atomic<int> live{ 0 };
  std::atomic<int> widest{ 0 };
  std::atomic<int> timeouts{ 0 };
  std::atomic<int> failures{ 0 };
  std::size_t const threads = 8;
  std::size_t const rounds = 250;

  {
    uniorm::connection_pool pool(opts);
    std::vector<std::thread> workers;
    for (std::size_t worker = 0; worker < threads; ++worker) {
      workers.emplace_back([&] {
        for (std::size_t round = 0; round < rounds; ++round) {
          try {
            uniorm::orm db(pool);
            db.auto_commit(false);
            int const now = live.fetch_add(1) + 1;
            int seen = widest.load();
            while (now > seen && !widest.compare_exchange_weak(seen, now)) {
            }
            // The lease is held for a beat. An unoptimized round overlaps on
            // its own; an -O2 round returns the connection before the next
            // thread wakes, and then the run held nothing concurrently and the
            // widest below says so as a failure of the test, not of the pool.
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            live.fetch_sub(1);
          } catch (uniorm::pool_timeout const&) {
            timeouts.fetch_add(1);
          } catch (...) {
            failures.fetch_add(1);
          }
        }
      });
    }
    for (std::thread& worker : workers) {
      worker.join();
    }

    CHECK(timeouts.load() == 0);
    CHECK(failures.load() == 0);
    // The pool never issued more leases than it was sized for -- and two
    // callers did hold one at a time, or this run overlapped nothing.
    CHECK(widest.load() >= 2);
    CHECK(widest.load() <= 4);
    CHECK(ledger().openings.load() <= 4);
    CHECK(int(pool.idle_count()) == ledger().openings.load());

    int takes = 0;
    int gives = 0;
    for (stress_connection* conn : ledger().made) {
      CHECK(conn->over_held.load() == false);
      CHECK(conn->over_released.load() == false);
      // Every connection came back the number of times it went out, and is
      // nobody's at the end.
      CHECK(conn->in_hands.load() == 0);
      takes += conn->takes.load();
      gives += conn->gives.load();
    }
    CHECK(takes == int(threads * rounds));
    CHECK(gives == takes);
  }
}

}  // namespace

void test_pool() {
  register_fake_backend();
  test_release_drops_the_previous_lease();
  test_release_retires_an_unusable_connection();
  test_transaction_keeps_its_lease_checked_out();
  test_transaction_outlives_the_orm();
  test_transaction_death_returns_the_connection();
  test_release_retires_a_connection_moved_out_of_the_lease();
  test_acquire_retires_a_connection_that_died_idle();
  test_public_lease_access();
  test_identifier_policy_does_not_follow_the_lease();
  test_schema_reports_a_backend_without_introspection();
  test_registry_leases_by_spec();
  test_spec_pool_does_not_share_a_string_pool();
  test_orm_leases_by_spec();
  test_orm_reconnects_by_spec();
  test_spec_pool_refills_from_the_spec();
  test_registry_waiter_does_not_stall_other_keys();
  test_registry_keys_uri_strings_apart();
  test_registry_keys_driver_strings_apart();
  test_registry_keys_one_destination_shared();
  test_pool_holds_its_size_under_threads();
  test_registration_meets_the_maintainer();
}
