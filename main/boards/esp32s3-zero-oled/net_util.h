#ifndef ZERO_NET_UTIL_H
#define ZERO_NET_UTIL_H

#include <string>
#include <utility>
#include <vector>

namespace zero {

// GET a URL and return the body. Returns false (and fills error) on failure.
bool HttpGetText(const std::string& url, std::string& body, std::string& error);

// Same, with extra request headers. status (optional) receives the final HTTP code.
bool HttpGetText(const std::string& url, std::string& body, std::string& error,
                 const std::vector<std::pair<std::string, std::string>>& headers, int* status);

// POST an application/x-www-form-urlencoded body. referer may be empty.
bool HttpPostForm(const std::string& url, const std::string& form, const std::string& referer,
                  std::string& body, std::string& error);

// Shorten to at most max_bytes without cutting a UTF-8 character in half (half a character makes
// the JSON sent to the server invalid).
void ClipUtf8(std::string& text, size_t max_bytes);

std::string UrlEncode(const std::string& value);

}  // namespace zero

#endif  // ZERO_NET_UTIL_H
