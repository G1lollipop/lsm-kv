#include "wal_file.hpp"

#include <cerrno>
#include <system_error>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace lsmkv::wal {
namespace {

void Check(int result, const char* action) {
    if (result != 0) throw std::system_error(errno, std::generic_category(), action);
}

}  // namespace

File Open(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    const auto path = directory / "store.wal";
#ifdef _WIN32
    File file(_wfsopen(path.c_str(), L"a+bN", _SH_DENYRW), &std::fclose);
#else
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd == -1) throw std::system_error(errno, std::generic_category(), "open WAL");
    File file(::fdopen(fd, "a+b"), &std::fclose);
    if (!file) {
        const int error = errno;
        ::close(fd);
        throw std::system_error(error, std::generic_category(), "open WAL stream");
    }
    Check(::flock(fd, LOCK_EX | LOCK_NB), "lock WAL");
#endif
    if (!file) throw std::system_error(errno, std::generic_category(), "open WAL");
    Seek(file.get(), 0, SEEK_SET);
    return file;
}

File Create(const std::filesystem::path& path) {
#ifdef _WIN32
    int descriptor = -1;
    const auto error = _wsopen_s(&descriptor, path.c_str(),
        _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY | _O_NOINHERIT,
        _SH_DENYRW, _S_IREAD | _S_IWRITE);
    if (error != 0) {
        throw std::system_error(error, std::generic_category(), "create " + path.string());
    }
    auto* file = _wfdopen(descriptor, L"wb");
#else
    const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (descriptor < 0) {
        throw std::system_error(errno, std::generic_category(), "create " + path.string());
    }
    auto* file = ::fdopen(descriptor, "wb");
#endif
    if (!file) {
        const int open_error = errno;
#ifdef _WIN32
        _close(descriptor);
#else
        ::close(descriptor);
#endif
        throw std::system_error(open_error, std::generic_category(), "open stream " + path.string());
    }
    return {file, &std::fclose};
}

void Sync(std::FILE* file) {
    Check(std::fflush(file), "flush file");
#ifdef _WIN32
    Check(_commit(_fileno(file)), "sync file");
#else
    int result;
    do {
        result = ::fsync(::fileno(file));
    } while (result == -1 && errno == EINTR);
    Check(result, "sync file");
#endif
}

void Seek(std::FILE* file, std::int64_t offset, int whence) {
#ifdef _WIN32
    Check(_fseeki64(file, offset, whence), "seek WAL");
#else
    Check(::fseeko(file, offset, whence), "seek WAL");
#endif
}

std::int64_t Tell(std::FILE* file) {
#ifdef _WIN32
    const auto offset = _ftelli64(file);
#else
    const auto offset = ::ftello(file);
#endif
    if (offset < 0) throw std::system_error(errno, std::generic_category(), "tell WAL");
    return offset;
}

void Truncate(std::FILE* file, std::int64_t length) {
    // Discard the read buffer and switch the update stream back to writing.
    Seek(file, 0, SEEK_END);
#ifdef _WIN32
    const auto error = _chsize_s(_fileno(file), length);
    if (error) throw std::system_error(error, std::generic_category(), "truncate WAL");
#else
    Check(::ftruncate(::fileno(file), length), "truncate WAL");
#endif
    Seek(file, 0, SEEK_END);
    Sync(file);
}

}  // namespace lsmkv::wal
