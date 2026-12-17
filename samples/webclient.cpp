#include <iostream>
#include <native/native.hpp>

using namespace native;

// usage: (executable) URL [auto|h1|h2|h3] [CA_FILE]

Future<void> fetch(std::shared_ptr<Loop> loop, std::string url, std::string version, std::string caFile) {
  try {
    std::shared_ptr<http::ClientRequest> request = http::ClientRequest::Create(loop, "GET", url);
    request->setHttpVersion(version == "h1"   ? http::HttpVersion::Http1
                            : version == "h2" ? http::HttpVersion::Http2
                            : version == "h3" ? http::HttpVersion::Http3
                                              : http::HttpVersion::Auto);
    request->setCaFile(caFile);
    std::shared_ptr<http::ClientResponse> response = co_await request->end();

    std::cerr << response->getHttpVersionString() << " " << response->getStatusCode() << "\n";
    for (const auto &header : response->getHeaders()) {
      std::cerr << header.first << ": " << header.second << "\n";
    }
    std::cout << response->getBody();
  } catch (const FutureError &e) {
    std::cerr << "error: " << e.message() << "\n";
  } catch (const Exception &e) {
    std::cerr << "error: " << e.message() << "\n";
  }
}

int main(int argc, char **argv) {
  if (argc < 2) {
    std::cerr << "usage: " << argv[0] << " URL [auto|h1|h2|h3] [CA_FILE]\n";
    return 1;
  }
  std::shared_ptr<Loop> loop = Loop::Create();
  fetch(loop, argv[1], argc > 2 ? argv[2] : "auto", argc > 3 ? argv[3] : "");
  run();
  return 0;
}
