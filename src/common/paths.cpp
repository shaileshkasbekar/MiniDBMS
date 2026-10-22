#include "common/paths.h"

#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace minidb {

std::string executableDirectory() {
    std::error_code ec;
#ifdef _WIN32
    wchar_t buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return "";
    return fs::path(std::wstring(buf, n)).parent_path().string();
#else
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    return ec ? "" : exe.parent_path().string();
#endif
}

std::string defaultDataDirectory() {
    const std::string exeDir = executableDirectory();
    if (exeDir.empty()) return "data";
    const fs::path dir(exeDir);
    // Built programs live in <project>/build/ - keep the data in <project>/data.
    if (dir.filename() == "build" && fs::exists(dir.parent_path() / "CMakeLists.txt"))
        return (dir.parent_path() / "data").string();
    return (dir / "data").string();
}

}  // namespace minidb
