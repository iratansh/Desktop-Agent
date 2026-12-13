#pragma once

#include <chrono>
#include <nlohmann/json.hpp>
#include <string>

namespace da {

using json = nlohmann::json;

class AccessTokenProvider {
 public:
  virtual ~AccessTokenProvider() = default;
  virtual std::string token() = 0;  // OAuth2 bearer token
  virtual void invalidate() = 0;    // force a refresh on the next token()
};

// Uses $VERTEX_ACCESS_TOKEN if set. Otherwise runs (via popen)
//   gcloud auth application-default print-access-token
// and caches the result for ~45 minutes (tokens live 60).
// On failure, throw with a hint to run `gcloud auth application-default login`.
class GcloudTokenProvider : public AccessTokenProvider {
 public:
  std::string token() override;
  void invalidate() override;

 private:
  std::string cached_;
  std::chrono::steady_clock::time_point expires_{};
};

struct VertexConfig {
  std::string project;              // GCP project id
  std::string location = "global";  // or a region like "us-central1"
  std::string model = "gemini-3.8-flash";

  // Test hooks; leave at their defaults in real use.
  std::string base_url;  // e.g. "http://127.0.0.1:8080"; empty = https://{host}
  int backoff_ms = 1000; // first retry delay; doubles each time (1s, 2s, 4s)
};

// Project, location and model go straight into the URL. The VertexClient
// constructor throws std::invalid_argument unless:
//   project  [A-Za-z0-9._-]+      location  [a-z0-9-]+      model  [A-Za-z0-9._-]+
// so none of them can add path segments, query strings or change the host.

// POST https://{host}/v1/projects/{project}/locations/{location}/publishers/google/models/{model}:generateContent
//   host = "aiplatform.googleapis.com"                 if location == "global"
//          "{location}-aiplatform.googleapis.com"      otherwise
// Headers: "Authorization: Bearer <token>", "Content-Type: application/json"
class VertexClient {
 public:
  VertexClient(VertexConfig cfg, AccessTokenProvider& tokens);

  // Sends a generateContent request and returns the parsed JSON response.
  // Retry policy: on 401, invalidate the token and retry once. On 429/500/503,
  // back off (1s, 2s, 4s). Anything else non-200 throws std::runtime_error
  // with the status and (truncated) body.
  json generate_content(const json& request);

  const std::string& endpoint() const { return endpoint_; }

 private:
  VertexConfig cfg_;
  AccessTokenProvider& tokens_;
  std::string endpoint_;
};

}  // namespace da
