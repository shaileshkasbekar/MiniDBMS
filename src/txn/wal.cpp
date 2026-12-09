#include "txn/wal.h"

#include <cstring>
#include <filesystem>
#include <fstream>

#include "common/value.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace minidb {

namespace {

template <typename T>
void put(std::string& out, T v) {
    char buf[sizeof(T)];
    std::memcpy(buf, &v, sizeof(T));
    out.append(buf, sizeof(T));
}

template <typename T>
bool get(const std::string& in, size_t& pos, T& v) {
    if (pos + sizeof(T) > in.size()) return false;
    std::memcpy(&v, in.data() + pos, sizeof(T));
    pos += sizeof(T);
    return true;
}

int fileDescriptor(std::FILE* f) {
#ifdef _WIN32
    return _fileno(f);
#else
    return fileno(f);
#endif
}

void syncDescriptor(int fd) {
#ifdef _WIN32
    _commit(fd);
#else
    fsync(fd);
#endif
}

}  // namespace

const char* logTypeName(LogType t) {
    switch (t) {
        case LogType::Begin: return "BEGIN";
        case LogType::FileSize: return "FILE_SIZE";
        case LogType::PageBefore: return "PAGE_BEFORE";
        case LogType::PageAfter: return "PAGE_AFTER";
        case LogType::Commit: return "COMMIT";
        case LogType::Abort: return "ABORT";
        case LogType::Checkpoint: return "CHECKPOINT";
    }
    return "?";
}

uint32_t crc32(const char* data, size_t len) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) crc = table[(crc ^ static_cast<unsigned char>(data[i])) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void syncFileToDisk(const std::string& path) {
#ifdef _WIN32
    const int fd = _open(path.c_str(), _O_RDWR | _O_BINARY);
    if (fd < 0) return;
    _commit(fd);
    _close(fd);
#else
    const int fd = ::open(path.c_str(), O_RDWR);
    if (fd < 0) return;
    fsync(fd);
    ::close(fd);
#endif
}

WriteAheadLog::WriteAheadLog(const std::string& path, bool syncOnCommit) : path_(path), syncOnCommit_(syncOnCommit) {
    // Continue the LSN sequence of an existing log (recovery has normally
    // emptied it already).
    for (const LogRecord& r : readAll(path_)) nextLsn_ = r.lsn + 1;
    flushedLsn_ = nextLsn_ - 1;
    open("ab");
    std::error_code ec;
    fileBytes_ = std::filesystem::exists(path_, ec) ? std::filesystem::file_size(path_, ec) : 0;
}

WriteAheadLog::~WriteAheadLog() {
    if (file_) std::fclose(file_);
}

void WriteAheadLog::open(const char* mode) {
    if (file_) std::fclose(file_);
    file_ = std::fopen(path_.c_str(), mode);
    if (!file_) throw DbError("cannot open write-ahead log '" + path_ + "'");
}

uint64_t WriteAheadLog::append(LogRecord rec) {
    rec.lsn = nextLsn_++;
    std::string body;
    put<uint64_t>(body, rec.lsn);
    put<uint64_t>(body, rec.txn);
    put<uint8_t>(body, static_cast<uint8_t>(rec.type));
    put<uint16_t>(body, static_cast<uint16_t>(rec.file.size()));
    body += rec.file;
    put<uint32_t>(body, rec.page);
    put<uint32_t>(body, rec.pageCount);
    put<uint32_t>(body, static_cast<uint32_t>(rec.image.size()));
    body += rec.image;
    put<uint32_t>(buffer_, static_cast<uint32_t>(body.size()));
    put<uint32_t>(buffer_, crc32(body.data(), body.size()));
    buffer_ += body;
    ++stats_.recordsWritten;
    return rec.lsn;
}

void WriteAheadLog::flush(bool sync) {
    if (!buffer_.empty()) {
        if (std::fwrite(buffer_.data(), 1, buffer_.size(), file_) != buffer_.size() || std::fflush(file_) != 0)
            throw DbError("cannot write to the write-ahead log '" + path_ + "'");
        fileBytes_ += buffer_.size();
        stats_.bytesWritten += buffer_.size();
        ++stats_.flushes;
        buffer_.clear();
        flushedLsn_ = nextLsn_ - 1;
        if (sync) {
            syncDescriptor(fileDescriptor(file_));
            ++stats_.syncs;
        }
    }
}

void WriteAheadLog::reset() {
    buffer_.clear();
    open("wb");  // truncates the file
    fileBytes_ = 0;
    LogRecord cp;
    cp.type = LogType::Checkpoint;
    append(cp);
    flush(syncOnCommit_);
    ++stats_.checkpoints;
}

std::vector<LogRecord> WriteAheadLog::readAll(const std::string& path) {
    std::vector<LogRecord> out;
    std::ifstream in(path, std::ios::binary);
    if (!in) return out;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t pos = 0;
    while (pos + 8 <= data.size()) {
        uint32_t len = 0, crc = 0;
        std::memcpy(&len, data.data() + pos, 4);
        std::memcpy(&crc, data.data() + pos + 4, 4);
        if (len > (1u << 20) || pos + 8 + len > data.size()) break;  // torn tail
        const std::string body = data.substr(pos + 8, len);
        if (crc32(body.data(), body.size()) != crc) break;  // corrupt record
        LogRecord r;
        size_t p = 0;
        uint8_t type = 0;
        uint16_t fileLen = 0;
        uint32_t imageLen = 0;
        bool ok = get(body, p, r.lsn) && get(body, p, r.txn) && get(body, p, type) && get(body, p, fileLen);
        if (ok && p + fileLen <= body.size()) {
            r.file = body.substr(p, fileLen);
            p += fileLen;
        } else {
            ok = false;
        }
        ok = ok && get(body, p, r.page) && get(body, p, r.pageCount) && get(body, p, imageLen) &&
             p + imageLen == body.size();
        if (!ok || type < 1 || type > 7) break;
        r.type = static_cast<LogType>(type);
        r.image = body.substr(p, imageLen);
        out.push_back(std::move(r));
        pos += 8 + len;
    }
    return out;
}

}  // namespace minidb
