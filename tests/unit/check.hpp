#pragma once

#include <cstdio>

namespace uniorm::test {

inline int& failure_count() {
  static int count = 0;
  return count;
}

// How a target ends: the count says whether anything failed, and the number
// goes out with it so a leg that failed names how many.
inline int report() {
  int const failures = failure_count();
  if (failures == 0) {
    std::printf("all tests passed\n");
    return 0;
  }
  std::printf("%d test(s) failed\n", failures);
  return 1;
}

}  // namespace uniorm::test

// Runs a named case and says which one it is running, so a crash in the output
// still names the case that was on the stack.
#define RUN(case_name)                          \
  do {                                          \
    std::printf("Running %s...\n", #case_name); \
    case_name();                                \
  } while (0)

#define CHECK(cond)                                               \
  do {                                                            \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++uniorm::test::failure_count();                            \
    }                                                             \
  } while (0)

#define CHECK_THROWS(expr, exception_type)                                 \
  do {                                                                     \
    bool caught_ = false;                                                  \
    try {                                                                  \
      (void)(expr);                                                        \
    } catch (exception_type const&) {                                      \
      caught_ = true;                                                      \
    }                                                                      \
    if (!caught_) {                                                        \
      std::printf("FAIL %s:%d: expected %s from %s\n", __FILE__, __LINE__, \
        #exception_type, #expr);                                           \
      ++uniorm::test::failure_count();                                     \
    }                                                                      \
  } while (0)
