#pragma once

#include <string>
#include <vector>

namespace da {

struct HttpResponse {
  long status = 0;
  std::string body;
};

// Thin libcurl wrapper: one easy handle per call.
// Call curl_global_init(CURL_GLOBAL_DEFAULT) once in main() before using it.
// Throws std::runtime_error on transport errors (DNS, TLS, timeout). An HTTP
// error status is NOT an exception; check `status`.
HttpResponse http_post(const std::string& url,
                       const std::vector<std::string>& headers,  // "Name: value"
                       const std::string& body,
                       long timeout_seconds = 120);

}  // namespace da
