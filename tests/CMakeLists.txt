# Test suites. Each is a standalone executable with its own main.
set(TF_TEST_TARGETS
    test_smoke
    test_core
    test_storage
    test_concurrency
    test_property
    test_resilience
    test_tcp)

foreach(t ${TF_TEST_TARGETS})
  add_executable(${t} ${t}.cpp)
  target_link_libraries(${t} PRIVATE TransferFabric::transfer_fabric)
  add_test(NAME ${t} COMMAND ${t})
endforeach()

if(TF_BUILD_CLI)
  add_executable(test_cli test_cli.cpp)
  target_link_libraries(test_cli PRIVATE TransferFabric::transfer_fabric)
  target_compile_definitions(test_cli PRIVATE "TF_CLI_PATH=\"$<TARGET_FILE:transfer-fabric>\"")
  add_dependencies(test_cli transfer-fabric)
  add_test(NAME test_cli COMMAND test_cli)
endif()

# The CUDA suite needs the CUDA backend and its headers.
if(TF_ENABLE_CUDA)
  add_executable(test_cuda test_cuda.cpp)
  target_link_libraries(test_cuda PRIVATE TransferFabric::transfer_fabric)
  add_test(NAME test_cuda COMMAND test_cuda)
endif()
