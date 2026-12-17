#ifndef __NATIVE_NET_DNS_HPP__
#define __NATIVE_NET_DNS_HPP__

#include "../async.hpp"

#include <string>
#include <vector>

namespace native {
namespace net {

struct Address {
  std::string ip;
  int version; // 4 or 6
};

/** Resolve a host name. At least one address is returned, otherwise the Future is rejected.
 */
Future<std::vector<Address>> resolve(std::shared_ptr<Loop> iLoop, const std::string &iHost);

} /* namespace net */
} /* namespace native */

#endif /* __NATIVE_NET_DNS_HPP__ */
