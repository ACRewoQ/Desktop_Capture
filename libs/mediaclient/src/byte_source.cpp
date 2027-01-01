#include "dc/mediaclient/byte_source.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>

namespace dc::mediaclient {

long long MemorySource::read(std::uint64_t offset, void* dst, std::size_t n) {
    if (offset >= data_->size()) return 0;
    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(n, data_->size() - offset));
    std::memcpy(dst, data_->data() + offset, take);
    return static_cast<long long>(take);
}

std::unique_ptr<ServerSource> ServerSource::open(const MediaClient& client, const ServerLocation& loc, Outcome* outcome) {
    std::uint64_t size = 0;
    auto o = client.fileSize(loc, size);
    if (outcome) *outcome = o;
    if (!o.ok()) return nullptr;
    return std::unique_ptr<ServerSource>(new ServerSource(client, loc, size));
}

const ServerSource::Chunk* ServerSource::chunk(std::uint64_t index) {
    for (auto it = chunks_.begin(); it != chunks_.end(); ++it)
        if (it->index == index) {
            chunks_.splice(chunks_.begin(), chunks_, it);
            return &chunks_.front();
        }
    while (chunks_.size() >= kChunksKept) chunks_.pop_back();
    Chunk c;
    c.index = index;
    const std::uint64_t start = index * kChunk;
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kChunk, size_ - start));
    if (!c.lease.grow(want)) {
        outcome_ = {Outcome::Kind::Error, 0, "memory limit reached"};
        error_ = outcome_.message;
        return nullptr;
    }
    // one retry: a single dropped connection should not end a song
    for (int attempt = 0; attempt < 2; ++attempt) {
        outcome_ = client_.fileRange(loc_, start, want, c.data, &cancel_);
        if (outcome_.ok() || outcome_.kind == Outcome::Kind::Cancelled || outcome_.kind == Outcome::Kind::NotFound) break;
    }
    if (!outcome_.ok()) {
        error_ = outcome_.message;
        return nullptr;
    }
    if (c.data.size() != want) {
        outcome_ = {Outcome::Kind::Error, 206, "short read from the server"};
        error_ = outcome_.message;
        return nullptr;
    }
    chunks_.push_front(std::move(c));
    return &chunks_.front();
}

long long ServerSource::read(std::uint64_t offset, void* dst, std::size_t n) {
    std::size_t done = 0;
    auto* out = static_cast<char*>(dst);
    while (done < n && offset + done < size_) {
        const std::uint64_t pos = offset + done;
        const Chunk* c = chunk(pos / kChunk);
        if (!c) return done > 0 ? static_cast<long long>(done) : -1;
        const std::size_t in = static_cast<std::size_t>(pos % kChunk);
        const std::size_t take = std::min(n - done, c->data.size() - in);
        std::memcpy(out + done, c->data.data() + in, take);
        done += take;
    }
    return static_cast<long long>(done);
}

std::unique_ptr<FileSource> FileSource::open(const std::string& utf8Path, std::string* error) {
    namespace fs = std::filesystem;
#ifdef _WIN32
    const fs::path p(std::u8string(reinterpret_cast<const char8_t*>(utf8Path.data()), utf8Path.size()));
    std::FILE* f = _wfopen(p.c_str(), L"rb");
#else
    std::FILE* f = std::fopen(utf8Path.c_str(), "rb");
#endif
    if (!f) {
        if (error) *error = "cannot open the file";
        return nullptr;
    }
    std::error_code ec;
#ifdef _WIN32
    const auto size = fs::file_size(p, ec);
#else
    const auto size = fs::file_size(fs::path(utf8Path), ec);
#endif
    if (ec) {
        std::fclose(f);
        if (error) *error = "cannot read the file size";
        return nullptr;
    }
    return std::unique_ptr<FileSource>(new FileSource(f, size));
}

FileSource::~FileSource() {
    if (f_) std::fclose(f_);
}

long long FileSource::read(std::uint64_t offset, void* dst, std::size_t n) {
    if (offset >= size_) return 0;
#ifdef _WIN32
    if (_fseeki64(f_, static_cast<long long>(offset), SEEK_SET) != 0) {
#else
    if (fseeko(f_, static_cast<off_t>(offset), SEEK_SET) != 0) {
#endif
        error_ = "seek failed";
        return -1;
    }
    const std::size_t got = std::fread(dst, 1, n, f_);
    if (got == 0 && std::ferror(f_)) {
        error_ = "read failed";
        return -1;
    }
    return static_cast<long long>(got);
}

Outcome readWholeFile(const MediaClient& client, const ServerLocation& loc, std::uint64_t maxBytes, std::string& out,
                      MemoryLease& lease, const std::atomic<bool>* cancel) {
    out.clear();
    std::uint64_t size = 0;
    auto o = client.fileSize(loc, size, cancel);
    if (!o.ok()) return o;
    if (size > maxBytes) return {Outcome::Kind::Error, 0, "file too large (" + std::to_string(size / (1024 * 1024)) + " MB)"};
    if (!lease.grow(size)) return {Outcome::Kind::Error, 0, "memory limit reached"};
    out.reserve(static_cast<std::size_t>(size));
    constexpr std::size_t kPiece = 1024 * 1024;
    std::string piece;
    while (out.size() < size) {
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kPiece, size - out.size()));
        o = client.fileRange(loc, out.size(), want, piece, cancel);
        if (!o.ok()) {
            out.clear();
            out.shrink_to_fit();
            lease.reset();
            return o;
        }
        if (piece.empty()) break;
        out += piece;
    }
    if (out.size() != size) {
        out.clear();
        lease.reset();
        return {Outcome::Kind::Error, 206, "short read from the server"};
    }
    return {};
}

} // namespace dc::mediaclient
