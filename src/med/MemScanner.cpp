#include <iostream>
#include <unistd.h>
#include <algorithm>
#include "med/MemScanner.hpp"
#include "med/MemOperator.hpp"
#include "med/MedCommon.hpp"

MemScanner::MemScanner(pid_t pid) : pid_(pid), memio_(pid) {}

Maps MemScanner::getScanMaps() const {
    Process proc(pid_, "");
    Maps maps = proc.getMaps(includeFileBackedInScope_);
    if (scope_.first > 0 || scope_.second > 0) {
        maps.trimByScope(scope_);
    }
    return maps;
}

std::vector<ScanResult> MemScanner::scan(const ScanParams& params) {
    ScanLock lock(isScanning_);
    if (params.op == ScanParser::OpType::SnapshotSave) {
        saveSnapshotInternal();
        return {};
    }

    Maps maps = getScanMaps();

    std::vector<ScanResult> results;
    std::mutex resultMutex;
    std::vector<std::future<void>> futures;

    for (const auto& map : maps.getMaps()) {
        scanMap(map, params, results, resultMutex, futures);
    }

    for (auto& f : futures) {
        f.get();
    }

    std::sort(results.begin(), results.end(), [](const ScanResult& a, const ScanResult& b) {
        return a.address < b.address;
    });

    return results;
}

std::vector<ScanResult> MemScanner::filter(const std::vector<ScanResult>& list, const ScanParams& params) {
    ScanLock lock(isScanning_);
    if (params.op == ScanParser::OpType::SnapshotSave) {
        saveSnapshotInternal();
        // If we have a list, we might want to refresh it as well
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

    std::vector<ScanResult> newResults;
    std::mutex resultMutex;
    std::vector<std::future<void>> futures;

    size_t typeSize = (params.type == ScanType::Custom) ? params.customScan.getFirstSize() : MedUtil::scanTypeToSize(params.type);
    if (typeSize == 0) typeSize = 1;
    size_t totalSize = (params.type == ScanType::Custom) ? params.customScan.getSize() :
                       (params.operands.count() > 0 ? params.operands.getTotalSize() : typeSize);
    if (totalSize == 0) return {};

    // Split the list into enough chunks to keep every worker thread busy,
    // while keeping each chunk at most 1000 entries to limit lock contention.
    size_t targetTasks = std::max<size_t>(1, threadPool_.threadCount()) * 4;
    size_t CHUNK_SIZE = std::max<size_t>(1, std::min<size_t>(1000,
        (list.size() + targetTasks - 1) / targetTasks));

    for (size_t i = 0; i < list.size(); i += CHUNK_SIZE) {
        size_t end = std::min(i + CHUNK_SIZE, list.size());
        futures.emplace_back(threadPool_.enqueue([this, &list, i, end, &params, &newResults, &resultMutex, typeSize, totalSize] {
            std::vector<ScanResult> localResults;

            for (size_t j = i; j < end; ++j) {
                Address currentAddr = list[j].address;

                // Fast scan check
                if (params.fastScan && (currentAddr % typeSize != 0)) continue;

                // Last digits check
                if (!params.lastDigits.empty()) {
                    bool matchDigit = false;
                    for (int digit : params.lastDigits) {
                        if (currentAddr % 16 == (Address)digit) {
                            matchDigit = true;
                            break;
                        }
                    }
                    if (!matchDigit) continue;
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
        }));
    }

    for (auto& f : futures) {
        f.get();
    }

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
    Maps maps = getScanMaps();
    snapshotBlocks_.clear();

    std::mutex snapshotMutex;
    std::vector<std::future<void>> futures;
    const size_t CHUNK_SIZE = 1024 * 1024; // 1MB chunks for snapshot

    for (const auto& map : maps.getMaps()) {
        for (Address addr = map.first; addr < map.second; addr += CHUNK_SIZE) {
            size_t currentReadSize = std::min(CHUNK_SIZE, (size_t)(map.second - addr));
            futures.emplace_back(threadPool_.enqueue([this, addr, currentReadSize, &snapshotMutex] {
                try {
                    SizedBytes data = memio_.read(addr, currentReadSize);
                    std::lock_guard<std::mutex> lock(snapshotMutex);
                    snapshotBlocks_.push_back({addr, data});
                } catch (...) {}
            }));
        }
    }

    for (auto& f : futures) {
        f.get();
    }

    std::sort(snapshotBlocks_.begin(), snapshotBlocks_.end(),
              [](const SnapshotBlock& a, const SnapshotBlock& b) {
                  return a.address < b.address;
              });
}

std::vector<ScanResult> MemScanner::filterSnapshot(const ScanParams& params) {
    std::vector<ScanResult> results;
    std::mutex resultMutex;
    std::vector<std::future<void>> futures;

    size_t typeSize = MedUtil::scanTypeToSize(params.type);
    if (typeSize == 0) typeSize = 1;
    const size_t CHUNK_SIZE = 64 * 1024; // offsets per parallel task

    for (const auto& block : snapshotBlocks_) {
        size_t blockSize = block.data.getSize();
        if (blockSize < typeSize) continue;
        size_t offsetCount = blockSize - typeSize + 1;

        for (size_t startOffset = 0; startOffset < offsetCount; startOffset += CHUNK_SIZE) {
            size_t endOffset = std::min(startOffset + CHUNK_SIZE, offsetCount);
            futures.emplace_back(threadPool_.enqueue(
                [this, block, startOffset, endOffset, typeSize, &params, &results, &resultMutex] {
                    size_t count = endOffset - startOffset;
                    try {
                        // Include typeSize - 1 extra bytes so matches spanning the
                        // sub-chunk boundary are still compared correctly.
                        SizedBytes currentData = memio_.read(block.address + startOffset, count + typeSize - 1);
                        const Byte* oldPtr = block.data.getBytes() + startOffset;
                        const Byte* newPtr = currentData.getBytes();

                        std::vector<ScanResult> localResults;

                        for (size_t k = 0; k < count; ++k) {
                            size_t offset = startOffset + k;
                            Address currentAddr = block.address + offset;

                            // Fast scan check
                            if (params.fastScan && (currentAddr % typeSize != 0)) continue;

                            // Last digits check
                            if (!params.lastDigits.empty()) {
                                bool match = false;
                                for (int digit : params.lastDigits) {
                                    if (currentAddr % 16 == (Address)digit) {
                                        match = true;
                                        break;
                                    }
                                }
                                if (!match) continue;
                            }

                            if (MemOperator::compare(newPtr + k, oldPtr + k, params.type, params.op)) {
                                SizedBytes newData(newPtr + k, typeSize);
                                localResults.push_back({currentAddr, params.type, newData, newData});
                            }
                        }

                        if (!localResults.empty()) {
                            std::lock_guard<std::mutex> lock(resultMutex);
                            results.insert(results.end(), localResults.begin(), localResults.end());
                        }
                    } catch (...) {}
                }));
        }
    }

    for (auto& f : futures) {
        f.get();
    }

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

void MemScanner::setIncludeFileBackedInScope(bool enabled) {
    includeFileBackedInScope_ = enabled;
}

void MemScanner::scanMap(const AddressPair& map, const ScanParams& params, std::vector<ScanResult>& results,
                         std::mutex& resultMutex, std::vector<std::future<void>>& futures) {
    const size_t CHUNK_SIZE = 256 * 1024; // 256KB chunks for better throughput
    size_t typeSize = (params.type == ScanType::Custom) ? params.customScan.getFirstSize() : MedUtil::scanTypeToSize(params.type);
    if (typeSize == 0) typeSize = 1;
    size_t totalSize = (params.type == ScanType::Custom) ? params.customScan.getSize() : params.operands.getTotalSize();
    if (totalSize == 0) return;

    for (Address addr = map.first; addr < map.second; addr += CHUNK_SIZE) {
        size_t currentChunkSize = std::min(CHUNK_SIZE, (size_t)(map.second - addr));
        // To handle cross-boundary matches, we need to read slightly more than CHUNK_SIZE
        // if there's more data in the map.
        size_t readSize = currentChunkSize;
        if (currentChunkSize + totalSize - 1 <= (size_t)(map.second - addr)) {
            readSize += totalSize - 1;
        }

        futures.emplace_back(threadPool_.enqueue(
            [this, addr, readSize, typeSize, totalSize, &params, &results, &resultMutex] {
                try {
                    SizedBytes page = memio_.read(addr, readSize);
                    if (page.getSize() < totalSize) return;
                    const Byte* pageData = page.getBytes();
                    size_t limit = page.getSize() - totalSize;

                    std::vector<ScanResult> localResults;

                    for (size_t offset = 0; offset <= limit; ++offset) {
                        Address currentAddr = addr + offset;

                        // Fast scan check
                        if (params.fastScan && (currentAddr % typeSize != 0)) continue;

                        // Last digits check
                        if (!params.lastDigits.empty()) {
                            bool matchDigit = false;
                            for (int digit : params.lastDigits) {
                                if (currentAddr % 16 == (Address)digit) {
                                    matchDigit = true;
                                    break;
                                }
                            }
                            if (!matchDigit) continue;
                        }

                        bool match = false;
                        if (params.type == ScanType::Custom) {
                            match = params.customScan.match(pageData + offset);
                        } else {
                            match = MemOperator::compare(pageData + offset, params.type, params.operands, params.op);
                        }

                        if (match) {
                            SizedBytes data(pageData + offset, totalSize);
                            localResults.push_back({currentAddr, params.type, data, data});
                        }
                    }

                    if (!localResults.empty()) {
                        std::lock_guard<std::mutex> lock(resultMutex);
                        results.insert(results.end(), localResults.begin(), localResults.end());
                    }
                } catch (...) {
                }
            }));
    }
}
