#include <algorithm>
#include <cstdio>
#include <native/native.hpp>

using namespace native;
using namespace native::http;

// Latency of one request at a time, with a new connection for each request and with a reused one.
// usage: (executable) [CA_FILE [HOST]]
// The sample webserver must run with the same certificate.

struct Version {
  const char *name;
  const char *schema;
  int port;
  HttpVersion version;
};

double percentile(const std::vector<double> &sorted, const double value) {
  return sorted[static_cast<size_t>(sorted.size() * value)];
}

Future<void> benchmark(std::shared_ptr<Loop> loop, std::string caFile, std::string host) {
  const int Warmup = 100;
  const int Count = 1000;
  std::vector<Version> versions = {{"HTTP/1.1", "http", 8080, HttpVersion::Http1}, {"HTTP/2", "http", 8080, HttpVersion::Http2}};
  if (!caFile.empty()) {
    versions.push_back({"HTTP/1.1 TLS", "https", 8443, HttpVersion::Http1});
    versions.push_back({"HTTP/2 TLS", "https", 8443, HttpVersion::Http2});
    versions.push_back({"HTTP/3", "https", 8443, HttpVersion::Http3});
  }

  std::printf("%-14s %12s %12s %12s %12s  (microseconds)\n", "", "new p50", "new p99", "reused p50", "reused p99");
  for (const Version &version : versions) {
    const std::string url = std::string(version.schema) + "://" + host + ":" + std::to_string(version.port) + "/plain";
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    std::vector<double> times[2];
    for (int i = 0; i < Warmup + Count; ++i) {
      // Alternate them, so both are affected in the same way by the other programs
      for (const bool reuse : {false, true}) {
        const uint64_t start = uv_hrtime();
        std::shared_ptr<ClientRequest> request = ClientRequest::Create(loop, "GET", url);
        request->setHttpVersion(version.version);
        request->setCaFile(caFile);
        if (reuse) {
          request->setAgent(agent);
        }
        std::shared_ptr<ClientResponse> response = co_await request->end();
        if (response->getStatusCode() != 200) {
          throw FutureError("Unexpected status");
        }
        if (i >= Warmup) {
          times[reuse].push_back((uv_hrtime() - start) / 1000.0);
        }
      }
    }
    agent->close();
    for (std::vector<double> &values : times) {
      std::sort(values.begin(), values.end());
    }
    std::printf("%-14s %12.0f %12.0f %12.0f %12.0f\n", version.name, percentile(times[0], 0.5), percentile(times[0], 0.99),
                percentile(times[1], 0.5), percentile(times[1], 0.99));
  }
}

int main(int argc, char **argv) {
  std::shared_ptr<Loop> loop = Loop::Create();
  int result = 0;
  benchmark(loop, argc > 1 ? argv[1] : "", argc > 2 ? argv[2] : "127.0.0.1").error([&result](const FutureError &e) {
    std::fprintf(stderr, "error: %s\n", e.message().c_str());
    result = 1;
  });
  loop->run();
  return result;
}
