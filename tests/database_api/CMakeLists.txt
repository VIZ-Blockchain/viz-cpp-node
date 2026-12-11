# set_block_applied_callback subscriptions: registration from the webserver pool, retirement
# from the applied_block thread. Header-only, no chain link.
add_executable(database_api_block_subscriptions_tests block_subscriptions_test.cpp)
target_link_libraries(database_api_block_subscriptions_tests PRIVATE Boost::unit_test_framework)
target_include_directories(database_api_block_subscriptions_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/database_api/include")
add_test(NAME database_api_block_subscriptions COMMAND database_api_block_subscriptions_tests)
