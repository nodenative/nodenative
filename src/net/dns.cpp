#include "native/net/dns.hpp"
#include "native/async.ipp"
#include "native/async/RequestPromise.hpp"
#include "native/net/net_utils.hpp"

namespace native {
namespace net {

Future<std::vector<Address>> resolve(std::shared_ptr<Loop> iLoop, const std::string &iHost) {
  // An IP address doesn't need the thread pool
  unsigned char ip[16];
  for (const int version : {4, 6}) {
    if (uv_inet_pton(version == 4 ? AF_INET : AF_INET6, iHost.c_str(), ip) == 0) {
      return Promise<std::vector<Address>>::Resolve(iLoop, std::vector<Address>{{iHost, version}});
    }
  }

  typedef RequestPromise<std::vector<Address>, uv_getaddrinfo_t> Request;
  std::unique_ptr<Request> request = Request::Create(iLoop);
  Future<std::vector<Address>> future = request->_promise.getFuture();

  addrinfo hints = {};
  hints.ai_socktype = SOCK_STREAM;
  const int result = uv_getaddrinfo(iLoop->get(), &request->_req,
                                    [](uv_getaddrinfo_t *req, int status, addrinfo *list) {
                                      std::unique_ptr<Request> request(static_cast<Request *>(req->data));
                                      std::vector<Address> addresses;
                                      for (addrinfo *it = list; it != nullptr; it = it->ai_next) {
                                        Address address;
                                        int port;
                                        if (it->ai_family == AF_INET &&
                                            from_ip4_addr(reinterpret_cast<ip4_addr *>(it->ai_addr), address.ip, port)) {
                                          address.version = 4;
                                          addresses.push_back(address);
                                        } else if (it->ai_family == AF_INET6 &&
                                                   from_ip6_addr(reinterpret_cast<ip6_addr *>(it->ai_addr), address.ip,
                                                                 port)) {
                                          address.version = 6;
                                          addresses.push_back(address);
                                        }
                                      }
                                      uv_freeaddrinfo(list);
                                      if (status == 0 && addresses.empty()) {
                                        status = UV_EAI_NONAME;
                                      }
                                      if (status != 0) {
                                        request->_promise.reject(FutureError(status, "Cannot resolve the host name"));
                                      } else {
                                        request->_promise.resolve(addresses);
                                      }
                                    },
                                    iHost.c_str(), nullptr, &hints);
  if (result != 0) {
    request->_promise.reject(FutureError(result, "Cannot resolve the host name"));
  } else {
    request.release();
  }
  return future;
}

} /* namespace net */
} /* namespace native */
