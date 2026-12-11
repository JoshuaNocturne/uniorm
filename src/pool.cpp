#include <uniorm/pool.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <uniorm/log.hpp>

namespace uniorm {

struct pool_detail::shared_state {
  struct idle_entry {
    connection conn;
    std::chrono::steady_clock::time_point released_at;
  };

  pool_options options;
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<idle_entry> idle;
  // Connections the maintainer has taken out of `idle` while their heartbeat
  // is outstanding: still counted as idle, but not borrowable until it answers.
  std::size_t under_maintenance = 0;
  std::size_t created = 0;
  std::atomic<unsigned long long> heartbeats{ 0 };
  // Scheduler bookkeeping, not the pool's: every read and write of it is under
  // the scheduler's mutex, from either add() or the worker between passes.
  std::chrono::steady_clock::time_point next_tick;

  bool expired(idle_entry const& e) const {
    return std::chrono::steady_clock::now() - e.released_at >
           options.max_idle_time;
  }

  // Hand a connection back: reset it, then park it as idle or retire it.
  // Leases call this from their destructor, which may sit under a noexcept
  // deleter or a transaction's teardown, so it must not throw.
  void release(connection conn) noexcept {
    // A closed or moved-from handle has no work to roll back and cannot be
    // pooled, so it is retired without asking the backend to reset it.
    bool reusable = conn.is_open();
    if (reusable) {
      // Reset before pooling, outside the mutex: it may round-trip to the
      // backend.
      try {
        conn.reset();
      } catch (...) {
        reusable = false;
        try {
          detail::log(log_level::warn, "core.pool", [] {
            return "a connection handed back with work pending could not be "
                   "reset, so it is closed instead of pooled: " +
                   detail::current_exception_text();
          });
        } catch (...) {
          // the record is worth less than keeping this path non-throwing
        }
      }
    }
    try {
      std::lock_guard lock(mutex);
      if (reusable) {
        try {
          idle.push_back({ std::move(conn), std::chrono::steady_clock::now() });
        } catch (...) {
          --created;  // could not park it: retire rather than leak the slot
        }
      } else {
        --created;
      }
    } catch (...) {
      // The lock itself failed: the connection closes on unwind and its slot
      // stays counted, which only narrows the pool.
    }
    cv.notify_one();
  }

  // One maintenance pass: drop idle-expired connections, heartbeat the rest.
  // Called by the global scheduler thread; uses only this pool's own mutex.
  void run_maintenance() {
    std::unique_lock lock(mutex);
    std::vector<idle_entry> evicted;
    for (auto it = idle.begin(); it != idle.end();) {
      if (expired(*it)) {
        evicted.push_back(std::move(*it));
        it = idle.erase(it);
        --created;
      } else {
        ++it;
      }
    }
    // take the rest out so heartbeats run without holding the lock
    // (a heartbeat must not observe the pool mutex, e.g. via idle_count())
    std::vector<idle_entry> checking = std::move(idle);
    idle.clear();
    under_maintenance = checking.size();
    lock.unlock();

    evicted.clear();  // disconnect outside the lock: can block on the server

    // One lock per verdict, credit and entry changing hands in it: batching
    // these to the pass end would over-count dead and park live connections.
    for (auto& e : checking) {
      bool alive = true;
      try {
        e.conn.execute(options.heartbeat_sql);
        ++heartbeats;
      } catch (...) {
        alive = false;  // heartbeat failed: connection is considered dead
        detail::log(log_level::warn, "core.pool", [] {
          return "a heartbeat failed; the connection it ran on is dropped: " +
                 detail::current_exception_text();
        });
      }
      {
        std::lock_guard relock(mutex);
        if (alive) {
          idle.push_back(std::move(e));
        } else {
          --created;
        }
        --under_maintenance;
      }
      cv.notify_all();
    }
  }
};

struct pool_detail::lease_state {
  // The pool's shared half, not the pool object: a lease can outlive a
  // locally scoped pool (a transaction may hold it), and handing the
  // connection back must not reach through a dead owner.
  std::shared_ptr<shared_state> state;
  connection conn;

  lease_state(std::shared_ptr<shared_state> state, connection conn)
    : state(std::move(state)), conn(std::move(conn)) {}

  ~lease_state() {
    state->release(std::move(conn));
  }
};

namespace {

// One background thread servicing every connection_pool that opted into
// heartbeats. Pools are tracked as weak_ptr so a destroyed pool is simply
// skipped; locking the weak_ptr keeps the impl alive during a maintenance
// pass. Nothing here may be reached from a pool destructor: the registry's own
// pools outlive this function-local static, so only the worker drops a dead
// pool from `pools`.
struct scheduler {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<std::weak_ptr<pool_detail::shared_state>> pools;
  std::thread worker;
  bool running = false;
  bool stop = false;

  static scheduler& instance() {
    static scheduler s;
    return s;
  }

  void add(std::shared_ptr<pool_detail::shared_state> const& p) {
    bool need_start;
    {
      std::lock_guard lock(mutex);
      p->next_tick =
        std::chrono::steady_clock::now() + p->options.heartbeat_interval;
      pools.push_back(p);
      need_start = !running && !stop;
      if (need_start) {
        running = true;
      }
    }
    cv.notify_all();
    if (need_start) {
      if (worker.joinable()) {
        worker.join();  // previous run already exited (registry was empty)
      }
      worker = std::thread([this] { run(); });
    }
  }

  void run() {
    std::unique_lock lock(mutex);
    while (!stop) {
      pools.erase(std::remove_if(pools.begin(), pools.end(),
                    [](std::weak_ptr<pool_detail::shared_state> const& wp) {
                      return wp.expired();
                    }),
        pools.end());
      if (pools.empty()) {
        running = false;
        break;
      }

      auto now = std::chrono::steady_clock::now();
      auto earliest = std::chrono::steady_clock::time_point::max();
      for (auto& wp : pools) {
        if (auto sp = wp.lock()) {
          if (sp->next_tick < earliest) {
            earliest = sp->next_tick;
          }
        }
      }
      if (earliest > now) {
        cv.wait_until(lock, earliest);
        continue;
      }

      std::vector<std::shared_ptr<pool_detail::shared_state>> due;
      for (auto& wp : pools) {
        if (auto sp = wp.lock()) {
          if (sp->next_tick <= now) {
            due.push_back(std::move(sp));
          }
        }
      }
      lock.unlock();

      for (auto& sp : due) {
        sp->run_maintenance();
      }
      auto next = std::chrono::steady_clock::now();

      lock.lock();
      for (auto& sp : due) {
        sp->next_tick = next + sp->options.heartbeat_interval;
      }
    }
  }

  ~scheduler() {
    {
      std::lock_guard lock(mutex);
      stop = true;
    }
    cv.notify_all();
    if (worker.joinable()) {
      worker.join();
    }
  }
};

}  // namespace

connection_pool::connection_pool(pool_options options)
  : impl_(std::make_shared<pool_detail::shared_state>()) {
  impl_->options = std::move(options);
  if (impl_->options.heartbeat_interval > std::chrono::milliseconds::zero()) {
    scheduler::instance().add(impl_);
  }
}

connection_pool::~connection_pool() {
  // The registry's pools outlive the scheduler static, so this destructor must
  // not reach it; run() drops the dead weak_ptr on its next pass.
}

pooled_connection connection_pool::acquire() {
  std::unique_lock lock(impl_->mutex);
  auto deadline =
    std::chrono::steady_clock::now() + impl_->options.acquire_timeout;
  while (true) {
    if (!impl_->idle.empty()) {
      {
        pool_detail::shared_state::idle_entry entry =
          std::move(impl_->idle.back());
        impl_->idle.pop_back();
        bool const expired = impl_->expired(entry);
        lock.unlock();
        // A connection that died while idle is retired, not handed on.
        // is_open() is the backend's own liveness answer, read off the mutex: a
        // local check (ODBC's dead attribute, libpq's PQstatus), not a round
        // trip.
        if (!expired && entry.conn.is_open()) {
          try {
            return pooled_connection(impl_, std::move(entry.conn));
          } catch (...) {
            lock.lock();
            --impl_->created;
            lock.unlock();
            impl_->cv.notify_one();
            throw;
          }
        }
        // entry is destroyed here, off the mutex: closing a connection can
        // block on the server, and the pool lock must not be held across that.
      }
      lock.lock();
      --impl_->created;
      impl_->cv.notify_one();  // slot freed; a waiter may create a fresh one
      continue;  // the lock is held again for the next turn
    }
    if (impl_->created < impl_->options.size) {
      ++impl_->created;
      lock.unlock();
      try {
        connection conn =
          std::visit([](auto const& what) { return connection(what); },
            impl_->options.target);
        return pooled_connection(impl_, std::move(conn));
      } catch (...) {
        {
          std::lock_guard relock(impl_->mutex);
          --impl_->created;
        }
        impl_->cv.notify_one();
        throw;
      }
    }
    if (impl_->cv.wait_until(lock, deadline) == std::cv_status::timeout &&
        impl_->idle.empty()) {
      throw pool_timeout(
        "no connection became available within acquire_timeout");
    }
  }
}

std::size_t connection_pool::capacity() const {
  return impl_->options.size;
}

std::size_t connection_pool::idle_count() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->idle.size() + impl_->under_maintenance;
}

unsigned long long connection_pool::heartbeats_executed() const {
  return impl_->heartbeats.load();
}

pooled_connection::pooled_connection(
  std::shared_ptr<pool_detail::shared_state> state, connection conn)
  : lease_(std::make_shared<pool_detail::lease_state>(
      std::move(state), std::move(conn))),
    conn_(&lease_->conn), valid_(true) {
  lease_->conn.lease_ref_ = lease_;
}

pooled_connection::~pooled_connection() = default;

pooled_connection::pooled_connection(pooled_connection&& other) noexcept
  : lease_(std::move(other.lease_)), conn_(other.conn_), valid_(other.valid_) {
  other.conn_ = nullptr;
  other.valid_ = false;
}

pooled_connection& pooled_connection::operator=(
  pooled_connection&& other) noexcept {
  if (this != &other) {
    lease_ = std::move(other.lease_);
    conn_ = other.conn_;
    valid_ = other.valid_;
    other.conn_ = nullptr;
    other.valid_ = false;
  }
  return *this;
}

pooled_connection::operator bool() const noexcept {
  return is_open();
}

bool pooled_connection::is_open() const noexcept {
  return valid_ && conn_ && conn_->is_open();
}

connection& pooled_connection::get() & {
  require_valid();
  return *conn_;
}

connection const& pooled_connection::get() const& {
  require_valid();
  return *conn_;
}

connection* pooled_connection::operator->() & {
  require_valid();
  return conn_;
}

connection const* pooled_connection::operator->() const& {
  require_valid();
  return conn_;
}

void pooled_connection::require_valid() const {
  if (!valid_ || !conn_ || !conn_->is_open()) {
    throw uniorm_error(
      "pooled_connection: the lease no longer holds an open connection");
  }
}

// --- connection_pool_registry ---

namespace {

std::string to_lower(std::string_view s) {
  std::string result(s);
  std::transform(result.begin(), result.end(), result.begin(),
    [](unsigned char c) { return std::tolower(c); });
  return result;
}

std::string trim(std::string_view s) {
  auto start = s.find_first_not_of(" \t\r\n");
  if (start == std::string_view::npos)
    return "";
  auto end = s.find_last_not_of(" \t\r\n");
  return std::string(s.substr(start, end - start + 1));
}

// Cut a connection string on the semicolons that sit outside a braced value,
// so `DSN={a;b}` yields one token. Doubling a closing brace to spell one is
// beyond this split, and a string whose last brace never closes cuts it short;
// both come back with less than the whole string, which is the caller's
// signal to stop trusting the parse.
std::vector<std::string_view> split_tokens(
  std::string_view sv, bool& reached_end) {
  std::vector<std::string_view> tokens;
  std::size_t depth = 0;
  std::size_t start = 0;
  for (std::size_t pos = 0; pos < sv.size(); ++pos) {
    char const marker = sv[pos];
    if (marker == '{') {
      ++depth;
    } else if (marker == '}') {
      if (depth == 0) {
        reached_end = false;
        return tokens;
      }
      --depth;
    } else if (marker == ';' && depth == 0) {
      tokens.push_back(sv.substr(start, pos - start));
      start = pos + 1;
    }
  }
  if (depth != 0) {
    reached_end = false;
    return tokens;
  }
  tokens.push_back(sv.substr(start));
  return tokens;
}

}  // namespace

std::string connection_pool_registry::make_key(
  std::string const& connection_string) {
  std::string dsn, uid;
  bool dsn_seen = false;

  bool reached_end = true;
  auto const tokens =
    split_tokens(std::string_view(connection_string), reached_end);
  for (auto token : tokens) {
    auto eq = token.find('=');
    if (eq == std::string_view::npos)
      continue;
    auto key = to_lower(trim(token.substr(0, eq)));
    auto value = trim(token.substr(eq + 1));
    if (key == "dsn") {
      dsn = value;
      dsn_seen = true;
    } else if (key == "uid" || key == "user" || key == "username")
      uid = value;
  }

  // Three shapes leave this parse unable to say where the string reaches: a
  // URI carries no DSN= token at all, a DSN-less string (DRIVER={...};UID=u)
  // names its server in tokens we do not read, and an unbalanced brace cuts
  // the value in the wrong place. Keying those by whatever was read would hand
  // one pool to places that differ, so the whole string is the key.
  if (!dsn_seen || !reached_end)
    return "str=" + connection_string;
  return "dsn=" + dsn + "|uid=" + uid;
}

std::string connection_pool_registry::make_key(connection_spec const& spec) {
  // Out of the key, as a password is out of the string form's key: a pool is
  // shared by everyone who reaches the same place as the same user. A spec's
  // key matches no string's, because settling whether they name one database
  // would take a dialect's vocabulary.
  return "spec=" + spec.scheme + "|target=" + spec.target +
         "|user=" + spec.user;
}

connection_pool_registry& connection_pool_registry::instance() {
  static connection_pool_registry reg;
  return reg;
}

pooled_connection connection_pool_registry::acquire(
  std::string const& connection_string) {
  pool_options opts;
  opts.target = connection_string;
  return acquire_keyed(make_key(connection_string), std::move(opts));
}

pooled_connection connection_pool_registry::acquire(
  connection_spec const& spec) {
  pool_options opts;
  opts.target = spec;
  return acquire_keyed(make_key(spec), std::move(opts));
}

pooled_connection connection_pool_registry::acquire_keyed(
  std::string const& key, pool_options opts) {
  std::shared_ptr<connection_pool> pool;
  {
    std::lock_guard lock(mutex_);
    auto it = pools_.find(key);
    if (it == pools_.end()) {
      auto made = std::make_shared<connection_pool>(std::move(opts));
      it = pools_.emplace(key, std::move(made)).first;
    }
    pool = it->second;
  }
  // Outside the registry lock: a full pool parks here for acquire_timeout, and
  // holding the lock across that would stall every other key's first acquire.
  return pool->acquire();
}

void connection_pool_registry::configure(
  std::string const& connection_string, pool_options opts) {
  opts.target = connection_string;
  std::lock_guard lock(mutex_);
  auto pool = std::make_shared<connection_pool>(std::move(opts));
  pools_.emplace(make_key(connection_string), std::move(pool));
}

void connection_pool_registry::configure(
  connection_spec const& spec, pool_options opts) {
  opts.target = spec;
  std::lock_guard lock(mutex_);
  auto pool = std::make_shared<connection_pool>(std::move(opts));
  pools_.emplace(make_key(spec), std::move(pool));
}

}  // namespace uniorm
