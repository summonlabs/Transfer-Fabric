#include "example_util.hpp"
#include <cuda_runtime.h>
#include "transfer_fabric/platform/cuda_detect.hpp"
int main() {
  if (!cuda_available()) { std::printf("no cuda device; skipping\n"); return 0; }
  const std::size_t n = 1u<<20; std::vector<std::uint8_t> h(n), rb(n,0);
  for (size_t i=0;i<n;++i) h[i]=(std::uint8_t)(i&0xFF);
  void* dev=nullptr; if (cudaMalloc(&dev, n)!=cudaSuccess) return 1;
  bool up = false, down = false;
  {
    Runtime rt({}); EndpointHandle he, de, he2;
    rt.register_endpoint(EndpointDescriptor::host_memory(h.data(), n), he);
    rt.register_endpoint(EndpointDescriptor::device_memory(0, dev, n), de);
    TransferOptions o; o.source=he; o.destination=de;
    up = run_transfer_and_wait(rt, o)
      && cudaMemcpy(rb.data(), dev, n, cudaMemcpyDeviceToHost) == cudaSuccess && h == rb;
    std::printf("pageable H2D %s\n", up ? "OK" : "MISMATCH");
    std::vector<std::uint8_t> back(n, 0);
    rt.register_endpoint(EndpointDescriptor::host_memory(back.data(), n), he2);
    TransferOptions d2h; d2h.source=de; d2h.destination=he2;
    down = run_transfer_and_wait(rt, d2h) && h == back;
    std::printf("D2H %s\n", down ? "OK" : "MISMATCH");
    rt.shutdown();
  }
  cudaFree(dev); return up && down ? 0 : 1;
}
