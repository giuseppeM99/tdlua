// SPDX-License-Identifier: BSD-3-Clause
#include "file_io.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace tdlua::media {
using namespace std::chrono_literals;
namespace {
int checkedOpen(const std::string &path, int flags, bool follow, unsigned mode = 0)
{
    if (follow) return ::open(path.c_str(), flags, mode);
    struct open_how how {};
    how.flags = flags;
    how.mode = mode;
    how.resolve = RESOLVE_NO_SYMLINKS;
    return int(syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof(how)));
}

// O_PATH resolves a stable inode without opening a device or waiting for a
// pipe peer. Reopen that inode only after validating the type.
int openEndpoint(const Options &options)
{
    const bool output = options.direction == Direction::Sink;
    const bool fifo = options.context == Context::Fifo;
    const int flags = O_CLOEXEC | O_NOCTTY | O_NONBLOCK | (output ? O_WRONLY : O_RDONLY);
    int descriptor = checkedOpen(options.path, O_PATH | O_CLOEXEC, options.follow_symlinks);
    if (descriptor < 0 && errno == ENOENT && output && !fifo) {
        const int file = checkedOpen(options.path, flags | O_CREAT | O_EXCL,
                                     options.follow_symlinks, 0600);
        if (file >= 0 || errno != EEXIST) return file;
        descriptor = checkedOpen(options.path, O_PATH | O_CLOEXEC, options.follow_symlinks);
    }
    if (descriptor < 0) return -1;
    struct stat status {};
    int result = -1;
    int error = EINVAL;
    if (fstat(descriptor, &status) == 0 &&
        (fifo ? S_ISFIFO(status.st_mode) : S_ISREG(status.st_mode))) {
        const std::string path = "/proc/self/fd/" + std::to_string(descriptor);
        result = ::open(path.c_str(), flags);
        error = errno;
        if (result >= 0 && output && !fifo && ftruncate(result, 0) < 0) {
            error = errno;
            ::close(result);
            result = -1;
        }
    }
    ::close(descriptor);
    if (result < 0) errno = error;
    return result;
}
}

FileIo::~FileIo() { reset(); }
void FileIo::reset()
{
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    partial_.reset();
    offset_ = 0;
    saw_data_ = finish_ = false;
    retry_ = {};
}

void FileIo::update(std::shared_ptr<Endpoint> endpoint)
{
    if (endpoint_ == endpoint) {
        if (endpoint && endpoint->state() != State::Active && (fd_ >= 0 || partial_))
            reset();
        return;
    }
    reset();
    endpoint_ = std::move(endpoint);
}

bool FileIo::open()
{
    if (!endpoint_ || endpoint_->options.context == Context::Callback) return false;
    if (endpoint_->state() != State::Active) {
        reset();
        return false;
    }
    if (fd_ >= 0) return true;
    if (Clock::now() < retry_) return false;
    fd_ = openEndpoint(endpoint_->options);
    if (fd_ >= 0) return true;
    if (errno == ENXIO && endpoint_->options.context == Context::Fifo)
        retry_ = Clock::now() + 40ms;
    else
        endpoint_->fail("open_failed");
    return false;
}

void FileIo::end()
{
    if (endpoint_->options.context == Context::Fifo) {
        if (saw_data_) endpoint_->disconnect();
        else retry_ = Clock::now() + 40ms;
        return;
    }
    if (endpoint_->options.loop && saw_data_) {
        if (lseek(fd_, 0, SEEK_SET) >= 0) {
            saw_data_ = false;
            return;
        }
        endpoint_->fail("seek_failed");
        return;
    }
    endpoint_->eof();
}

void FileIo::read()
{
    if (!endpoint_ || !endpoint_->canProduce() || !open() || Clock::now() < retry_) return;
    if (!partial_) {
        partial_ = endpoint_->reserve(endpoint_->options.format.unit);
        if (!partial_) return;
    }
    if (!partial_->bytes && !finish_) {
        const auto count = ::read(fd_, partial_->data.data() + offset_, partial_->data.size() - offset_);
        if (count < 0) {
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                endpoint_->fail("read_failed");
            return;
        }
        if (count > 0) {
            saw_data_ = true;
            offset_ += std::size_t(count);
            if (offset_ != partial_->data.size()) { endpoint_->notePartial(); return; }
        } else {
            if (!offset_) { partial_.reset(); end(); return; }
            if (!endpoint_->options.format.accepts(offset_)) {
                endpoint_->fail("truncated_unit");
                return;
            }
            finish_ = true;
        }
        partial_->bytes = offset_;
    }
    if (!endpoint_->push(partial_)) return;
    partial_.reset();
    offset_ = 0;
    if (finish_) { finish_ = false; end(); }
}

void FileIo::write()
{
    if (!open()) return;
    if (!partial_) partial_ = endpoint_->pull();
    if (!partial_) return;
    const auto count = ::write(fd_, partial_->data.data() + offset_, partial_->bytes - offset_);
    if (count < 0) {
        if (errno == EPIPE) endpoint_->disconnect();
        else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            endpoint_->fail("write_failed");
        return;
    }
    offset_ += std::size_t(count);
    if (offset_ == partial_->bytes) {
        partial_.reset();
        offset_ = 0;
    } else {
        endpoint_->notePartial();
    }
}
}
