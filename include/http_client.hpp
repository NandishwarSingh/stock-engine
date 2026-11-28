#pragma once
// Thin blocking HTTPS client over libcurl (macOS system libcurl).
// Used by the REST feed fallback, news lane, and OpenRouter scorer —
// all off the hot path, so blocking is fine.
#include <curl/curl.h>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>

namespace se {

// Global abort switch. Flip it on shutdown and every in-flight HTTP call returns
// within ~1s (curl invokes the progress callback several times a second),
// instead of blocking its full timeout inside a joined thread.
inline std::atomic<bool>& http_abort_flag() {
    static std::atomic<bool> f{false};
    return f;
}

struct HttpResponse {
    long        status = 0;
    std::string body;
    bool ok() const { return status >= 200 && status < 300; }
};

class HttpClient {
public:
    HttpClient() {
        static std::once_flag once;
        std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    }

    // Point at a file path to persist cookies across calls (needed for sites
    // like NSE that hand out a session cookie on the homepage, then require it
    // on the API). Empty = no cookie engine.
    void use_cookie_jar(std::string path) { cookie_jar_ = std::move(path); }

    HttpResponse get(const std::string& url,
                     const std::vector<std::string>& headers = {},
                     long timeout_s = 20) {
        return run(url, nullptr, headers, timeout_s);
    }

    HttpResponse post(const std::string& url, const std::string& body,
                      const std::vector<std::string>& headers = {},
                      long timeout_s = 60) {
        return run(url, &body, headers, timeout_s);
    }

private:
    static size_t write_cb(char* p, size_t sz, size_t nm, void* ud) {
        static_cast<std::string*>(ud)->append(p, sz * nm);
        return sz * nm;
    }

    // Returning non-zero aborts the transfer (CURLE_ABORTED_BY_CALLBACK).
    static int xfer_cb(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return http_abort_flag().load() ? 1 : 0;
    }

    std::string cookie_jar_;

    HttpResponse run(const std::string& url, const std::string* post_body,
                     const std::vector<std::string>& headers, long timeout_s) {
        HttpResponse r;
        CURL* c = curl_easy_init();
        if (!c) return r;

        curl_slist* hs = nullptr;
        for (const auto& h : headers) hs = curl_slist_append(hs, h.c_str());

        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_s);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "stock-engine/0.1");
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");   // allow gzip
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer_cb);
        if (!cookie_jar_.empty()) {
            curl_easy_setopt(c, CURLOPT_COOKIEFILE, cookie_jar_.c_str()); // read
            curl_easy_setopt(c, CURLOPT_COOKIEJAR,  cookie_jar_.c_str()); // write
        }
        if (hs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hs);
        if (post_body) {
            curl_easy_setopt(c, CURLOPT_POSTFIELDS, post_body->c_str());
            curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)post_body->size());
        }

        if (curl_easy_perform(c) == CURLE_OK)
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);

        if (hs) curl_slist_free_all(hs);
        curl_easy_cleanup(c);
        return r;
    }
};

} // namespace se
