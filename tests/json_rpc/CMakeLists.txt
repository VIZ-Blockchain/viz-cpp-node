# A JSON-RPC batch runs its elements in order on a flat stack, whatever its size.
add_executable(json_rpc_batch_runner_tests batch_runner_test.cpp)
target_link_libraries(json_rpc_batch_runner_tests PRIVATE Boost::unit_test_framework)
target_include_directories(json_rpc_batch_runner_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../plugins/json_rpc/include")
add_test(NAME json_rpc_batch_runner COMMAND json_rpc_batch_runner_tests)

# Subscriptions and batches: the real plugin dispatch, with stub methods.
add_executable(json_rpc_batch_streaming_tests batch_streaming_test.cpp)
target_link_libraries(json_rpc_batch_streaming_tests PRIVATE graphene_json_rpc Boost::unit_test_framework)
add_test(NAME json_rpc_batch_streaming COMMAND json_rpc_batch_streaming_tests)
