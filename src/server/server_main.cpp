// MiniDB Studio server: serves the web dashboard and runs SQL on the
// MiniDB engine. Listens on 127.0.0.1 only.
//
//   minidb_server [--data DIR] [--port N] [--web DIR] [--max-rows N] [--open]

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <random>
#include <string>

#include "common/paths.h"
#include "engine/workspace.h"
#include "server/http.h"
#include "server/web_api.h"

namespace fs = std::filesystem;
using namespace minidb;
using namespace minidb::web;

namespace {

std::string randomToken() {
    std::random_device rd;
    std::string token;
    const char* hex = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) token += hex[rd() % 16];
    return token;
}

// Finds the folder containing index.html: --web, next to the exe, or ./web.
std::string findWebDir(const std::string& explicitDir, const char* argv0) {
    std::vector<fs::path> candidates;
    if (!explicitDir.empty()) candidates.emplace_back(explicitDir);
    std::error_code ec;
    fs::path exeDir = executableDirectory();
    if (exeDir.empty()) exeDir = fs::absolute(fs::path(argv0), ec).parent_path();
    candidates.push_back(exeDir / ".." / "web");
    candidates.push_back(exeDir / "web");
    candidates.push_back(fs::current_path(ec) / "web");
    for (const fs::path& p : candidates)
        if (fs::exists(p / "index.html", ec)) return fs::weakly_canonical(p, ec).string();
    return "";
}

std::string joinNames(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : ", ") + n;
    return out;
}

void usage() {
    std::cout << "usage: minidb_server [--data DIR] [--port N] [--web DIR] [--max-rows N] [--open]\n"
                 "  --data DIR    database folder (default: <project>\\data, found from the .exe location)\n"
                 "  --port N      port on 127.0.0.1 (default: 8081)\n"
                 "  --web DIR     folder with the frontend files (default: auto-detect)\n"
                 "  --max-rows N  max rows sent to the browser per result (default: 5000)\n"
                 "  --open        open the dashboard in the default browser\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string dataDir = defaultDataDirectory(), webDirArg;
    int port = 8081;  // 8080 is often taken by other local web servers
    size_t maxRows = 5000;
    bool openBrowser = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        try {
            if (a == "--data") dataDir = next();
            else if (a == "--port") port = std::stoi(next());
            else if (a == "--web") webDirArg = next();
            else if (a == "--max-rows") maxRows = std::stoul(next());
            else if (a == "--open") openBrowser = true;
            else if (a == "-h" || a == "--help") {
                usage();
                return 0;
            } else {
                usage();
                return 2;
            }
        } catch (const std::exception&) {
            std::cerr << "invalid value for " << a << "\n";
            return 2;
        }
    }
    if (port < 1 || port > 65535) {
        std::cerr << "port must be between 1 and 65535\n";
        return 2;
    }

    const std::string webDir = findWebDir(webDirArg, argv[0]);
    if (webDir.empty()) {
        std::cerr << "fatal: cannot find the 'web' folder with index.html (use --web DIR)\n";
        return 1;
    }

    try {
        dataDir = fs::absolute(dataDir).lexically_normal().string();
        SessionManager ws(dataDir, /*rememberSelection=*/true);  // the server resumes its last database
        WebApiOptions opt;
        opt.token = randomToken();
        opt.webDir = webDir;
        opt.port = static_cast<uint16_t>(port);
        opt.maxRows = maxRows;
        WebApi api(ws, opt);
        HttpServer server("127.0.0.1", opt.port);

        const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
        std::cout << "MiniDB Studio is running at " << url << "\n"
                  << "  data directory : " << dataDir << "\n"
                  << "  databases found: " << joinNames(ws.databaseNames()) << "\n"
                  << "  active database: " << ws.defaultDatabase()
                  << (ws.startupNote().empty() ? std::string() : "  (" + ws.startupNote() + ")") << "\n"
                  << "  frontend files : " << webDir << "\n"
                  << "Open the URL in your browser. Press Ctrl+C to stop the server.\n"
                  << "(Every statement is saved to disk when it finishes, so stopping is safe.)\n"
                  << std::flush;
        if (openBrowser) {
#ifdef _WIN32
            std::system(("start \"\" \"" + url + "\"").c_str());
#else
            std::system(("xdg-open '" + url + "' >/dev/null 2>&1 &").c_str());
#endif
        }
        std::mutex logMutex;
        server.serve([&](const HttpRequest& req) {
            HttpResponse r = api.handle(req);
            if (req.path.rfind("/api/", 0) == 0 && r.status != 200) {
                std::lock_guard<std::mutex> g(logMutex);
                std::cout << req.method << " " << req.path << " -> " << r.status << "\n" << std::flush;
            }
            return r;
        });
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
