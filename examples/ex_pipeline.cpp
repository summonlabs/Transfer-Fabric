#include "example_util.hpp"
#include "transfer_fabric/export.hpp"
#include "transfer_fabric/platform/cuda_detect.hpp"
#if TF_ENABLE_CUDA
#include <cuda_runtime.h>
#endif
int main() {
#if TF_ENABLE_CUDA
  if (!cuda_available()) { std::printf("no cuda; skipping staged device pipeline\n"); return 0; }
  const std::size_t sz = 1u<<18;
  std::vector<std::uint8_t> data(sz); for (size_t i=0;i<sz;++i) data[i]=(std::uint8_t)(i&0xFF);
  TempFile file("pipe.bin");
  if (!file.write(data)) { std::printf("cannot write the example file\n"); return 1; }
  void* dev=nullptr; if (cudaMalloc(&dev, sz) != cudaSuccess) return 1;
  bool ok = false;
  {
    Runtime rt({}); EndpointHandle fe, de;
    rt.register_endpoint(EndpointDescriptor::file_region(file.path(), 0, sz), fe);
    rt.register_endpoint(EndpointDescriptor::device_memory(0, dev, sz), de);
    TransferOptions o; o.source=fe; o.destination=de; o.policy.preferred_chunk_size = 64u<<10;
    o.policy.allow_staging = true; o.policy.integrity_mode = VerificationMode::crc32c;
    TransferHandle t;
    std::vector<std::uint8_t> rb(sz,0);
    ok = run_transfer_and_wait(rt, o, &t)
      && cudaMemcpy(rb.data(), dev, sz, cudaMemcpyDeviceToHost) == cudaSuccess && data == rb;
    std::printf("staged file->pinned->device pipeline: %s (route=%s)\n", ok?"OK":"FAIL", rt.inspect(t).route.description.c_str());
    rt.shutdown();
  }
  cudaFree(dev); return ok?0:1;
#else
  std::printf("built without the CUDA backend; skipping staged device pipeline\n"); return 0;
#endif
}
