#include "statement.hpp"

namespace uniorm::odbc {

statement::statement(connection& conn)
  : handle_(conn.native(), "statement"), conn_(&conn) {
  // Set up rows fetched pointer for block fetch support
  SQLRETURN rc =
    SQLSetStmtAttr(native(), SQL_ATTR_ROWS_FETCHED_PTR, &rows_fetched_, 0);
  raise(rc, "set rows fetched pointer");
}

statement::~statement() = default;

statement::statement(statement&&) noexcept = default;

statement& statement::operator=(statement&&) noexcept = default;

void statement::raise(
  SQLRETURN rc, std::string const& context, bool tolerate_no_data) const {
  if (!SQL_SUCCEEDED(rc) && !(tolerate_no_data && rc == SQL_NO_DATA)) {
    conn_->mark_suspect();
  }
  throw_if_error(rc, SQL_HANDLE_STMT, native(), context, tolerate_no_data);
}

void statement::prepare(std::string_view sql) {
  SQLRETURN rc = SQLPrepare(native(),
    reinterpret_cast<SQLCHAR*>(const_cast<char*>(sql.data())),
    static_cast<SQLINTEGER>(sql.size()));
  raise(rc, "prepare statement");
  shape_known_ = false;
  cursor_open_ = false;
}

void statement::classify_result_shape() {
  SQLSMALLINT columns = 0;
  SQLRETURN rc = SQLNumResultCols(native(), &columns);
  if (!SQL_SUCCEEDED(rc)) {
    // The answer is not needed to keep the handle usable, but a connection
    // the driver has lost is worth telling the connection about.
    for (auto const& record : collect_diagnostics(SQL_HANDLE_STMT, native())) {
      if (record.state.rfind("08", 0) == 0) {
        conn_->mark_suspect();
      }
    }
  }
  // A driver that will not answer is taken for one that opens a cursor, so
  // reset() still closes it. Asked once per prepared statement: the same
  // question after every execute costs ~0.26 ms on psqlODBC, and a shape that
  // changes between executions of one text is left to column_count().
  returns_rows_ = !SQL_SUCCEEDED(rc) || columns > 0;
  shape_known_ = true;
}

void statement::execute() {
  SQLRETURN rc = SQLExecute(native());
  raise(rc, "execute statement", /*tolerate_no_data=*/true);
  if (!shape_known_) {
    classify_result_shape();
  }
  cursor_open_ = returns_rows_;
}

bool statement::fetch() {
  rows_fetched_ = 0;
  SQLRETURN rc = SQLFetch(native());
  if (rc == SQL_NO_DATA) {
    return false;
  }
  raise(rc, "fetch row");
  cursor_open_ = true;
  return rows_fetched_ > 0;
}

void statement::set_row_array_size(SQLULEN size) {
  row_array_size_ = size;
  SQLRETURN rc = SQLSetStmtAttr(
    native(), SQL_ATTR_ROW_ARRAY_SIZE, reinterpret_cast<SQLPOINTER>(size), 0);
  raise(rc, "set row array size");
}

void statement::set_paramset_size(SQLULEN size) {
  paramset_size_ = size;
  SQLRETURN rc = SQLSetStmtAttr(
    native(), SQL_ATTR_PARAMSET_SIZE, reinterpret_cast<SQLPOINTER>(size), 0);
  raise(rc, "set paramset size");
}

std::size_t statement::affected_rows() const {
  SQLLEN count = 0;
  SQLRETURN rc = SQLRowCount(native(), &count);
  raise(rc, "query affected row count");
  return count < 0 ? 0 : static_cast<std::size_t>(count);
}

std::size_t statement::column_count() const {
  SQLSMALLINT count = 0;
  SQLRETURN rc = SQLNumResultCols(native(), &count);
  raise(rc, "query result column count");
  if (count > 0) {
    // Rows are pending on a handle that can describe columns, whatever the
    // shape its first execute was classified with.
    cursor_open_ = true;
  }
  return static_cast<std::size_t>(count);
}

void statement::bind_parameter(SQLUSMALLINT index, SQLSMALLINT c_type,
  SQLSMALLINT sql_type, SQLPOINTER value, SQLLEN buffer_length,
  SQLLEN* indicator, SQLULEN column_size, SQLSMALLINT decimal_digits) {
  SQLRETURN rc = SQLBindParameter(native(), index, SQL_PARAM_INPUT, c_type,
    sql_type, column_size, decimal_digits, value, buffer_length, indicator);
  raise(rc, "bind parameter");
}

void statement::bind_column(SQLUSMALLINT index, SQLSMALLINT c_type,
  SQLPOINTER value, SQLLEN buffer_length, SQLLEN* indicator) {
  SQLRETURN rc =
    SQLBindCol(native(), index, c_type, value, buffer_length, indicator);
  raise(rc, "bind column");
}

void statement::close_cursor() {
  SQLRETURN rc = SQLCloseCursor(native());
  raise(rc, "close cursor");
  cursor_open_ = false;
}

void statement::reset() {
  // SQL_CLOSE costs a round trip on MariaDB's driver even when nothing is
  // open, so it goes out only for a handle that may have left rows pending.
  if (cursor_open_) {
    raise(SQLFreeStmt(native(), SQL_CLOSE), "close statement cursor");
    cursor_open_ = false;
  }
  // Bindings go unconditionally: a batch bind handed the driver arrays the
  // backend owns, and this call returns those buffers, so the bindings would
  // name recycled heap until the next bind replaces every one of them.
  SQLRETURN rc = SQLFreeStmt(native(), SQL_RESET_PARAMS);
  raise(rc, "reset parameter bindings");
  rc = SQLFreeStmt(native(), SQL_UNBIND);
  raise(rc, "unbind result columns");

  // Row array size goes back to the one-row floor, not to the connection's
  // default fetch block: whoever binds columns says how many rows at a time
  // it can land, and the core re-applies its default through
  // set_row_array_size at every bind. Until then, one row is the only size
  // no binding can overflow.
  if (row_array_size_ != 1) {
    row_array_size_ = 1;
    rc = SQLSetStmtAttr(
      native(), SQL_ATTR_ROW_ARRAY_SIZE, reinterpret_cast<SQLPOINTER>(1), 0);
    raise(rc, "reset row array size");
  }
  // Reset paramset size to 1 for next use
  if (paramset_size_ != 1) {
    paramset_size_ = 1;
    rc = SQLSetStmtAttr(
      native(), SQL_ATTR_PARAMSET_SIZE, reinterpret_cast<SQLPOINTER>(1), 0);
    raise(rc, "reset paramset size");
  }
}

}  // namespace uniorm::odbc
