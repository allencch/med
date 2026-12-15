#include <cstring>
#include <iostream>
#include <sys/uio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ptrace.h>
#include <sys/wait.h>

#include "med/MemIO.hpp"
#include "med/MedException.hpp"

MemIO::MemIO(pid_t pid) : pid_(pid) {}

MemIO::~MemIO() {
    closeFd();
}

void MemIO::setPid(pid_t pid) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (pid_.load(std::memory_order_relaxed) != pid) {
        if (fd_ != -1) {
            close(fd_);
            fd_ = -1;
        }
        pid_.store(pid, std::memory_order_release);
    }
}

pid_t MemIO::getPid() const {
    return pid_.load(std::memory_order_acquire);
}

SizedBytes MemIO::read(Address addr, size_t size) {
    pid_t currentPid = pid_.load(std::memory_order_acquire);

    if (currentPid == 0) {
        return readDirect(addr, size);
    }
    return readProcess(addr, size);
}

void MemIO::write(Address addr, const SizedBytes& data) {
    write(addr, data.getBytes(), data.getSize());
}

void MemIO::write(Address addr, const Byte* data, size_t size) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (pid_.load(std::memory_order_relaxed) == 0) {
        writeDirect(addr, data, size);
    } else {
        writeProcess(addr, data, size);
    }
}

SizedBytes MemIO::readDirect(Address addr, size_t size) {
    return SizedBytes((Byte*)addr, size);
}

SizedBytes MemIO::readProcess(Address addr, size_t size) {
    SizedBytes res = SizedBytes::create(size);
    struct iovec local[1];
    struct iovec remote[1];

    local[0].iov_base = res.getBytes();
    local[0].iov_len = size;
    remote[0].iov_base = (void*)addr;
    remote[0].iov_len = size;

    pid_t currentPid = pid_.load(std::memory_order_acquire);

    ssize_t nread = process_vm_readv(currentPid, local, 1, remote, 1, 0);
    if (nread == -1) {
        // Fallback to /proc/[pid]/mem if process_vm_readv fails (e.g. permissions).
        // pread does not use or modify the file offset, so concurrent reads on the
        // cached descriptor are safe. A shared lock keeps the descriptor alive
        // while still allowing all worker threads to read in parallel.
        int fd = getFd();
        if (fd == -1) {
            throw MedException("Failed to open /proc/pid/mem");
        }
        std::shared_lock<std::shared_mutex> lock(mutex_);
        if (fd_ != fd) {
            throw MedException("Memory descriptor changed during read");
        }
        ssize_t n = pread(fd, res.getBytes(), size, addr);
        if (n == -1 || (size_t)n != size) {
            throw MedException("Failed to read from /proc/pid/mem at " + std::to_string(addr));
        }
    } else if ((size_t)nread != size) {
        throw MedException("Partial read from process memory");
    }

    return res;
}

int MemIO::getFd() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (fd_ != -1) return fd_;
    pid_t currentPid = pid_.load(std::memory_order_relaxed);
    if (currentPid == 0) return -1;

    std::string filename = "/proc/" + std::to_string(currentPid) + "/mem";
    fd_ = open(filename.c_str(), O_RDONLY);
    return fd_;
}

void MemIO::closeFd() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (fd_ != -1) {
        close(fd_);
        fd_ = -1;
    }
}

void MemIO::writeDirect(Address addr, const Byte* data, size_t size) {
    std::memcpy((void*)addr, data, size);
}

void MemIO::writeProcess(Address addr, const Byte* data, size_t size) {
    struct iovec local[1];
    struct iovec remote[1];

    local[0].iov_base = (void*)data;
    local[0].iov_len = size;
    remote[0].iov_base = (void*)addr;
    remote[0].iov_len = size;

    pid_t currentPid = pid_.load(std::memory_order_acquire);
    ssize_t nwrite = process_vm_writev(currentPid, local, 1, remote, 1, 0);
    if (nwrite == -1) {
        // Fallback to ptrace if process_vm_writev fails.
        // Note: writing to /proc/[pid]/mem is often not allowed even for root,
        // so we use ptrace as the fallback.
        if (ptrace(PTRACE_ATTACH, currentPid, nullptr, nullptr) == -1) {
            throw MedException("Failed to attach for writing");
        }
        int status;
        waitpid(currentPid, &status, 0);

        for (size_t i = 0; i < size; i += sizeof(long)) {
            size_t remaining = size - i;
            long word;
            if (remaining < sizeof(long)) {
                // Need to peek first
                word = ptrace(PTRACE_PEEKDATA, currentPid, (void*)(addr + i), nullptr);
                std::memcpy(&word, data + i, remaining);
            } else {
                std::memcpy(&word, data + i, sizeof(long));
            }

            if (ptrace(PTRACE_POKEDATA, currentPid, (void*)(addr + i), (void*)word) == -1) {
                ptrace(PTRACE_DETACH, currentPid, nullptr, nullptr);
                throw MedException("Failed POKEDATA at " + std::to_string(addr + i));
            }
        }
        ptrace(PTRACE_DETACH, currentPid, nullptr, nullptr);
    } else if ((size_t)nwrite != size) {
        throw MedException("Partial write to process memory");
    }
}
