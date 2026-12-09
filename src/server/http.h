#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace minidb::web {

struct HttpRequest {
    std::string method;
    std::string path;   // decoded path without the query string
    std::string query;  // raw text after '?'
    std::map<std::string, std::string> headers;  // keys are lower-case
    std::string body;

    std::string header(const std::string& lowerName) const;
    std::string queryParam(const std::string& name) const;  // URL-decoded
};

struct HttpResponse {
    int status = 200;
    std::string contentType = "text/plain; charset=utf-8";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

enum class ParseStatus { Incomplete, Ok, Bad, TooLarge };

constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr size_t kMaxBodyBytes = 16 * 1024 * 1024;  // CSV/JSON imports

// Parses raw bytes received so far. Incomplete means "read more".
ParseStatus parseHttpRequest(const std::string& raw, HttpRequest& out);
std::string serializeResponse(const HttpResponse& r);
std::string urlDecode(const std::string& s);
const char* statusText(int status);

// Minimal HTTP/1.1 server. Each connection is handled on its own thread
// (up to maxThreads at once); the handler must be thread-safe.
// Every response closes the connection.
class HttpServer {
public:
    HttpServer(const std::string& bindAddress, uint16_t port);  // throws std::runtime_error
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void serve(const std::function<HttpResponse(const HttpRequest&)>& handler, size_t maxThreads = 16);

private:
    void handleConnection(uintptr_t client, const std::function<HttpResponse(const HttpRequest&)>& handler);
    uintptr_t listener_;
};

}  // namespace minidb::web
