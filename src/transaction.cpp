#include "uniorm/transaction.hpp"

#include <utility>

#include <uniorm/connection.hpp>
#include <uniorm/log.hpp>

namespace uniorm {

bool transaction::active() const noexcept {
  return conn_ != nullptr;
}

transaction::transaction(connection& conn)
  : conn_(&conn), keepalive_(conn.lease_ref_.lock()) {
  // Only a transaction that switched autocommit off may switch it back on: a
  // caller who put the connection in manual mode on purpose keeps it.
  owns_mode_ = conn.autocommit();
  if (owns_mode_) {
    conn_->set_autocommit(false);
  }
}

transaction::~transaction() {
  if (conn_) {
    try {
      rollback();
    } catch (...) {
      // destruction must not throw; what the roll back said goes to the sink
      detail::log(log_level::warn, "core.transaction", [] {
        return "a roll back out of a live transaction's destructor was "
               "dropped: " +
               detail::current_exception_text();
      });
    }
  }
}

void transaction::finish() noexcept {
  conn_ = nullptr;
  owns_mode_ = false;
  keepalive_.reset();
}

transaction::transaction(transaction&& other) noexcept
  : conn_(other.conn_), owns_mode_(other.owns_mode_),
    keepalive_(std::move(other.keepalive_)) {
  other.finish();
}

transaction& transaction::operator=(transaction&& other) noexcept {
  if (this != &other) {
    if (conn_) {
      try {
        rollback();
      } catch (...) {
        detail::log(log_level::warn, "core.transaction", [] {
          return "a roll back out of a moved-over transaction was dropped: " +
                 detail::current_exception_text();
        });
      }
    }
    conn_ = other.conn_;
    owns_mode_ = other.owns_mode_;
    keepalive_ = std::move(other.keepalive_);
    other.finish();
  }
  return *this;
}

void transaction::commit() {
  if (!conn_) {
    return;
  }
  conn_->commit();
  if (owns_mode_) {
    conn_->set_autocommit(true);
  }
  finish();
}

void transaction::rollback() {
  if (!conn_) {
    return;
  }
  conn_->rollback();
  if (owns_mode_) {
    conn_->set_autocommit(true);
  }
  finish();
}

}  // namespace uniorm
