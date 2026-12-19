add_library(sqlite_mt
  core/bytes.cpp
  core/check.cpp
  core/crc32c.cpp
  core/latch.cpp
  core/limits.cpp
  core/metrics.cpp
  core/status.cpp
  core/test_points.cpp
  core/version.cpp
  storage/btree.cpp
  storage/btree_write.cpp
  storage/ordered_table.cpp
  storage/pager.cpp
  storage/rowid.cpp
  storage/schema.cpp
  format/compare.cpp
  format/database_header.cpp
  format/sqlite_codec.cpp
  scheduler/thread_pool.cpp
  storage/versioned_table.cpp
  transaction/connection.cpp
  transaction/snapshot_registry.cpp
  transaction/transaction_manager.cpp
  vfs/memory_vfs.cpp
  vfs/os_vfs_posix.cpp
  vfs/os_vfs_windows.cpp)
add_library(sqlite_mt::sqlite_mt ALIAS sqlite_mt)

# Public headers live in include/; internal headers under src/ are included
# as "core/status.h" and are not part of the installed API.
target_include_directories(sqlite_mt
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${PROJECT_SOURCE_DIR}/src")

target_compile_definitions(sqlite_mt PRIVATE
  SQLITE_MT_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  SQLITE_MT_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  SQLITE_MT_VERSION_PATCH=${PROJECT_VERSION_PATCH}
  SQLITE_MT_VERSION_STRING="${PROJECT_VERSION}")

# std::thread, std::mutex and std::condition_variable need the platform
# threads library on some systems.
find_package(Threads REQUIRED)
target_link_libraries(sqlite_mt PUBLIC Threads::Threads)

# Test sync points (core/test_points.h) are compiled in only for builds with
# tests, so release builds of the engine carry no hooks.
if(SQLITE_MT_TEST_POINTS)
  target_compile_definitions(sqlite_mt PUBLIC SQLITE_MT_TEST_POINTS=1)
endif()

sqlite_mt_configure_target(sqlite_mt)
