#pragma once

// Thin wrapper over the vendored single-file decoders (third_party/audio_decoders), so only
// decoders_impl.cpp sees their headers.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dc::mixd {

struct RawAudio {
    std::vector<float> samples; // interleaved, the file's own rate and channel count
    int channels = 0;
    double sampleRate = 0;
};

// Detects WAV / FLAC / Ogg Vorbis by their signature and tries MP3 otherwise.
bool decodeAudioMemory(const std::uint8_t* data, std::size_t size, RawAudio& out, double maxSeconds, std::string* error);

// Random access to the bytes of a file for the streaming decoders: read(offset, dst, n) returns the
// bytes read, 0 at the end, -1 on an error.
struct StreamBytes {
    std::function<long long(std::uint64_t offset, void* dst, std::size_t n)> read;
    std::uint64_t size = 0;
};

// Decodes as it goes (the BGM player): float frames at the file's own rate and channel count.
class StreamDecoder {
public:
    virtual ~StreamDecoder() = default;
    int channels() const { return channels_; }
    double sampleRate() const { return sampleRate_; }
    std::uint64_t totalFrames() const { return totalFrames_; } // 0 = not known (MP3 without walking the file)
    // Up to frames interleaved frames; 0 at the end or on an error (failed()).
    virtual std::size_t read(float* out, std::size_t frames) = 0;
    virtual bool seek(std::uint64_t frame) = 0;
    bool failed() const { return failed_; }
    const std::string& error() const { return error_; }

protected:
    int channels_ = 0;
    double sampleRate_ = 0;
    std::uint64_t totalFrames_ = 0;
    bool failed_ = false;
    std::string error_;
};

// WAV / FLAC by signature, MP3 otherwise (countFrames: walk an MP3 once for its length, cheap for
// local files only). Ogg Vorbis needs the whole file in memory: pass it as bytes of a memory buffer
// (oggData), the reader is then not used. Null with error when the format is not readable.
std::unique_ptr<StreamDecoder> openStreamDecoder(StreamBytes bytes, bool countFrames, std::string* error);
std::unique_ptr<StreamDecoder> openVorbisMemory(std::shared_ptr<const std::string> oggData, std::string* error);

} // namespace dc::mixd
