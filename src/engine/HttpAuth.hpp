// What the plugins that authenticate share: HttpAuth.cpp, HttpOAuth.cpp

#ifndef __NATIVE_SRC_ENGINE_HTTPAUTH_HPP__
#define __NATIVE_SRC_ENGINE_HTTPAUTH_HPP__

#include "native/http/ServerConnection.hpp"

#include <string>
#include <string_view>

namespace native::engine::auth {

/// The credentials of an Authorization header of the scheme ("Basic", "Bearer"), empty if it has another scheme
std::string_view credentialsOf(std::string_view authorization, std::string_view scheme);
/// Sends 401 with the challenge in WWW-Authenticate
void unauthorized(http::ServerConnection &connection, const std::string &challenge);
/// "text" with '"' and '\' escaped, for a parameter of a challenge
std::string quotedText(std::string_view text);

} // namespace native::engine::auth

#endif /* __NATIVE_SRC_ENGINE_HTTPAUTH_HPP__ */
