set(TF_EXAMPLES
    ex_host_to_host
    ex_planner
    ex_file_host
    ex_integrity
    ex_batch
    ex_cancel
    ex_pipeline
    ex_shared_memory
    ex_remote
    ex_multiprocess)
# The CUDA example needs the CUDA backend and its headers.
if(TF_ENABLE_CUDA)
  list(APPEND TF_EXAMPLES ex_cuda)
endif()
foreach(e ${TF_EXAMPLES})
  add_executable(${e} ${e}.cpp)
  target_link_libraries(${e} PRIVATE TransferFabric::transfer_fabric)
endforeach()
