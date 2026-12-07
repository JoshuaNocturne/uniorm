#pragma once

// Private header: ODBC connection handle wrapper. Not installed.

#include <chrono>
#include <memory>
#include <string_view>

#include "environment.hpp"
#include "error.hpp"
#include "handles.hpp"

namespace uniorm::odbc {

// RAII wrapper for SQLHDBC. Move-only.
class UNIORM_ODBC_API connection {
public:
  explicit connection(std::shared_ptr<environment> env);
  ~connection();

  connection(connection&&) noexcept;
  connection& operator=(connection&&) noexcept;

  connection(connection const&) = delete;
  connection& operator=(connection const&) = delete;

  void open(std::string_view connection_string);
  void close();
  bool is_open() const noexcept {
    if (!open_) {
      return false;
    }
    auto const now = clock_type::now();
    // The last confirmation covers a handle that has done nothing but succeed
    // for less than a window: anything else asks the driver, which for some
    // drivers answers with a round trip.
    if (!suspect_ && now - confirmed_ < confirm_window) {
      return true;
    }
    SQLUINTEGER dead = SQL_CD_FALSE;
    SQLRETURN rc = SQLGetConnectAttr(
      native(), SQL_ATTR_CONNECTION_DEAD, &dead, sizeof(dead), nullptr);
    // A driver without this attribute leaves the open flag as the only answer.
    if (!SQL_SUCCEEDED(rc)) {
      return open_;
    }
    if (dead == SQL_CD_FALSE) {
      suspect_ = false;
      confirmed_ = now;
      return true;
    }
    return false;
  }

  // A failed call is the one thing that makes the cached answer stale before
  // its window runs out, so every path that raises a driver error says so here.
  void mark_suspect() const noexcept {
    suspect_ = true;
  }

  void set_autocommit(bool enabled);
  void commit();
  void rollback();

  SQLHDBC native() const noexcept {
    return static_cast<SQLHDBC>(handle_.get());
  }

private:
  using clock_type = std::chrono::steady_clock;
  // Long against a hot loop, which may ask twice per call, and short against
  // the idle timeouts a server is run with, which is what this has to notice.
  static constexpr auto confirm_window = std::chrono::milliseconds(25);

  void raise(SQLRETURN rc, std::string const& context);

  std::shared_ptr<environment> env_;
  detail::dbc_handle handle_;
  bool open_ = false;
  mutable bool suspect_ = false;
  mutable clock_type::time_point confirmed_ = clock_type::now();
};

}  // namespace uniorm::odbc
