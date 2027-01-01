#pragma once

// Random-access bytes of a file, local or on the server, for decoders that read as they go (the BGM
// player, long videos). Server files are read with Range requests in 256 KiB chunks; a few chunks
// stay in memory (counted in MemoryBudget). Nothing is written to the disk.
//
// One thread uses a source at a time; cancel() may be called from any thread and makes pending and
// later reads fail quickly.

#include "dc/mediaclient/media_client.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <list>
#include <memory>
#include <string>
#include <vector>

namespace dc::mediaclient {

class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual std::uint64_t size() const = 0;
    // Reads up to n bytes at offset. Returns the bytes read (0 at the end); -1 on an error (error()).
    virtual long long read(std::uint64_t offset, void* dst, std::size_t n) = 0;
    virtual void cancel() {}
    const std::string& error() const { return error_; }
    const Outcome& outcome() const { return outcome_; }

protected:
    std::string error_;
    Outcome outcome_;
};

// A whole file held in memory (small files, and the short videos kept for looping).
class MemorySource final : public ByteSource {
public:
    MemorySource(std::shared_ptr<const std::string> data) : data_(std::move(data)) {}
    std::uint64_t size() const override { return data_->size(); }
    long long read(std::uint64_t offset, void* dst, std::size_t n) override;

private:
    std::shared_ptr<const std::string> data_;
};

class ServerSource final : public ByteSource {
public:
    static constexpr std::size_t kChunk = 256 * 1024;
    static constexpr std::size_t kChunksKept = 6;

    // Asks the size (HEAD). Null on failure, with the outcome in *outcome.
    static std::unique_ptr<ServerSource> open(const MediaClient& client, const ServerLocation& loc, Outcome* outcome);

    std::uint64_t size() const override { return size_; }
    long long read(std::uint64_t offset, void* dst, std::size_t n) override;
    void cancel() override { cancel_.store(true); }

private:
    ServerSource(const MediaClient& client, ServerLocation loc, std::uint64_t size)
        : client_(client), loc_(std::move(loc)), size_(size) {}
    struct Chunk {
        std::uint64_t index;
        std::string data;
        MemoryLease lease;
    };
    const Chunk* chunk(std::uint64_t index);

    MediaClient client_;
    ServerLocation loc_;
    std::uint64_t size_;
    std::list<Chunk> chunks_; // most recently used first
    std::atomic<bool> cancel_{false};
};

class FileSource final : public ByteSource {
public:
    // path: UTF-8. Null when it cannot be opened (error in *error).
    static std::unique_ptr<FileSource> open(const std::string& utf8Path, std::string* error);
    ~FileSource() override;
    std::uint64_t size() const override { return size_; }
    long long read(std::uint64_t offset, void* dst, std::size_t n) override;

private:
    FileSource(std::FILE* f, std::uint64_t size) : f_(f), size_(size) {}
    std::FILE* f_;
    std::uint64_t size_;
};

// Reads a whole server file into memory (up to maxBytes, counted in the budget through lease).
// Range requests of 1 MiB, so cancel is seen often.
Outcome readWholeFile(const MediaClient& client, const ServerLocation& loc, std::uint64_t maxBytes, std::string& out,
                      MemoryLease& lease, const std::atomic<bool>* cancel = nullptr);

} // namespace dc::mediaclient
