#pragma once

// Minimal fixed-size connection pool: lazy creation, borrow/return, timeout.
// All pools share ONE background scheduler thread (enabled per pool when
// heartbeat_interval > 0) which periodically runs heartbeat_sql on idle
// connections and drops any whose idle time exceeds max_idle_time or whose
// heartbeat fails. Connections idle beyond max_idle_time are also dropped
// when handed out by acquire(). A connection coming back is reset first:
// pending work is rolled back, autocommit restored, and any identifier policy
// cleared, or it is retired if that fails. A transaction begun on a lease
// keeps the connection checked out while it is active. A checked-out
// connection keeps the pool's shared state alive, so a lease may outlive the
// pool object that issued it.

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <variant>

#include <uniorm/connection.hpp>
#include <uniorm/connection_spec.hpp>
#include <uniorm/error.hpp>
#include <uniorm/export.hpp>

namespace uniorm {

struct pool_options {
  // What this pool opens, one of two shapes: the caller's own connection
  // string, or the pieces a backend is left to spell. A pool made from a
  // spec never shares its key with one made from a string, because deciding
  // they name the same database would take a driver's vocabulary.
  std::variant<std::string, connection_spec> target = std::string();
  std::size_t size = 8;
  std::chrono::milliseconds acquire_timeout{ 5000 };
  // 0 disables the background maintainer; acquire() still drops connections
  // idle beyond max_idle_time.
  std::chrono::milliseconds heartbeat_interval{ 30000 };
  std::chrono::milliseconds max_idle_time{ 600000 };
  std::string heartbeat_sql = "SELECT 1";
};

namespace pool_detail {
struct lease_state;
struct shared_state;  // pool internals, shared with the global scheduler
}  // namespace pool_detail

class connection_pool;

class UNIORM_API pooled_connection {
public:
  ~pooled_connection();

  pooled_connection(pooled_connection&&) noexcept;
  pooled_connection& operator=(pooled_connection&&) noexcept;

  pooled_connection(pooled_connection const&) = delete;
  pooled_connection& operator=(pooled_connection const&) = delete;

  explicit operator bool() const noexcept;

  bool is_open() const noexcept;

  // The leased connection, valid while this handle still holds it.
  connection& get() &;
  connection const& get() const&;
  connection* operator->() &;
  connection const* operator->() const&;

  // A temporary returns its connection to the pool at the same semicolon.
  connection& get() && = delete;
  connection const& get() const&& = delete;
  connection* operator->() && = delete;
  connection const* operator->() const&& = delete;

private:
  friend class connection_pool;
  pooled_connection(
    std::shared_ptr<pool_detail::shared_state> state, connection conn);

  void require_valid() const;

  // Shared with any transaction begun on this lease, so the connection is
  // returned to the pool only after both have ended.
  std::shared_ptr<pool_detail::lease_state> lease_;
  connection* conn_ = nullptr;
  bool valid_ = false;
};

class UNIORM_API connection_pool {
public:
  explicit connection_pool(pool_options options);
  ~connection_pool();

  connection_pool(connection_pool&&) = delete;
  connection_pool& operator=(connection_pool&&) = delete;
  connection_pool(connection_pool const&) = delete;
  connection_pool& operator=(connection_pool const&) = delete;

  pooled_connection acquire();  // throws pool_timeout after acquire_timeout
  std::size_t capacity() const;
  // Idle connections the pool holds. One with a heartbeat still out counts,
  // since the pool cannot know it is dead, but is not handed out until it is.
  std::size_t idle_count() const;
  // Successful heartbeat statements executed by the maintainer so far.
  unsigned long long heartbeats_executed() const;

private:
  std::shared_ptr<pool_detail::shared_state>
    impl_;  // scheduler holds weak refs
};

// Global registry of connection pools, keyed by where they connect and who
// they connect as. orm uses this to automatically pool connections.
class UNIORM_API connection_pool_registry {
public:
  static connection_pool_registry& instance();

  pooled_connection acquire(std::string const& connection_string);
  pooled_connection acquire(connection_spec const& spec);

  void configure(std::string const& connection_string, pool_options opts);
  void configure(connection_spec const& spec, pool_options opts);

private:
  connection_pool_registry() = default;

  static std::string make_key(std::string const& connection_string);
  static std::string make_key(connection_spec const& spec);

  // The shared half of the two acquires: the pool for this key, made from
  // opts if there is none yet.
  pooled_connection acquire_keyed(std::string const& key, pool_options opts);

  std::mutex mutex_;
  // Shared so a lookup can hand the pool out and release the lock before the
  // caller waits on it.
  std::map<std::string, std::shared_ptr<connection_pool>> pools_;
};

}  // namespace uniorm
