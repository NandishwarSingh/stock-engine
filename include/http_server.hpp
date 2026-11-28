#pragma once
// Tiny POSIX-socket HTTP server for the local GUI. Localhost-only by design
// (binds 127.0.0.1). One request per connection, two routes:
//   GET /            -> embedded dashboard HTML
//   GET /state.json  -> StateStore snapshot
#include "state_store.hpp"
#include "dashboard_html.hpp"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <thread>
#include <atomic>
#include <string>
#include <cstring>

namespace se {

class HttpServer {
public:
    HttpServer(StateStore& state, uint16_t port = 8080)
        : state_(state), port_(port) {}

    bool start() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        int yes = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(port_);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);      // localhost only
        if (bind(fd_, (sockaddr*)&addr, sizeof addr) < 0) { ::close(fd_); return false; }
        if (listen(fd_, 16) < 0)                          { ::close(fd_); return false; }
        // Accept timeout so the loop can notice stop().
        timeval tv{1, 0};
        setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        running_.store(true);
        th_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        running_.store(false);
        // accept() does not honor SO_RCVTIMEO on macOS/BSD, so it can block
        // indefinitely with no incoming connection. Poke it with a throwaway
        // localhost connection so it returns and the loop sees running_==false.
        wake_accept();
        if (th_.joinable()) th_.join();
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }

    uint16_t port() const { return port_; }

private:
    void wake_accept() {
        int s = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(port_);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        ::connect(s, (sockaddr*)&addr, sizeof addr);   // best-effort; unblocks accept()
        ::close(s);
    }

    void loop() {
        while (running_.load()) {
            const int c = accept(fd_, nullptr, nullptr);
            if (c < 0) continue;                     // timeout or transient error
            timeval tv{2, 0};
            setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            handle(c);
            ::close(c);
        }
    }

    void handle(int c) {
        char buf[2048];
        const ssize_t n = recv(c, buf, sizeof buf - 1, 0);
        if (n <= 0) return;
        buf[n] = '\0';
        const std::string req(buf);
        const bool want_state = req.rfind("GET /state.json", 0) == 0;
        const bool want_root  = req.rfind("GET / ", 0) == 0 ||
                                req.rfind("GET / HTTP", 0) == 0;
        if (want_state) {
            respond(c, "200 OK", "application/json", state_.to_json());
        } else if (want_root) {
            respond(c, "200 OK", "text/html; charset=utf-8", DASHBOARD_HTML);
        } else {
            respond(c, "404 Not Found", "text/plain", "not found\n");
        }
    }

    static void respond(int c, const char* status, const char* type,
                        const std::string& body) {
        std::string h = "HTTP/1.1 " + std::string(status) +
                        "\r\nContent-Type: " + type +
                        "\r\nContent-Length: " + std::to_string(body.size()) +
                        "\r\nConnection: close\r\n\r\n";
        send(c, h.data(), h.size(), 0);
        send(c, body.data(), body.size(), 0);
    }

    StateStore&       state_;
    uint16_t          port_;
    int               fd_ = -1;
    std::thread       th_;
    std::atomic<bool> running_{false};
};

} // namespace se
