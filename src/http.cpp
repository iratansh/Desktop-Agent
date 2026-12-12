#include "http.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <stdexcept>

namespace da {

namespace {

// A runaway or hostile server must not be able to fill memory.
constexpr std::size_t kMaxResponseBytes = 64u << 20;

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}

bool starts_with(const std::string &s, const std::string &prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

// The bearer token travels in a header, so only TLS is acceptable. The one
// exception is plain http to this machine itself, which keeps tests offline.
void check_url(const std::string &url) {
  const std::string l = lower(url);
  if (starts_with(l, "https://")) return;

  if (starts_with(l, "http://")) {
    const std::string rest = l.substr(7);
    const std::string authority = rest.substr(0, rest.find_first_of("/?#"));
    if (authority.find('@') == std::string::npos) { // "127.0.0.1@evil.com" is evil.com
      const std::string host = authority.rfind('[', 0) == 0
                                   ? authority.substr(0, authority.find(']') + 1)
                                   : authority.substr(0, authority.find(':'));
      if (host == "127.0.0.1" || host == "localhost" || host == "[::1]") return;
    }
    throw std::runtime_error("refusing plain http to a non-local host; use https");
  }
  throw std::runtime_error("only https URLs are allowed");
}

struct Sink {
  std::string *body;
  bool overflow = false;
};

std::size_t on_body(char *data, std::size_t size, std::size_t count, void *user) {
  auto *sink = static_cast<Sink *>(user);
  const std::size_t len = size * count;
  if (sink->body->size() + len > kMaxResponseBytes) {
    sink->overflow = true;
    return 0; // anything other than `len` aborts the transfer
  }
  sink->body->append(data, len);
  return len;
}

struct EasyDeleter {
  void operator()(CURL *c) const { curl_easy_cleanup(c); }
};
struct ListDeleter {
  void operator()(curl_slist *l) const { curl_slist_free_all(l); }
};

} // namespace

HttpResponse http_post(const std::string &url, const std::vector<std::string> &headers,
                       const std::string &body, long timeout_seconds) {
  check_url(url);

  curl_slist *raw = nullptr;
  std::unique_ptr<curl_slist, ListDeleter> list;
  auto add_header = [&](const std::string &h) {
    curl_slist *next = curl_slist_append(raw, h.c_str());
    if (!next) {
      curl_slist_free_all(raw);
      throw std::runtime_error("out of memory building the request");
    }
    raw = next;
  };
  for (const std::string &h : headers) {
    // A newline would let a value smuggle in extra headers.
    if (h.empty() || h.find_first_of("\r\n") != std::string::npos) {
      curl_slist_free_all(raw);
      throw std::runtime_error("invalid header");
    }
    add_header(h);
  }
  add_header("Expect:"); // curl otherwise stalls large POSTs waiting for "100 Continue"
  list.reset(raw);

  std::unique_ptr<CURL, EasyDeleter> easy(curl_easy_init());
  if (!easy) throw std::runtime_error("could not initialise libcurl");

  const long timeout = std::max(1L, timeout_seconds);
  HttpResponse out;
  Sink sink{&out.body};
  char errbuf[CURL_ERROR_SIZE] = {0};

  CURL *c = easy.get();
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_POST, 1L);
  curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.data());
  curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, list.get());
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
  curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, std::min(15L, timeout));
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L); // never forward the token to another host
  curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
  curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, ""); // let curl decompress gzip
  curl_easy_setopt(c, CURLOPT_USERAGENT, "desktop-agent");

  const CURLcode rc = curl_easy_perform(c);
  if (sink.overflow) throw std::runtime_error("the response was too large");
  if (rc != CURLE_OK) {
    // curl's messages never include request headers, so the token can't leak here.
    throw std::runtime_error(std::string("HTTP request failed: ") +
                             (errbuf[0] ? errbuf : curl_easy_strerror(rc)));
  }

  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out.status);
  return out;
}

} // namespace da
