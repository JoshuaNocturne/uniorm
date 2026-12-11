#pragma once

#include <memory>

#include <uniorm/export.hpp>

namespace uniorm {

class connection;

// RAII transaction scope: switches the connection out of autocommit on
// construction unless the connection is already manual; uncommitted work is
// rolled back on destruction. It only restores the commit mode it changed.
class UNIORM_API transaction {
public:
  explicit transaction(connection& conn);
  ~transaction();

  transaction(transaction&&) noexcept;
  transaction& operator=(transaction&&) noexcept;

  transaction(transaction const&) = delete;
  transaction& operator=(transaction const&) = delete;

  void commit();
  void rollback();

  bool active() const noexcept;

private:
  // Every way a transaction ends goes through here, so "still live" has one
  // carrier and cannot drift between flags.
  void finish() noexcept;

  connection* conn_ = nullptr;
  // Whether this transaction is the one that turned autocommit off.
  bool owns_mode_ = false;
  // Keeps a pooled connection's lease alive until this handle ends.
  std::shared_ptr<void> keepalive_;
};

}  // namespace uniorm
