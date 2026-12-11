add_executable(webserver_ip_counter_tests ip_counter_test.cpp)
target_link_libraries(webserver_ip_counter_tests PRIVATE Boost::unit_test_framework)
target_include_directories(webserver_ip_counter_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/webserver/include")
add_test(NAME webserver_ip_counter COMMAND webserver_ip_counter_tests)

# X-Forwarded-For: the client behind our proxies, whatever the client itself put in the header.
add_executable(webserver_forwarded_for_tests forwarded_for_test.cpp)
target_link_libraries(webserver_forwarded_for_tests PRIVATE Boost::unit_test_framework)
target_include_directories(webserver_forwarded_for_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/webserver/include")
add_test(NAME webserver_forwarded_for COMMAND webserver_forwarded_for_tests)

# Open WebSocket connections per client IP.
add_executable(webserver_connection_limit_tests connection_limit_test.cpp)
target_link_libraries(webserver_connection_limit_tests PRIVATE Boost::unit_test_framework)
target_include_directories(webserver_connection_limit_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/webserver/include")
add_test(NAME webserver_connection_limit COMMAND webserver_connection_limit_tests)
