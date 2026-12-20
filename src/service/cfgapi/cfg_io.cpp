#include "cfg_io.hpp"

#include "cfg_tar.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace sx::cfg {

std::string CfgIo::read_regular_file(const std::string& path) const {
    const int fd = open_read(path);
    if(fd < 0) {
        throw CfgTarError("cannot open " + path + ": " + std::strerror(errno));
    }

    struct stat metadata {};
    if(inspect_open(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) || metadata.st_size < 0) {
        close(fd);
        throw CfgTarError("CFtar input is not a regular file: " + path);
    }
    if(static_cast<std::uint64_t>(metadata.st_size) > 256ULL * 1024ULL * 1024ULL) {
        close(fd);
        throw CfgTarError("CFtar input exceeds the archive size limit: " + path);
    }

    std::string result(static_cast<std::size_t>(metadata.st_size), '\0');
    std::size_t offset = 0;
    while(offset < result.size()) {
        const auto count = read(fd, result.data() + offset, result.size() - offset);
        if(count < 0 && errno == EINTR) continue;
        if(count <= 0) {
            close(fd);
            throw CfgTarError("cannot read complete file " + path);
        }
        offset += static_cast<std::size_t>(count);
    }
    if(close(fd) != 0) {
        throw CfgTarError("cannot close " + path + ": " + std::strerror(errno));
    }
    return result;
}

int CfgIo::open_read(const std::string& path) const {
    return ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
}

int CfgIo::open_lock(const std::string& path) const {
    return ::open(
        path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
}

int CfgIo::inspect_open(int fd, struct stat* metadata) const {
    return ::fstat(fd, metadata);
}

ssize_t CfgIo::read(int fd, void* buffer, std::size_t size) const {
    return ::read(fd, buffer, size);
}

int CfgIo::close(int fd) const {
    return ::close(fd);
}

int CfgIo::lock(int fd, int operation) const {
    return ::flock(fd, operation);
}

int CfgIo::inspect_path(const std::string& path, struct stat* metadata) const {
    return ::lstat(path.c_str(), metadata);
}

int CfgIo::create_temp(std::string& pattern) const {
    return ::mkstemp(pattern.data());
}

int CfgIo::create_temp_directory(std::string& pattern) const {
    return ::mkdtemp(pattern.data()) ? 0 : -1;
}

int CfgIo::set_mode(int fd, mode_t mode) const {
    return ::fchmod(fd, mode);
}

int CfgIo::set_owner(int fd, uid_t owner, gid_t group) const {
    return ::fchown(fd, owner, group);
}

ssize_t CfgIo::write(int fd, const void* buffer, std::size_t size) const {
    return ::write(fd, buffer, size);
}

int CfgIo::sync(int fd) const {
    return ::fsync(fd);
}

int CfgIo::replace(const std::string& from, const std::string& to) const {
    return ::rename(from.c_str(), to.c_str());
}

int CfgIo::open_directory(const std::string& path) const {
    return ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

int CfgIo::remove(const std::string& path) const {
    return ::unlink(path.c_str());
}

}  // namespace sx::cfg
