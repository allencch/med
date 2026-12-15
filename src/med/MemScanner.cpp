#include <algorithm>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <unistd.h>
#include "med/MemScanner.hpp"
#include "med/MemOperator.hpp"
#include "med/MedCommon.hpp"

namespace {
    constexpr size_t MIN_CHUNK_SIZE = 16 * 1024;
    constexpr size_t MAX_CHUNK_SIZE = 256 * 1024;
    constexpr size_t SNAPSHOT_OVERLAP = MAX_STRING_SIZE > 1 ? MAX_STRING_SIZE - 1 : 0;

    size_t chooseChunkSize(size_t totalBytes, size_t workers) {
        if (workers == 0) workers = 1;
        size_t target = totalBytes / (workers * 4);
        if (target < MIN_CHUNK_SIZE) return MIN_CHUNK_SIZE;
        if (target > MAX_CHUNK_SIZE) return MAX_CHUNK_SIZE;
        return target;
    }

    uint32_t makeLastDigitMask(const std::vector<int>& lastDigits) {
        uint32_t mask = 0;
        for (int digit : lastDigits) {
            if (digit >= 0 && digit < 16) {
                mask |= (1u << digit);
            }
        }
        return mask;
    }

    bool matchesLastDigits(Address address, bool hasLastDigits, uint32_t mask) {
        if (!hasLastDigits) return true;
        return (mask & (1u << (address & 0xF))) != 0;
    }
}

MemScanner::MemScanner(pid_t pid) : pid_(pid), memio_(pid) {}

void MemScanner::runParallel(size_t taskCount, const std::function<void(size_t)>& task) {
    if (taskCount == 0) return;

    size_t workers = std::min(taskCount, threadPool_.workerCount());
    std::atomic<size_t> nextTask{0};
    std::mutex exceptionMutex;
    std::exception_ptr firstException;

    auto worker = [&]() {
        for (;;) {
            size_t index = nextTask.fetch_add(1, std::memory_order_relaxed);
            if (index >= taskCount) break;
            try {
                task(index);
            } catch (...) {
                std::lock_guard<std::mutex> lock(exceptionMutex);
                if (!firstException) {
                    firstException = std::current_exception();
                }
                break;
            }
        }
    };

    std::vector<std::future<void>> futures;
    futures.reserve(workers);
    for (size_t i = 0; i < workers; ++i) {
        futures.emplace_back(threadPool_.enqueue(worker));
    }

    for (auto& f : futures) {
        f.get();
    }

    if (firstException) {
        std::rethrow_exception(firstException);
    }
}

std::vector<ScanResult> MemScanner::scan(const ScanParams& params) {
    ScanLock lock(isScanning_);
    if (params.op == ScanParser::OpType::SnapshotSave) {
        saveSnapshotInternal();
        return {};
    }

    Process proc(pid_, "");
    Maps maps = proc.getMaps();
    if (scope_.first > 0 || scope_.second > 0) {
        maps.trimByScope(scope_);
    }

    size_t typeSize = (params.type == ScanType::Custom)
        ? params.customScan.getFirstSize()
        : MedUtil::scanTypeToSize(params.type);
    if (typeSize == 0) typeSize = 1;

    size_t totalSize = (params.type == ScanType::Custom)
        ? params.customScan.getSize()
        : params.operands.getTotalSize();
    if (totalSize == 0) return {};

    bool hasLastDigits = !params.lastDigits.empty();
    uint32_t lastDigitMask = makeLastDigitMask(params.lastDigits);

    size_t totalBytes = 0;
    for (size_t i = 0; i < maps.size(); ++i) {
        totalBytes += (size_t)(maps[i].second - maps[i].first);
    }

    size_t chunkSize = chooseChunkSize(totalBytes, threadPool_.workerCount());

    struct ScanChunk {
        Address start;
        size_t size;
        Address mapEnd;
    };

    std::vector<ScanChunk> chunks;
    for (size_t i = 0; i < maps.size(); ++i) {
        Address mapEnd = maps[i].second;
        Address start = maps[i].first;
        while (start < mapEnd) {
            size_t remaining = (size_t)(mapEnd - start);
            size_t size = std::min(chunkSize, remaining);
            chunks.push_back({start, size, mapEnd});
            start += size;
        }
    }

    std::vector<ScanResult> results;
    std::mutex resultMutex;

    runParallel(chunks.size(), [&](size_t chunkIndex) {
        const ScanChunk chunk = chunks[chunkIndex];

        // Include enough bytes past the chunk to detect matches that cross
        // the chunk boundary. The next chunk starts after this chunk's
        // nominal range, so matches are reported exactly once.
        size_t overlap = totalSize - 1;
        size_t readSize = chunk.size;
        Address chunkEnd = chunk.start + chunk.size;
        if (chunkEnd < chunk.mapEnd) {
            readSize += std::min(overlap, (size_t)(chunk.mapEnd - chunkEnd));
        }

        try {
            SizedBytes data = memio_.read(chunk.start, readSize);
            if (data.getSize() < totalSize) return;

            const Byte* ptr = data.getBytes();
            size_t maxOffset = data.getSize() - totalSize;

            size_t offsetStart = 0;
            size_t step = 1;
            if (params.fastScan && typeSize > 1) {
                size_t remainder = (size_t)(chunk.start % typeSize);
                offsetStart = remainder == 0 ? 0 : typeSize - remainder;
                step = typeSize;
            }

            std::vector<ScanResult> localResults;
            for (size_t offset = offsetStart; offset <= maxOffset; offset += step) {
                Address currentAddr = chunk.start + offset;
                if (!matchesLastDigits(currentAddr, hasLastDigits, lastDigitMask)) {
                    continue;
                }

                bool match = false;
                if (params.type == ScanType::Custom) {
                    match = params.customScan.match(ptr + offset);
                } else {
                    match = MemOperator::compare(ptr + offset, params.type, params.operands, params.op);
                }

                if (match) {
                    SizedBytes matchData(ptr + offset, totalSize);
                    localResults.push_back({currentAddr, params.type, matchData, matchData});
                }
            }

            if (!localResults.empty()) {
                std::lock_guard<std::mutex> lock(resultMutex);
                results.insert(results.end(), localResults.begin(), localResults.end());
            }
        } catch (...) {
            // Ignore chunks that cannot be read (unmapped, permission changes, etc.)
        }
    });

    std::sort(results.begin(), results.end(), [](const ScanResult& a, const ScanResult& b) {
        return a.address < b.address;
    });

    return results;
}

std::vector<ScanResult> MemScanner::filter(const std::vector<ScanResult>& list, const ScanParams& params) {
    ScanLock lock(isScanning_);
    if (params.op == ScanParser::OpType::SnapshotSave) {
        saveSnapshotInternal();
        // If we have a list, refresh it as well
        if (list.empty()) return {};

        std::vector<ScanResult> refreshed = list;
        MemIO memio(pid_);
        for (auto& res : refreshed) {
            try {
                res.data = memio.read(res.address, res.data.getSize());
            } catch (...) {}
        }
        return refreshed;
    }

    if (list.empty() && !snapshotBlocks_.empty()) {
        return filterSnapshot(params);
    }

    size_t typeSize = (params.type == ScanType::Custom)
        ? params.customScan.getFirstSize()
        : MedUtil::scanTypeToSize(params.type);
    if (typeSize == 0) typeSize = 1;

    size_t totalSize = (params.type == ScanType::Custom)
        ? params.customScan.getSize()
        : (params.operands.count() > 0 ? params.operands.getTotalSize() : typeSize);
    if (totalSize == 0) return {};

    bool hasLastDigits = !params.lastDigits.empty();
    uint32_t lastDigitMask = makeLastDigitMask(params.lastDigits);

    size_t workers = std::max<size_t>(1, threadPool_.workerCount());
    size_t filterChunkSize = list.size() / (workers * 4);
    if (filterChunkSize < 1) filterChunkSize = 1;
    if (filterChunkSize > 1000) filterChunkSize = 1000;

    size_t taskCount = (list.size() + filterChunkSize - 1) / filterChunkSize;
    std::vector<ScanResult> newResults;
    std::mutex resultMutex;

    runParallel(taskCount, [&](size_t taskIndex) {
        size_t begin = taskIndex * filterChunkSize;
        size_t end = std::min(begin + filterChunkSize, list.size());
        std::vector<ScanResult> localResults;

        for (size_t j = begin; j < end; ++j) {
            Address currentAddr = list[j].address;

            if (params.fastScan && typeSize > 1 && currentAddr % typeSize != 0) {
                continue;
            }
            if (!matchesLastDigits(currentAddr, hasLastDigits, lastDigitMask)) {
                continue;
            }

            try {
                SizedBytes data = memio_.read(currentAddr, totalSize);
                bool match = false;
                if (params.type == ScanType::Custom) {
                    match = params.customScan.match(data.getBytes());
                } else if (params.operands.count() > 0) {
                    match = MemOperator::compare(data.getBytes(), params.type, params.operands, params.op);
                } else {
                    match = MemOperator::compare(data.getBytes(), list[j].data.getBytes(), params.type, params.op);
                }

                if (match) {
                    localResults.push_back({currentAddr, params.type, data, data});
                }
            } catch (...) {}
        }

        if (!localResults.empty()) {
            std::lock_guard<std::mutex> lock(resultMutex);
            newResults.insert(newResults.end(), localResults.begin(), localResults.end());
        }
    });

    std::sort(newResults.begin(), newResults.end(), [](const ScanResult& a, const ScanResult& b) {
        return a.address < b.address;
    });

    return newResults;
}

void MemScanner::saveSnapshot() {
    ScanLock lock(isScanning_);
    saveSnapshotInternal();
}

void MemScanner::saveSnapshotInternal() {
    Process proc(pid_, "");
    Maps maps = proc.getMaps();
    if (scope_.first > 0 || scope_.second > 0) {
        maps.trimByScope(scope_);
    }

    size_t totalBytes = 0;
    for (size_t i = 0; i < maps.size(); ++i) {
        totalBytes += (size_t)(maps[i].second - maps[i].first);
    }

    size_t chunkSize = chooseChunkSize(totalBytes, threadPool_.workerCount());

    struct SnapshotChunk {
        Address start;
        size_t length;
        Address mapEnd;
    };

    std::vector<SnapshotChunk> chunks;
    for (size_t i = 0; i < maps.size(); ++i) {
        Address mapEnd = maps[i].second;
        Address start = maps[i].first;
        while (start < mapEnd) {
            size_t remaining = (size_t)(mapEnd - start);
            size_t length = std::min(chunkSize, remaining);
            chunks.push_back({start, length, mapEnd});
            start += length;
        }
    }

    std::vector<SnapshotBlock> orderedBlocks(chunks.size());

    runParallel(chunks.size(), [&](size_t chunkIndex) {
        const SnapshotChunk chunk = chunks[chunkIndex];

        // Store extra bytes past the nominal block end so a later filter can
        // compare values whose bytes span two snapshot blocks.
        size_t readSize = chunk.length;
        Address chunkEnd = chunk.start + chunk.length;
        if (chunkEnd < chunk.mapEnd) {
            readSize += std::min(SNAPSHOT_OVERLAP, (size_t)(chunk.mapEnd - chunkEnd));
        }

        try {
            SizedBytes data = memio_.read(chunk.start, readSize);
            orderedBlocks[chunkIndex].address = chunk.start;
            orderedBlocks[chunkIndex].data = std::move(data);
            orderedBlocks[chunkIndex].length = chunk.length;
        } catch (...) {}
    });

    snapshotBlocks_.clear();
    snapshotBlocks_.reserve(chunks.size());
    for (auto& block : orderedBlocks) {
        if (block.length > 0 && !block.data.isEmpty()) {
            snapshotBlocks_.push_back(std::move(block));
        }
    }
}

std::vector<ScanResult> MemScanner::filterSnapshot(const ScanParams& params) {
    size_t typeSize = MedUtil::scanTypeToSize(params.type);
    if (typeSize == 0) return {};

    bool hasLastDigits = !params.lastDigits.empty();
    uint32_t lastDigitMask = makeLastDigitMask(params.lastDigits);

    std::vector<size_t> validStarts(snapshotBlocks_.size(), 0);
    size_t totalValidStarts = 0;
    for (size_t i = 0; i < snapshotBlocks_.size(); ++i) {
        const SnapshotBlock& block = snapshotBlocks_[i];
        size_t nominalLength = block.length > 0 ? block.length : block.data.getSize();
        size_t dataSize = block.data.getSize();
        if (dataSize >= typeSize) {
            size_t valid = std::min(nominalLength, dataSize - typeSize + 1);
            validStarts[i] = valid;
            totalValidStarts += valid;
        }
    }
    if (totalValidStarts == 0) return {};

    size_t chunkStarts = chooseChunkSize(totalValidStarts, threadPool_.workerCount());

    struct SnapshotTask {
        size_t blockIndex;
        size_t begin;
        size_t count;
    };

    std::vector<SnapshotTask> tasks;
    for (size_t i = 0; i < snapshotBlocks_.size(); ++i) {
        size_t valid = validStarts[i];
        for (size_t begin = 0; begin < valid; begin += chunkStarts) {
            size_t count = std::min(chunkStarts, valid - begin);
            tasks.push_back({i, begin, count});
        }
    }

    std::vector<ScanResult> results;
    std::mutex resultMutex;

    runParallel(tasks.size(), [&](size_t taskIndex) {
        const SnapshotTask task = tasks[taskIndex];
        const SnapshotBlock& block = snapshotBlocks_[task.blockIndex];
        size_t readSize = task.count + typeSize - 1;

        try {
            SizedBytes currentData = memio_.read(block.address + task.begin, readSize);
            if (currentData.getSize() < readSize) return;

            const Byte* oldPtr = block.data.getBytes() + task.begin;
            const Byte* newPtr = currentData.getBytes();

            size_t offsetStart = 0;
            size_t step = 1;
            if (params.fastScan && typeSize > 1) {
                size_t remainder = (size_t)((block.address + task.begin) % typeSize);
                offsetStart = remainder == 0 ? 0 : typeSize - remainder;
                step = typeSize;
            }

            std::vector<ScanResult> localResults;
            for (size_t offset = offsetStart; offset < task.count; offset += step) {
                Address currentAddr = block.address + task.begin + offset;
                if (!matchesLastDigits(currentAddr, hasLastDigits, lastDigitMask)) {
                    continue;
                }

                if (MemOperator::compare(newPtr + offset, oldPtr + offset, params.type, params.op)) {
                    SizedBytes newData(newPtr + offset, typeSize);
                    localResults.push_back({currentAddr, params.type, newData, newData});
                }
            }

            if (!localResults.empty()) {
                std::lock_guard<std::mutex> lock(resultMutex);
                results.insert(results.end(), localResults.begin(), localResults.end());
            }
        } catch (...) {}
    });

    std::sort(results.begin(), results.end(), [](const ScanResult& a, const ScanResult& b) {
        return a.address < b.address;
    });

    return results;
}

void MemScanner::setScope(Address start, Address end) {
    scope_ = {start, end};
}

void MemScanner::clearScope() {
    scope_ = {0, 0};
}
