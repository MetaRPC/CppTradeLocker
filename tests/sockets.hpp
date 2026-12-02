#pragma once
// Two very small servers on 127.0.0.1 for the tests: one speaks just enough HTTP/2 to lose a gRPC answer in every possible way,
// the other speaks HTTP/1.1.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace sockets {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket NONE = INVALID_SOCKET;
inline void start() {
    static const int ready = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    if (ready != 0) throw std::runtime_error("no sockets");
}
inline void shut(Socket s) { ::shutdown(s, SD_BOTH); }
inline void drop(Socket s) { ::closesocket(s); }
#else
using Socket = int;
constexpr Socket NONE = -1;
inline void start() {}
inline void shut(Socket s) { ::shutdown(s, SHUT_RDWR); }
inline void drop(Socket s) { ::close(s); }
#endif

#ifdef MSG_NOSIGNAL
constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#else
constexpr int SEND_FLAGS = 0;
#endif

inline bool sendAll(Socket s, const std::string& bytes) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const auto n = ::send(s, bytes.data() + sent, static_cast<int>(bytes.size() - sent), SEND_FLAGS);
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

inline bool readExactly(Socket s, std::size_t count, std::string& out) {
    out.assign(count, '\0');
    std::size_t have = 0;
    while (have < count) {
        const auto n = ::recv(s, &out[have], static_cast<int>(count - have), 0);
        if (n <= 0) return false;
        have += static_cast<std::size_t>(n);
    }
    return true;
}

/// Listens on 127.0.0.1 and serves every connection on its own thread.
class Server {
public:
    explicit Server(std::function<void(Socket)> serve) : serve_(std::move(serve)) {
        start();
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        if (listener_ == NONE || ::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener_, 16) != 0 ||
            ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
            throw std::runtime_error("no test server");
        }
        port_ = ntohs(address.sin_port);
        acceptor_ = std::thread([this] { accept(); });
    }
    ~Server() {
        stopping_ = true;
        shut(listener_);
        drop(listener_);
        acceptor_.join();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const Socket s : open_) shut(s);
        }
        for (auto& thread : threads_) thread.join();
    }
    int port() const { return port_; }

private:
    void accept() {
        for (;;) {
            const Socket s = ::accept(listener_, nullptr, nullptr);
            if (s == NONE) return;
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) {
                drop(s);
                return;
            }
            open_.push_back(s);
            threads_.emplace_back([this, s] {
                serve_(s);
                std::lock_guard<std::mutex> done(mutex_);
                open_.remove(s);
                drop(s);
            });
        }
    }

    std::function<void(Socket)> serve_;
    Socket listener_ = NONE;
    int port_ = 0;
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::list<Socket> open_;
    std::list<std::thread> threads_;
    std::thread acceptor_;
};

/// Answers every HTTP/1.1 request with the text `answer` returns.
class HttpServer {
public:
    explicit HttpServer(std::function<std::string(const std::string&)> answer)
        : server_([answer = std::move(answer)](Socket s) {
              std::string request;
              char buffer[4096];
              for (;;) {
                  const auto n = ::recv(s, buffer, sizeof(buffer), 0);
                  if (n <= 0) return;
                  request.append(buffer, static_cast<std::size_t>(n));
                  const std::size_t end = request.find("\r\n\r\n");
                  if (end == std::string::npos) continue;
                  std::size_t body = 0;
                  const std::size_t length = request.find("Content-Length: ");
                  if (length != std::string::npos && length < end) body = std::stoul(request.substr(length + 16));
                  if (request.size() >= end + 4 + body) break;
              }
              sendAll(s, answer(request));
          }) {}
    int port() const { return server_.port(); }

private:
    Server server_;
};

/// What the HTTP/2 server does once it has read a whole gRPC request.
enum class Answer { RefuseStream, DropConnection, GoAway, ResetStream, BadGateway, GatewayTimeout, OkWithoutReply, UnreadableReply, EmptyReply,
                    ResetCalm, ResetSecurity, GoAwayCalm, Page401, Page403, Page404, Page429, NoTrailers, Redirect, HugeHeaders };

/// A bare HTTP/2 server. It reads each whole request, counts it and then does `answer`.
class Http2Server {
public:
    explicit Http2Server(Answer answer) : answer_(answer), server_([this](Socket s) { serve(s); }) {}

    std::string address() const { return "127.0.0.1:" + std::to_string(server_.port()); }
    /// How many whole requests arrived.
    int requests() const { return requests_; }
    /// How many requests were begun.
    int begun() const { return begun_; }
    /// Bytes of the last request.
    int bytes() const { return bytes_; }

private:
    static std::string frame(int type, int flags, std::uint32_t stream, const std::string& payload) {
        std::string out;
        for (int shift = 16; shift >= 0; shift -= 8) out += static_cast<char>((payload.size() >> shift) & 255);
        out += static_cast<char>(type);
        out += static_cast<char>(flags);
        return out + number(stream) + payload;
    }
    static std::string number(std::uint32_t value) {
        std::string out;
        for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>((value >> shift) & 255);
        return out;
    }
    /// One header in plain HPACK, without compression.
    static std::string header(const std::string& name, const std::string& value) {
        return std::string(1, '\0') + static_cast<char>(name.size()) + name + static_cast<char>(value.size()) + value;
    }

    void serve(Socket s) {
        constexpr int DATA = 0, HEADERS = 1, SETTINGS = 4, PING = 6;
        std::string bytes;
        if (!readExactly(s, 24, bytes) || !sendAll(s, frame(SETTINGS, 0, 0, ""))) return;
        std::map<std::uint32_t, int> sizes;
        for (;;) {
            if (!readExactly(s, 9, bytes)) return;
            const auto at = [&bytes](int i) { return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[static_cast<std::size_t>(i)])); };
            const std::uint32_t length = (at(0) << 16) | (at(1) << 8) | at(2);
            const std::uint32_t type = at(3), flags = at(4), stream = ((at(5) << 24) | (at(6) << 16) | (at(7) << 8) | at(8)) & 0x7fffffffu;
            std::string payload;
            if (length > 0 && !readExactly(s, length, payload)) return;
            if (type == SETTINGS && (flags & 1) == 0) sendAll(s, frame(SETTINGS, 1, 0, ""));
            if (type == PING && (flags & 1) == 0) sendAll(s, frame(PING, 1, 0, payload));
            if (type == HEADERS) ++begun_;
            if (type == DATA) {
                sizes[stream] += static_cast<int>(length);
                if ((flags & 1) != 0) {
                    bytes_ = sizes[stream];
                    ++requests_;
                    if (!reply(s, stream)) return;
                }
            }
        }
    }

    /// False: the connection is over.
    bool reply(Socket s, std::uint32_t stream) {
        constexpr int DATA = 0, HEADERS = 1, RST_STREAM = 3, GOAWAY = 7, END_STREAM = 1, END_HEADERS = 4;
        const std::string ok = std::string(1, '\x88') + header("content-type", "application/grpc");
        const std::string trailers = header("grpc-status", "0");
        const auto page = [&](const std::string& status) {
            return frame(HEADERS, END_HEADERS, stream, std::string("\x08\x03", 2) + status + header("content-type", "text/html")) + frame(DATA, END_STREAM, stream, "<html>");
        };
        const auto message = [&](const std::string& body) {
            return frame(HEADERS, END_HEADERS, stream, ok) + frame(DATA, 0, stream, std::string(1, '\0') + number(static_cast<std::uint32_t>(body.size())) + body) +
                   frame(HEADERS, END_HEADERS | END_STREAM, stream, trailers);
        };
        switch (answer_) {
            case Answer::RefuseStream:
                return sendAll(s, frame(RST_STREAM, 0, stream, number(7)));
            case Answer::ResetStream:
                return sendAll(s, frame(RST_STREAM, 0, stream, number(8)));
            case Answer::ResetCalm:
                return sendAll(s, frame(RST_STREAM, 0, stream, number(11)));
            case Answer::ResetSecurity:
                return sendAll(s, frame(RST_STREAM, 0, stream, number(12)));
            case Answer::GoAwayCalm:
                sendAll(s, frame(GOAWAY, 0, 0, number(stream) + number(11)) + frame(RST_STREAM, 0, stream, number(11)));
                return true;
            case Answer::Page401:
                return sendAll(s, page("401"));
            case Answer::Page403:
                return sendAll(s, page("403"));
            case Answer::Page404:
                return sendAll(s, page("404"));
            case Answer::Page429:
                return sendAll(s, page("429"));
            case Answer::NoTrailers:
                return sendAll(s, frame(HEADERS, END_HEADERS | END_STREAM, stream, ok));
            case Answer::Redirect:
                return sendAll(s, frame(HEADERS, END_HEADERS | END_STREAM, stream, std::string("\x08\x03", 2) + "307" + header("location", "/elsewhere")));
            case Answer::HugeHeaders: {  // an answer that says OK, with more headers than the client takes
                const std::string value(40000, 'x');
                std::string size(1, '\x7f');
                for (std::size_t rest = value.size() - 127; ; rest >>= 7) {
                    size += static_cast<char>((rest & 127) | (rest > 127 ? 128 : 0));
                    if (rest <= 127) break;
                }
                const std::string block = ok + std::string(1, '\0') + static_cast<char>(5) + "x-big" + size + value;
                std::string out = frame(HEADERS, 0, stream, block.substr(0, 16000));
                for (std::size_t at = 16000; at < block.size(); at += 16000) out += frame(9, at + 16000 >= block.size() ? END_HEADERS : 0, stream, block.substr(at, 16000));
                return sendAll(s, out + frame(HEADERS, END_HEADERS | END_STREAM, stream, trailers));
            }
            case Answer::DropConnection:
                return false;
            case Answer::GoAway:
                return sendAll(s, frame(GOAWAY, 0, 0, number(0) + number(0)));  // "I did not look at any of your requests"
            case Answer::BadGateway:
                return sendAll(s, page("502"));
            case Answer::GatewayTimeout:
                return sendAll(s, page("504"));
            case Answer::OkWithoutReply:
                return sendAll(s, frame(HEADERS, END_HEADERS, stream, ok) + frame(HEADERS, END_HEADERS | END_STREAM, stream, trailers));
            case Answer::UnreadableReply:
                return sendAll(s, message("\xff\xff\xff"));
            case Answer::EmptyReply:
                return sendAll(s, message(""));
        }
        return false;
    }

    const Answer answer_;
    std::atomic<int> requests_{0}, begun_{0}, bytes_{0};
    Server server_;
};

}  // namespace sockets
