add_executable(sqlite_mt_unit_tests
  version_test.cpp
  core/status_test.cpp
  core/result_test.cpp
  core/limits_test.cpp
  core/bytes_test.cpp
  core/crc32c_test.cpp
  core/latch_test.cpp
  storage/ordered_table_test.cpp
  property/ordered_table_property_test.cpp
  vfs/memory_vfs_test.cpp
  vfs/os_vfs_test.cpp
  support/interleaving_test.cpp
  core/test_points_test.cpp
  storage/versioned_table_test.cpp
  transaction/snapshot_registry_test.cpp
  transaction/transaction_manager_test.cpp
  transaction/scan_validation_test.cpp
  transaction/insert_uniqueness_test.cpp
  transaction/concurrency_proof_test.cpp
  transaction/garbage_collection_test.cpp
  transaction/cursor_test.cpp
  transaction/connection_test.cpp
  scheduler/thread_pool_test.cpp
  core/metrics_test.cpp
  transaction/metrics_test.cpp
  oracle/sqlite_oracle_test.cpp
  format/sqlite_codec_test.cpp
  format/compare_test.cpp
  storage/pager_test.cpp
  storage/btree_test.cpp
  storage/btree_write_test.cpp
  storage/index_write_test.cpp
  property/history_checker_test.cpp)

target_link_libraries(sqlite_mt_unit_tests PRIVATE
  sqlite_mt::sqlite_mt
  GTest::gtest_main
  sqlite3_oracle)

# Unit tests exercise internal headers under src/ as well as the public API.
target_include_directories(sqlite_mt_unit_tests PRIVATE
  "${PROJECT_SOURCE_DIR}/src"
  "${PROJECT_SOURCE_DIR}/tests")  # tests/support/

target_compile_definitions(sqlite_mt_unit_tests PRIVATE
  EXPECTED_VERSION_STRING="${PROJECT_VERSION}")

sqlite_mt_configure_target(sqlite_mt_unit_tests)

# A hanging test must fail, not stall CI: every test gets a time limit.
gtest_discover_tests(sqlite_mt_unit_tests
  DISCOVERY_TIMEOUT 30
  PROPERTIES TIMEOUT 120)
