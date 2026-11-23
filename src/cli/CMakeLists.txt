add_executable(transfer-fabric main.cpp)
target_link_libraries(transfer-fabric PRIVATE TransferFabric::transfer_fabric)
set_target_properties(transfer-fabric PROPERTIES OUTPUT_NAME "transfer-fabric")
install(TARGETS transfer-fabric RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
