#ifndef __NATIVE_TEXT_HPP__
#define __NATIVE_TEXT_HPP__

#include "base.hpp"
#include <functional>

namespace native {
namespace text {
struct ci_less {
  // case-independent (ci) compare_less binary function
  struct nocase_compare {
    // Only ASCII, doesn't depend on locale
    static unsigned char lower(const unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

    bool operator()(const unsigned char &c1, const unsigned char &c2) const { return lower(c1) < lower(c2); }
  };

  bool operator()(const std::string &s1, const std::string &s2) const {
    return std::lexicographical_compare(s1.begin(), s1.end(), // source range
                                        s2.begin(), s2.end(), // dest range
                                        nocase_compare());    // comparison
  }
};
}
}

#endif /* __NATIVE_TEXT_HPP__ */
