#pragma once
/*
 * disc_image_memory -- one disc image file held in host memory.
 *
 * Load() starts a background read of the whole file, once per path and process.
 * Read() serves the part that is already in; the caller falls back to the file
 * for the rest, so a read never waits for the background thread. Readers opened
 * later on the same path share the same bytes.
 */

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>

namespace PS1 {

struct DiscImageMemoryStats {
    uint64_t total_bytes;
    uint64_t loaded_bytes;
    uint64_t memory_reads;
    uint64_t file_reads;         /* served by the file, at any time */
    uint64_t file_reads_loaded;  /* ... after the image was complete: must stay 0 */
};

class DiscImageMemory {
public:
    /* Starts the background load; returns the existing image when there is one,
     * null when the memory cannot be had. */
    static std::shared_ptr<DiscImageMemory> Load(const std::string& path, uint64_t bytes) {
        std::lock_guard<std::mutex> lock(Mutex());
        auto& slot = Images()[path];
        if (slot) return slot;
        std::shared_ptr<DiscImageMemory> image(new DiscImageMemory);
        image->data_.reset(new (std::nothrow) uint8_t[bytes]);
        if (!image->data_) return nullptr;
        image->total_ = bytes;
        slot = image;
        std::thread([image, path] { image->Fill(path); }).detach();
        return image;
    }

    static std::shared_ptr<DiscImageMemory> Find(const std::string& path) {
        std::lock_guard<std::mutex> lock(Mutex());
        const auto it = Images().find(path);
        return it == Images().end() ? nullptr : it->second;
    }

    bool Read(uint64_t offset, void* out, size_t bytes) {
        const uint64_t loaded = loaded_.load(std::memory_order_acquire);
        if (offset + bytes > loaded) {
            file_reads_.fetch_add(1, std::memory_order_relaxed);
            if (loaded == total_) file_reads_loaded_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::memcpy(out, data_.get() + offset, bytes);
        memory_reads_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    /* Sum over every image of this process. */
    static DiscImageMemoryStats Stats() {
        std::lock_guard<std::mutex> lock(Mutex());
        DiscImageMemoryStats s{};
        for (const auto& entry : Images()) {
            if (!entry.second) continue;
            const DiscImageMemory& m = *entry.second;
            s.total_bytes += m.total_;
            s.loaded_bytes += m.loaded_.load();
            s.memory_reads += m.memory_reads_.load();
            s.file_reads += m.file_reads_.load();
            s.file_reads_loaded += m.file_reads_loaded_.load();
        }
        return s;
    }

private:
    DiscImageMemory() = default;

    void Fill(const std::string& path) {
        constexpr uint64_t kChunk = 4u << 20;
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return; /* the reader keeps using its own open file */
        for (uint64_t at = 0; at < total_;) {
            const size_t want = static_cast<size_t>(total_ - at < kChunk ? total_ - at : kChunk);
            const size_t got = std::fread(data_.get() + at, 1, want, f);
            at += got;
            loaded_.store(at, std::memory_order_release);
            if (got != want) break;
        }
        std::fclose(f);
    }

    static std::mutex& Mutex() { static std::mutex m; return m; }
    static std::unordered_map<std::string, std::shared_ptr<DiscImageMemory>>& Images() {
        static std::unordered_map<std::string, std::shared_ptr<DiscImageMemory>> images;
        return images;
    }

    std::unique_ptr<uint8_t[]> data_;
    uint64_t total_ = 0;
    std::atomic<uint64_t> loaded_{0};
    std::atomic<uint64_t> memory_reads_{0};
    std::atomic<uint64_t> file_reads_{0};
    std::atomic<uint64_t> file_reads_loaded_{0};
};

}  // namespace PS1
