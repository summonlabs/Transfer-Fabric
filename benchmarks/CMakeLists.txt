add_executable(transfer-fabric-bench bench.cpp)
target_link_libraries(transfer-fabric-bench PRIVATE TransferFabric::transfer_fabric)
