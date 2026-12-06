add_executable(network_broadcast_accept_relay_tests accept_and_relay_test.cpp)
target_link_libraries(network_broadcast_accept_relay_tests PRIVATE Boost::unit_test_framework)
target_include_directories(network_broadcast_accept_relay_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/network_broadcast_api/include")
add_test(NAME network_broadcast_accept_relay COMMAND network_broadcast_accept_relay_tests)

# The duplicate check compares the signed transaction, not only its ID. Needs fc to pack it.
add_executable(network_broadcast_same_signed_tests same_signed_transaction_test.cpp)
target_link_libraries(network_broadcast_same_signed_tests PRIVATE graphene_protocol fc Boost::unit_test_framework)
target_include_directories(network_broadcast_same_signed_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/network_broadcast_api/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../libraries/protocol/include")
add_test(NAME network_broadcast_same_signed COMMAND network_broadcast_same_signed_tests)

# Confirmation callbacks: one registration per request, even for the same transaction ID.
add_executable(network_broadcast_confirmation_callbacks_tests confirmation_callbacks_test.cpp)
target_link_libraries(network_broadcast_confirmation_callbacks_tests PRIVATE Boost::unit_test_framework)
target_include_directories(network_broadcast_confirmation_callbacks_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/network_broadcast_api/include")
add_test(NAME network_broadcast_confirmation_callbacks COMMAND network_broadcast_confirmation_callbacks_tests)
