#include "vertex_client.h"

#include <sys/wait.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <thread>

#include "http.h"

namespace da {

namespace {

constexpr const char *kLoginHint = "run `gcloud auth application-default login` (or set VERTEX_ACCESS_TOKEN)";
constexpr std::size_t kMaxTokenLength = 4096;
constexpr std::size_t kMaxErrorBody = 500;
constexpr int kMaxRetries = 3;

std::string trim(const std::string &s) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  const auto begin = std::find_if(s.begin(), s.end(), not_space);
  const auto end = std::find_if(s.rbegin(), s.rend(), not_space).base();
  return begin < end ? std::string(begin, end) : std::string();
}

// The token goes into an HTTP header, so anything but plain visible characters
// is refused. The offending text is NOT echoed: it might be a secret.
std::string checked_token(const std::string &raw, const std::string &source) {
  const std::string t = trim(raw);
  const bool ok = !t.empty() && t.size() <= kMaxTokenLength &&
                  std::all_of(t.begin(), t.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; });
  if (!ok) throw std::runtime_error(source + " did not give a usable access token; " + kLoginHint);
  return t;
}

bool all_of_chars(const std::string &s, bool (*allowed)(unsigned char)) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [&](unsigned char c) { return allowed(c); });
}

bool name_char(unsigned char c) { return std::isalnum(c) || c == '.' || c == '_' || c == '-'; }
bool location_char(unsigned char c) { return std::islower(c) || std::isdigit(c) || c == '-'; }

void require(bool ok, const char *what) {
  if (!ok) throw std::invalid_argument(std::string("invalid ") + what);
}

std::string hint_for(long status) {
  switch (status) {
  case 401: return " (authentication failed; " + std::string(kLoginHint) + ")";
  case 403: return " (permission denied, or the Vertex AI API is not enabled for this project)";
  case 404: return " (check the project, location and model name)";
  default: return "";
  }
}

} // namespace

// ---- tokens -----------------------------------------------------------------

std::string GcloudTokenProvider::token() {
  if (const char *env = std::getenv("VERTEX_ACCESS_TOKEN"); env && *trim(env).c_str()) {
    return checked_token(env, "VERTEX_ACCESS_TOKEN");
  }

  if (!cached_.empty() && std::chrono::steady_clock::now() < expires_) return cached_;

  // stdin and stderr are closed so gcloud can never wait for input or pollute the output.
  std::FILE *pipe = ::popen("gcloud auth application-default print-access-token </dev/null 2>/dev/null", "r");
  if (!pipe) throw std::runtime_error(std::string("could not run gcloud; ") + kLoginHint);

  std::string out;
  char buf[512];
  while (std::fgets(buf, sizeof buf, pipe) && out.size() <= kMaxTokenLength) out += buf;
  const int status = ::pclose(pipe);

  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    throw std::runtime_error(std::string("gcloud could not provide an access token; ") + kLoginHint);
  }
  cached_ = checked_token(out, "gcloud");
  expires_ = std::chrono::steady_clock::now() + std::chrono::minutes(45); // tokens live 60
  return cached_;
}

void GcloudTokenProvider::invalidate() {
  cached_.clear();
  expires_ = {};
}

// ---- client -----------------------------------------------------------------

VertexClient::VertexClient(VertexConfig cfg, AccessTokenProvider &tokens)
    : cfg_(std::move(cfg)), tokens_(tokens) {
  require(all_of_chars(cfg_.project, name_char), "project id");
  require(all_of_chars(cfg_.location, location_char), "location");
  require(all_of_chars(cfg_.model, name_char), "model name");
  require(cfg_.model != "." && cfg_.model != "..", "model name");

  std::string base = cfg_.base_url;
  if (base.empty()) {
    base = "https://" + std::string(cfg_.location == "global" ? "" : cfg_.location + "-") +
           "aiplatform.googleapis.com";
  }
  while (!base.empty() && base.back() == '/') base.pop_back();

  endpoint_ = base + "/v1/projects/" + cfg_.project + "/locations/" + cfg_.location +
              "/publishers/google/models/" + cfg_.model + ":generateContent";
}

json VertexClient::generate_content(const json &request) {
  // File names can be arbitrary bytes; replace anything that isn't UTF-8 rather than throw.
  const std::string body = request.dump(-1, ' ', false, json::error_handler_t::replace);

  bool refreshed = false;
  for (int attempt = 0;;) {
    const std::string token = tokens_.token();
    const HttpResponse r = http_post(
        endpoint_,
        {"Authorization: Bearer " + token, "Content-Type: application/json",
         // Tokens from `gcloud auth application-default login` carry no project of their own, and
         // Vertex AI refuses them without a quota/billing project. Name ours explicitly so this
         // doesn't depend on whatever project the local ADC file happens to point at.
         "x-goog-user-project: " + cfg_.project},
        body);

    if (r.status == 200) {
      try {
        return json::parse(r.body);
      } catch (const std::exception &) {
        throw std::runtime_error("Vertex AI returned HTTP 200 but the body is not valid JSON");
      }
    }

    if (r.status == 401 && !refreshed) {
      refreshed = true;
      tokens_.invalidate();
      if (tokens_.token() != token) continue; // a fresh token: try again once
      // The same token came back (e.g. VERTEX_ACCESS_TOKEN): retrying can't help.
    } else if ((r.status == 429 || r.status == 500 || r.status == 503) && attempt < kMaxRetries) {
      std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(cfg_.backoff_ms) << attempt));
      ++attempt;
      continue;
    }

    std::string detail = r.body.substr(0, kMaxErrorBody);
    if (r.body.size() > kMaxErrorBody) detail += "...";
    throw std::runtime_error("Vertex AI returned HTTP " + std::to_string(r.status) + hint_for(r.status) + ": " + detail);
  }
}

} // namespace da
