#include "example_util.hpp"
int main() {
  const std::size_t sz = 1u<<16; std::vector<std::uint8_t> data(sz);
  for (size_t i=0;i<sz;++i) data[i]=(std::uint8_t)(i*3&0xFF);
  TempFile in("in.bin"), out("out.bin");
  // A destination file has to exist as well: the runtime does not create it.
  if (!in.write(data) || !out.write(std::vector<std::uint8_t>(sz, 0))) { std::printf("cannot write the example files\n"); return 1; }
  Runtime rt({}); std::vector<std::uint8_t> buf(sz,0);
  EndpointHandle fe, he;
  if (!rt.register_endpoint(EndpointDescriptor::file_region(in.path(), 0, sz), fe).ok()) return 1;
  if (!rt.register_endpoint(EndpointDescriptor::host_memory(buf.data(), sz), he).ok()) return 1;
  TransferOptions o; o.source=fe; o.destination=he;
  const bool read_ok = run_transfer_and_wait(rt, o) && data == buf;
  std::printf("file->host %s\n", read_ok ? "OK" : "FAIL");
  // host->file, and back again once the first transfer has completed
  std::vector<std::uint8_t> src(sz), back(sz,0);
  for (size_t i=0;i<sz;++i) src[i]=(std::uint8_t)(i&0xFF);
  EndpointHandle he3, fe3, he4;
  if (!rt.register_endpoint(EndpointDescriptor::host_memory(src.data(), sz), he3).ok()) return 1;
  if (!rt.register_endpoint(EndpointDescriptor::file_region(out.path(), 0, sz), fe3).ok()) return 1;
  if (!rt.register_endpoint(EndpointDescriptor::host_memory(back.data(), sz), he4).ok()) return 1;
  TransferOptions w; w.source=he3; w.destination=fe3;
  Error e; TransferHandle t3 = rt.submit(w, e);
  TransferOptions rr; rr.source=fe3; rr.destination=he4; rr.dependencies.push_back(t3.id);
  const bool round_ok = e.ok() && run_transfer_and_wait(rt, rr) && src == back;
  std::printf("host->file->host %s\n", round_ok ? "OK" : "FAIL");
  rt.shutdown(); return read_ok && round_ok ? 0 : 1;
}
