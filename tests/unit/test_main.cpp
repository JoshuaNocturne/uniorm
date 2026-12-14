#include <cstdio>

#include "check.hpp"

void test_pfr();
void test_row();
void test_decimal();
void test_params();
void test_converter();
void test_expression();
void test_registry();
void test_orm_crud_helpers();
void test_batch_shape();
void test_fold_batch();
void test_array_probe();
void test_orm_validate();
void test_identifier_resolution();
void test_binding_order();
void test_result_set_may_outlive_its_connection();
void test_backend_registry();
void test_pool();
void test_log();
void test_async_task();
void test_async_orm();
#ifdef UNIORM_TEST_GEN
void test_gen_config();
void test_gen_ddl();
void test_gen_output();
void test_gen_reader();
#endif

int main() {
  // A crash must not lose which test was running: nothing sits buffered.
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("Starting unit tests...\n");
  RUN(test_pfr);
  RUN(test_row);
  RUN(test_decimal);
  RUN(test_params);
  RUN(test_converter);
  RUN(test_expression);
  RUN(test_registry);
  RUN(test_orm_crud_helpers);
  RUN(test_batch_shape);
  RUN(test_fold_batch);
  RUN(test_array_probe);
  RUN(test_orm_validate);
  RUN(test_identifier_resolution);
  RUN(test_binding_order);
  RUN(test_result_set_may_outlive_its_connection);
  RUN(test_backend_registry);
  RUN(test_pool);
  RUN(test_log);
  RUN(test_async_task);
  RUN(test_async_orm);
#ifdef UNIORM_TEST_GEN
  RUN(test_gen_config);
  RUN(test_gen_ddl);
  RUN(test_gen_output);
  RUN(test_gen_reader);
#endif

  return uniorm::test::report();
}
