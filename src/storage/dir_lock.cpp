#include "storage/dir_lock.h"

#include <filesystem>

#include "common/value.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace minidb {

namespace {

DbError alreadyOpen(const std::string& dir) {
    return DbError("The database folder '" + dir +
                   "' is already open in another MiniDB program (shell or web server). Close that program first.");
}

}  // namespace

DirectoryLock::DirectoryLock(const std::string& dir) {
    const std::string path = (std::filesystem::path(dir) / ".lock").string();
#ifdef _WIN32
    // Share mode 0 = nobody else may open the file while we hold it.
    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_SHARING_VIOLATION) throw alreadyOpen(dir);
        throw DbError("cannot create lock file '" + path + "'");
    }
    handle_ = reinterpret_cast<intptr_t>(h);
#else
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) throw DbError("cannot create lock file '" + path + "'");
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        throw alreadyOpen(dir);
    }
    handle_ = fd;
#endif
}

DirectoryLock::~DirectoryLock() {
#ifdef _WIN32
    CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
    ::close(static_cast<int>(handle_));
#endif
}

}  // namespace minidb
