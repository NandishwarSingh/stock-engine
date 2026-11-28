#pragma once
// Minimal RFC 6455 WebSocket client over POSIX TCP + OpenSSL TLS.
// Hand-rolled because Apple's libcurl build ships with the ws protocol
// disabled. This is the latency-critical ingress, so it talks straight to
// the socket: connect -> TLS -> HTTP Upgrade -> masked frames.
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <atomic>

namespace se {

class WsClient {
public:
    using TextHandler = std::function<void(const std::string&)>;

    ~WsClient() { close(); }

    // Connect + TLS + upgrade. Returns false (with reason in last_error) on failure.
    bool connect(const std::string& host, const std::string& path,
                 const std::vector<std::string>& extra_headers) {
        // --- TCP ---
        addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), "443", &hints, &res) != 0)
            return fail("DNS resolution failed for " + host);
        for (addrinfo* p = res; p; p = p->ai_next) {
            fd_ = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (fd_ < 0) continue;
            if (::connect(fd_, p->ai_addr, p->ai_addrlen) == 0) break;
            ::close(fd_); fd_ = -1;
        }
        freeaddrinfo(res);
        if (fd_ < 0) return fail("TCP connect failed to " + host + ":443");

        // 1s receive timeout so the read loop can poll a stop flag.
        timeval tv{1, 0};
        setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

        // --- TLS ---
        ctx_ = SSL_CTX_new(TLS_client_method());
        if (!ctx_) return fail("SSL_CTX_new failed");
        SSL_CTX_set_default_verify_paths(ctx_);
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);
        ssl_ = SSL_new(ctx_);
        SSL_set_fd(ssl_, fd_);
        SSL_set_tlsext_host_name(ssl_, host.c_str());   // SNI
        SSL_set1_host(ssl_, host.c_str());              // hostname verification
        if (SSL_connect(ssl_) != 1)
            return fail("TLS handshake failed: " +
                        std::string(ERR_reason_error_string(ERR_get_error())
                                        ?: "unknown"));

        // --- HTTP Upgrade ---
        unsigned char rnd[16];
        RAND_bytes(rnd, sizeof rnd);
        const std::string key = b64(rnd, sizeof rnd);
        std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host +
                          "\r\nUpgrade: websocket\r\nConnection: Upgrade"
                          "\r\nSec-WebSocket-Key: " + key +
                          "\r\nSec-WebSocket-Version: 13\r\n";
        for (const auto& h : extra_headers) req += h + "\r\n";
        req += "\r\n";
        if (!write_all(req.data(), req.size())) return fail("upgrade send failed");

        std::string resp;
        while (resp.find("\r\n\r\n") == std::string::npos) {
            char buf[1024];
            const int n = SSL_read(ssl_, buf, sizeof buf);
            if (n <= 0) return fail("upgrade response read failed");
            resp.append(buf, n);
            if (resp.size() > 65536) return fail("oversized upgrade response");
        }
        if (resp.find(" 101") == std::string::npos)
            return fail("server refused upgrade: " + resp.substr(0, resp.find("\r\n")));
        open_.store(true);
        return true;
    }

    // Client frames must be masked (RFC 6455 §5.3).
    bool send_text(const std::string& payload) { return send_frame(0x1, payload); }

    // Blocking read loop; returns when stop() is called or the peer closes.
    // Calls on_text for every complete text message; answers pings itself.
    void run(const TextHandler& on_text, const std::atomic<bool>& keep_running) {
        std::string message;   // continuation reassembly
        while (keep_running.load() && open_.load()) {
            uint8_t hdr[2];
            if (!read_exact(hdr, 2, keep_running)) break;
            const bool     fin    = hdr[0] & 0x80;
            const uint8_t  opcode = hdr[0] & 0x0F;
            uint64_t       len    = hdr[1] & 0x7F;
            if (len == 126) {
                uint8_t ext[2];
                if (!read_exact(ext, 2, keep_running)) break;
                len = (uint64_t(ext[0]) << 8) | ext[1];
            } else if (len == 127) {
                uint8_t ext[8];
                if (!read_exact(ext, 8, keep_running)) break;
                len = 0;
                for (int i = 0; i < 8; ++i) len = (len << 8) | ext[i];
            }
            if (len > (16u << 20)) break;   // sanity cap: 16 MB

            std::string payload(len, '\0');
            if (len && !read_exact(payload.data(), len, keep_running)) break;

            switch (opcode) {
                case 0x1: case 0x0:            // text / continuation
                    message += payload;
                    if (fin) { on_text(message); message.clear(); }
                    break;
                case 0x9: send_frame(0xA, payload); break;   // ping -> pong
                case 0xA: break;                              // pong
                case 0x8: send_frame(0x8, ""); open_.store(false); return;
                default:  break;                              // binary etc: ignore
            }
        }
    }

    void stop()  { open_.store(false); }
    void close() {
        open_.store(false);
        if (ssl_) { SSL_shutdown(ssl_); SSL_free(ssl_); ssl_ = nullptr; }
        if (ctx_) { SSL_CTX_free(ctx_); ctx_ = nullptr; }
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }

    const std::string& last_error() const { return err_; }

private:
    bool fail(const std::string& why) { err_ = why; close(); return false; }

    bool write_all(const void* data, size_t n) {
        const char* p = static_cast<const char*>(data);
        while (n > 0) {
            const int w = SSL_write(ssl_, p, (int)n);
            if (w <= 0) return false;
            p += w; n -= (size_t)w;
        }
        return true;
    }

    // Reads exactly n bytes, tolerating the 1s socket timeout for stop polling.
    bool read_exact(void* out, size_t n, const std::atomic<bool>& keep_running) {
        char* p = static_cast<char*>(out);
        while (n > 0) {
            const int r = SSL_read(ssl_, p, (int)n);
            if (r > 0) { p += r; n -= (size_t)r; continue; }
            const int e = SSL_get_error(ssl_, r);
            const bool timeout = (e == SSL_ERROR_WANT_READ) ||
                                 (e == SSL_ERROR_SYSCALL &&
                                  (errno == EAGAIN || errno == EWOULDBLOCK));
            if (timeout && keep_running.load() && open_.load()) continue;
            return false;
        }
        return true;
    }

    bool send_frame(uint8_t opcode, const std::string& payload) {
        std::vector<uint8_t> f;
        f.push_back(0x80 | opcode);   // FIN + opcode
        const size_t n = payload.size();
        if (n < 126)          f.push_back(0x80 | (uint8_t)n);
        else if (n < 65536) { f.push_back(0x80 | 126);
                              f.push_back((n >> 8) & 0xFF); f.push_back(n & 0xFF); }
        else {                f.push_back(0x80 | 127);
                              for (int i = 7; i >= 0; --i)
                                  f.push_back((uint8_t)((uint64_t)n >> (8 * i))); }
        uint8_t mask[4];
        RAND_bytes(mask, 4);
        f.insert(f.end(), mask, mask + 4);
        const size_t off = f.size();
        f.resize(off + n);
        for (size_t i = 0; i < n; ++i)
            f[off + i] = (uint8_t)payload[i] ^ mask[i & 3];
        return write_all(f.data(), f.size());
    }

    static std::string b64(const unsigned char* in, size_t n) {
        static const char* T =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        for (size_t i = 0; i < n; i += 3) {
            uint32_t v = (uint32_t)in[i] << 16;
            if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
            if (i + 2 < n) v |= in[i + 2];
            out += T[(v >> 18) & 63];
            out += T[(v >> 12) & 63];
            out += (i + 1 < n) ? T[(v >> 6) & 63] : '=';
            out += (i + 2 < n) ? T[v & 63] : '=';
        }
        return out;
    }

    int               fd_  = -1;
    SSL_CTX*          ctx_ = nullptr;
    SSL*              ssl_ = nullptr;
    std::atomic<bool> open_{false};
    std::string       err_;
};

} // namespace se
