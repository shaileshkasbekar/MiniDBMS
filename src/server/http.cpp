#include "server/http.h"

#include <atomic>
#include <thread>

#include <algorithm>
#include <cctype>
#include <stdexcept>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
#define MINIDB_CLOSE_SOCKET closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using SocketHandle = int;
#define INVALID_SOCKET (-1)
#define MINIDB_CLOSE_SOCKET close
#endif

namespace minidb::web {

// ------------------------------------------------------------ parsing

std::string HttpRequest::header(const std::string& lowerName) const {
    auto it = headers.find(lowerName);
    return it == headers.end() ? std::string() : it->second;
}

std::string HttpRequest::queryParam(const std::string& name) const {
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        const std::string pair = query.substr(pos, amp - pos);
        const size_t eq = pair.find('=');
        if (urlDecode(pair.substr(0, eq)) == name) return eq == std::string::npos ? "" : urlDecode(pair.substr(eq + 1));
        pos = amp + 1;
    }
    return "";
}

std::string urlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out += ' ';
        } else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

ParseStatus parseHttpRequest(const std::string& raw, HttpRequest& out) {
    const size_t headEnd = raw.find("\r\n\r\n");
    if (headEnd == std::string::npos) return raw.size() > kMaxHeaderBytes ? ParseStatus::TooLarge : ParseStatus::Incomplete;
    if (headEnd > kMaxHeaderBytes) return ParseStatus::TooLarge;

    out = HttpRequest{};
    size_t lineEnd = raw.find("\r\n");
    const std::string requestLine = raw.substr(0, lineEnd);
    const size_t sp1 = requestLine.find(' ');
    const size_t sp2 = requestLine.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return ParseStatus::Bad;
    out.method = requestLine.substr(0, sp1);
    const std::string target = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);
    if (requestLine.compare(sp2 + 1, 5, "HTTP/") != 0 || target.empty() || target[0] != '/') return ParseStatus::Bad;
    const size_t q = target.find('?');
    out.path = urlDecode(target.substr(0, q));
    if (q != std::string::npos) out.query = target.substr(q + 1);

    size_t pos = lineEnd + 2;
    while (pos < headEnd) {
        lineEnd = raw.find("\r\n", pos);
        const std::string line = raw.substr(pos, lineEnd - pos);
        pos = lineEnd + 2;
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) return ParseStatus::Bad;
        std::string name = line.substr(0, colon);
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
        std::string value = line.substr(colon + 1);
        value.erase(0, value.find_first_not_of(" \t"));
        value.erase(value.find_last_not_of(" \t") + 1);
        out.headers[name] = value;
    }

    if (!out.header("transfer-encoding").empty()) return ParseStatus::Bad;  // chunked uploads not supported
    size_t length = 0;
    const std::string cl = out.header("content-length");
    if (!cl.empty()) {
        if (cl.find_first_not_of("0123456789") != std::string::npos || cl.size() > 9) return ParseStatus::Bad;
        length = std::stoul(cl);
    }
    if (length > kMaxBodyBytes) return ParseStatus::TooLarge;
    if (raw.size() < headEnd + 4 + length) return ParseStatus::Incomplete;
    out.body = raw.substr(headEnd + 4, length);
    return ParseStatus::Ok;
}

const char* statusText(int status) {
    switch (status) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 500: return "Internal Server Error";
        default: return "Unknown";
    }
}

std::string serializeResponse(const HttpResponse& r) {
    std::string out = "HTTP/1.1 " + std::to_string(r.status) + " " + statusText(r.status) + "\r\n";
    out += "Content-Type: " + r.contentType + "\r\n";
    out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    out += "Connection: close\r\n";
    for (const auto& [name, value] : r.headers) out += name + ": " + value + "\r\n";
    out += "\r\n";
    out += r.body;
    return out;
}

// ------------------------------------------------------------- sockets

HttpServer::HttpServer(const std::string& bindAddress, uint16_t port) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) throw std::runtime_error("WSAStartup failed");
#endif
    SocketHandle s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) throw std::runtime_error("cannot create socket");
    int on = 1;
#ifdef _WIN32
    // Stops another program from binding the same port and stealing requests.
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on));
#else
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress.c_str(), &addr.sin_addr) != 1) {
        MINIDB_CLOSE_SOCKET(s);
        throw std::runtime_error("invalid bind address " + bindAddress);
    }
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        MINIDB_CLOSE_SOCKET(s);
        throw std::runtime_error("cannot listen on " + bindAddress + ":" + std::to_string(port) +
                                 " (is the port already in use? try --port 8081)");
    }
    if (listen(s, 16) != 0) {
        MINIDB_CLOSE_SOCKET(s);
        throw std::runtime_error("listen() failed");
    }
    listener_ = static_cast<uintptr_t>(s);
}

HttpServer::~HttpServer() {
    MINIDB_CLOSE_SOCKET(static_cast<SocketHandle>(listener_));
#ifdef _WIN32
    WSACleanup();
#endif
}

void HttpServer::serve(const std::function<HttpResponse(const HttpRequest&)>& handler, size_t maxThreads) {
    // One thread per connection, at most maxThreads at a time; beyond that the
    // accepting thread serves the request itself (natural back-pressure).
    std::atomic<size_t> active{0};
    for (;;) {
        SocketHandle client = accept(static_cast<SocketHandle>(listener_), nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        if (maxThreads <= 1 || active.load() >= maxThreads) {
            handleConnection(static_cast<uintptr_t>(client), handler);
            MINIDB_CLOSE_SOCKET(client);
            continue;
        }
        ++active;
        try {
            std::thread([this, client, &handler, &active] {
                handleConnection(static_cast<uintptr_t>(client), handler);
                MINIDB_CLOSE_SOCKET(client);
                --active;
            }).detach();
        } catch (const std::exception&) {  // could not start a thread: serve inline
            --active;
            handleConnection(static_cast<uintptr_t>(client), handler);
            MINIDB_CLOSE_SOCKET(client);
        }
    }
}

void HttpServer::handleConnection(uintptr_t clientHandle, const std::function<HttpResponse(const HttpRequest&)>& handler) {
    const SocketHandle client = static_cast<SocketHandle>(clientHandle);
    // A slow or idle client must not block the (single-threaded) server.
#ifdef _WIN32
    DWORD timeoutMs = 5000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
    timeval tv{5, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

    std::string raw;
    HttpRequest req;
    ParseStatus status = ParseStatus::Incomplete;
    char buf[8192];
    while (status == ParseStatus::Incomplete) {
        const int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) return;  // closed or timed out
        raw.append(buf, static_cast<size_t>(n));
        status = parseHttpRequest(raw, req);
    }

    HttpResponse resp;
    if (status == ParseStatus::Bad) {
        resp.status = 400;
        resp.body = "Malformed HTTP request";
    } else if (status == ParseStatus::TooLarge) {
        resp.status = 413;
        resp.body = "Request too large";
    } else {
        try {
            resp = handler(req);
        } catch (const std::exception& e) {
            resp = HttpResponse{};
            resp.status = 500;
            resp.body = std::string("Internal error: ") + e.what();
        }
    }

    const std::string out = serializeResponse(resp);
    size_t sent = 0;
    while (sent < out.size()) {
        const int n = send(client, out.data() + sent, static_cast<int>(std::min<size_t>(out.size() - sent, 1 << 20)), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
#ifdef _WIN32
    shutdown(client, SD_SEND);
#else
    shutdown(client, SHUT_WR);
#endif
}

}  // namespace minidb::web
