// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "tdlua/media/runtime.h"

namespace tdlua::media {
class FileIo final {
public:
    FileIo() = default;
    ~FileIo();
    FileIo(const FileIo &) = delete;
    FileIo &operator=(const FileIo &) = delete;
    void update(std::shared_ptr<Endpoint> endpoint);
    void read();
    void write();

private:
    bool open();
    void reset();
    void end();
    int fd_ = -1;
    std::shared_ptr<Endpoint> endpoint_;
    FramePtr partial_;
    std::size_t offset_ = 0;
    bool saw_data_ = false, finish_ = false;
    Clock::time_point retry_{};
};
}
