#include "example_util.hpp"
#include "transfer_fabric/transports/tcp.hpp"
#include <thread>
int main() {
  std::vector<std::uint8_t> data(1u<<14); for (size_t i=0;i<data.size();++i) data[i]=(std::uint8_t)(i*7&0xFF);
  TempFile src("remote_src.bin"), dst("remote_dst.bin");
  if (!src.write(data)) { std::printf("cannot write the example file\n"); return 1; }
  TcpChunkServer server;
  Error e = server.listen(0);   // any free port
  if (!e.ok()) { std::printf("listen: %s\n", e.message.c_str()); return 1; }
  std::thread t([&]{ server.serve_once(); });
  TcpChunkClient client;
  e = client.connect("127.0.0.1", server.port());
  if (e.ok()) e = client.transfer(src.path(), 0, data.size(), dst.path(), TransferId::generate());
  client.close();
  server.close();   // also ends a serve_once() that got no client
  t.join();
  const bool ok = e.ok() && dst.read() == data;
  std::printf("TCP framed transfer: %s%s\n", ok ? "OK" : "FAIL ", e.message.c_str());
  return ok ? 0 : 1;
}
