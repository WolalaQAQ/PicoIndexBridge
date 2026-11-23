#pragma once

#include "dual_ring_publisher.hpp"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <new>

namespace pib {

class PublicControllerRing {
public:
    PublicControllerRing() = default;
    PublicControllerRing(const PublicControllerRing&) = delete;
    PublicControllerRing& operator=(const PublicControllerRing&) = delete;
    ~PublicControllerRing() {
        if (map_) munmap(map_, sizeof(Type3Ring));
        if (fd_ >= 0) close(fd_);
    }

    bool Open() {
        fd_ = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
        if (fd_ < 0) return false;
        char name[256]{};
        std::memcpy(name, kPublicControllerAshmemName, sizeof(kPublicControllerAshmemName));
        if (ioctl(fd_, _IOW(0x77, 1, char[256]), name) < 0 ||
            ioctl(fd_, _IOW(0x77, 3, size_t), sizeof(Type3Ring)) < 0) return false;
        void* map = mmap(nullptr, sizeof(Type3Ring), PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (map == MAP_FAILED) return false;
        map_ = ::new (map) Type3Ring;
        InitType3Ring(*map_);
        // Keep the publisher's existing writable map, but forbid new writable
        // maps even if a client asks Binder for another copy of the same fd.
        return ioctl(fd_, _IOW(0x77, 5, unsigned long), static_cast<unsigned long>(PROT_READ)) == 0;
    }

    int DuplicateForClient() const { return fcntl(fd_, F_DUPFD_CLOEXEC, 0); }
    Type3Ring& ring() const { return *map_; }

private:
    int fd_ = -1;
    Type3Ring* map_ = nullptr;
};

} // namespace pib
