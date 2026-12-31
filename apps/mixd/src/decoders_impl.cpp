// Implementation unit for the vendored decoders. Built without the project's warning flags.

#include "audio_decoders.hpp"

#include <cstring>
#include <string>

#define DR_WAV_IMPLEMENTATION
#define DR_WAV_NO_STDIO
#include "dr_wav.h"
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#include "dr_flac.h"
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "dr_mp3.h"
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#include "stb_vorbis.c"
#undef L
#undef C
#undef R

namespace dc::mixd {

namespace {

bool tooLong(std::uint64_t frames, double rate, double maxSeconds, std::string* error) {
    if (rate <= 0 || static_cast<double>(frames) / rate <= maxSeconds) return false;
    if (error) *error = "longer than " + std::to_string(static_cast<int>(maxSeconds / 60)) + " minutes";
    return true;
}

bool finish(RawAudio& out, int channels, double rate, std::uint64_t framesRead, std::string* error) {
    if (channels <= 0 || rate <= 0 || framesRead == 0) {
        if (error) *error = "no audio in the file";
        return false;
    }
    out.channels = channels;
    out.sampleRate = rate;
    out.samples.resize(static_cast<std::size_t>(framesRead) * static_cast<std::size_t>(channels));
    return true;
}

bool decodeWav(const std::uint8_t* data, std::size_t size, RawAudio& out, double maxSeconds, std::string* error) {
    drwav wav;
    if (!drwav_init_memory(&wav, data, size, nullptr)) {
        if (error) *error = "unsupported WAV file";
        return false;
    }
    bool ok = false;
    if (!tooLong(wav.totalPCMFrameCount, wav.sampleRate, maxSeconds, error)) {
        out.samples.resize(static_cast<std::size_t>(wav.totalPCMFrameCount) * wav.channels);
        const auto n = drwav_read_pcm_frames_f32(&wav, wav.totalPCMFrameCount, out.samples.data());
        ok = finish(out, wav.channels, wav.sampleRate, n, error);
    }
    drwav_uninit(&wav);
    return ok;
}

bool decodeFlac(const std::uint8_t* data, std::size_t size, RawAudio& out, double maxSeconds, std::string* error) {
    drflac* flac = drflac_open_memory(data, size, nullptr);
    if (!flac) {
        if (error) *error = "unsupported FLAC file";
        return false;
    }
    bool ok = false;
    if (!tooLong(flac->totalPCMFrameCount, flac->sampleRate, maxSeconds, error)) {
        out.samples.resize(static_cast<std::size_t>(flac->totalPCMFrameCount) * flac->channels);
        const auto n = drflac_read_pcm_frames_f32(flac, flac->totalPCMFrameCount, out.samples.data());
        ok = finish(out, flac->channels, flac->sampleRate, n, error);
    }
    drflac_close(flac);
    return ok;
}

bool decodeMp3(const std::uint8_t* data, std::size_t size, RawAudio& out, double maxSeconds, std::string* error) {
    drmp3 mp3;
    if (!drmp3_init_memory(&mp3, data, size, nullptr)) {
        if (error) *error = "unsupported file format (WAV, FLAC, MP3 or Ogg Vorbis)";
        return false;
    }
    bool ok = false;
    const auto total = drmp3_get_pcm_frame_count(&mp3); // walks the file, leaves the decoder at the start
    if (total == 0) {
        if (error) *error = "unsupported file format (WAV, FLAC, MP3 or Ogg Vorbis)";
    } else if (!tooLong(total, mp3.sampleRate, maxSeconds, error)) {
        out.samples.resize(static_cast<std::size_t>(total) * mp3.channels);
        const auto n = drmp3_read_pcm_frames_f32(&mp3, total, out.samples.data());
        ok = finish(out, static_cast<int>(mp3.channels), mp3.sampleRate, n, error);
    }
    drmp3_uninit(&mp3);
    return ok;
}

bool decodeVorbis(const std::uint8_t* data, std::size_t size, RawAudio& out, double maxSeconds, std::string* error) {
    int err = 0;
    stb_vorbis* v = stb_vorbis_open_memory(data, static_cast<int>(size), &err, nullptr);
    if (!v) {
        if (error) *error = "unsupported Ogg file (only Vorbis)";
        return false;
    }
    const stb_vorbis_info info = stb_vorbis_get_info(v);
    const unsigned total = stb_vorbis_stream_length_in_samples(v);
    bool ok = false;
    if (!tooLong(total, info.sample_rate, maxSeconds, error)) {
        out.samples.resize(static_cast<std::size_t>(total) * static_cast<std::size_t>(info.channels));
        std::size_t done = 0;
        while (done < total) {
            const int n = stb_vorbis_get_samples_float_interleaved(
                v, info.channels, out.samples.data() + done * static_cast<std::size_t>(info.channels),
                static_cast<int>((total - done) * static_cast<std::size_t>(info.channels)));
            if (n <= 0) break;
            done += static_cast<std::size_t>(n);
        }
        ok = finish(out, info.channels, info.sample_rate, done, error);
    }
    stb_vorbis_close(v);
    return ok;
}

} // namespace

// --- streaming ------------------------------------------------------------------------------------

namespace {

struct Cursor {
    StreamBytes bytes;
    std::uint64_t pos = 0;
    bool failed = false;

    std::size_t read(void* out, std::size_t n) {
        if (failed) return 0;
        const long long got = bytes.read(pos, out, n);
        if (got < 0) {
            failed = true;
            return 0;
        }
        pos += static_cast<std::uint64_t>(got);
        return static_cast<std::size_t>(got);
    }
    bool seek(long long offset, int origin) { // 0 = set, 1 = current, 2 = end
        long long base = origin == 0 ? 0 : origin == 1 ? static_cast<long long>(pos) : static_cast<long long>(bytes.size);
        const long long to = base + offset;
        if (to < 0 || static_cast<std::uint64_t>(to) > bytes.size) return false;
        pos = static_cast<std::uint64_t>(to);
        return true;
    }
};

class Mp3Stream final : public StreamDecoder {
public:
    explicit Mp3Stream(StreamBytes b) { cur_.bytes = std::move(b); }
    ~Mp3Stream() override {
        if (open_) drmp3_uninit(&mp3_);
    }
    bool open(bool countFrames, std::string* error) {
        open_ = drmp3_init(&mp3_, onRead, onSeek, onTell, nullptr, this, nullptr) != 0;
        if (!open_ || mp3_.channels == 0) {
            if (error) *error = cur_.failed ? "read error" : "unsupported file format";
            return false;
        }
        channels_ = static_cast<int>(mp3_.channels);
        sampleRate_ = mp3_.sampleRate;
        if (countFrames) totalFrames_ = drmp3_get_pcm_frame_count(&mp3_);
        return true;
    }
    std::size_t read(float* out, std::size_t frames) override {
        const auto n = static_cast<std::size_t>(drmp3_read_pcm_frames_f32(&mp3_, frames, out));
        if (n == 0 && cur_.failed) fail();
        return n;
    }
    bool seek(std::uint64_t frame) override {
        if (drmp3_seek_to_pcm_frame(&mp3_, frame)) return true;
        if (cur_.failed) fail();
        return false;
    }

private:
    void fail() {
        failed_ = true;
        error_ = "read error";
    }
    static size_t onRead(void* u, void* out, size_t n) { return static_cast<Mp3Stream*>(u)->cur_.read(out, n); }
    static drmp3_bool32 onSeek(void* u, int offset, drmp3_seek_origin o) {
        return static_cast<Mp3Stream*>(u)->cur_.seek(offset, o == DRMP3_SEEK_SET ? 0 : o == DRMP3_SEEK_CUR ? 1 : 2);
    }
    static drmp3_bool32 onTell(void* u, drmp3_int64* c) {
        *c = static_cast<drmp3_int64>(static_cast<Mp3Stream*>(u)->cur_.pos);
        return 1;
    }
    Cursor cur_;
    drmp3 mp3_{};
    bool open_ = false;
};

class FlacStream final : public StreamDecoder {
public:
    explicit FlacStream(StreamBytes b) { cur_.bytes = std::move(b); }
    ~FlacStream() override {
        if (flac_) drflac_close(flac_);
    }
    bool open(std::string* error) {
        flac_ = drflac_open(onRead, onSeek, onTell, this, nullptr);
        if (!flac_) {
            if (error) *error = cur_.failed ? "read error" : "unsupported FLAC file";
            return false;
        }
        channels_ = flac_->channels;
        sampleRate_ = flac_->sampleRate;
        totalFrames_ = flac_->totalPCMFrameCount;
        return true;
    }
    std::size_t read(float* out, std::size_t frames) override {
        const auto n = static_cast<std::size_t>(drflac_read_pcm_frames_f32(flac_, frames, out));
        if (n == 0 && cur_.failed) {
            failed_ = true;
            error_ = "read error";
        }
        return n;
    }
    bool seek(std::uint64_t frame) override { return drflac_seek_to_pcm_frame(flac_, frame) != 0; }

private:
    static size_t onRead(void* u, void* out, size_t n) { return static_cast<FlacStream*>(u)->cur_.read(out, n); }
    static drflac_bool32 onSeek(void* u, int offset, drflac_seek_origin o) {
        return static_cast<FlacStream*>(u)->cur_.seek(offset, o == DRFLAC_SEEK_SET ? 0 : o == DRFLAC_SEEK_CUR ? 1 : 2);
    }
    static drflac_bool32 onTell(void* u, drflac_int64* c) {
        *c = static_cast<drflac_int64>(static_cast<FlacStream*>(u)->cur_.pos);
        return 1;
    }
    Cursor cur_;
    drflac* flac_ = nullptr;
};

class WavStream final : public StreamDecoder {
public:
    explicit WavStream(StreamBytes b) { cur_.bytes = std::move(b); }
    ~WavStream() override {
        if (open_) drwav_uninit(&wav_);
    }
    bool open(std::string* error) {
        open_ = drwav_init(&wav_, onRead, onSeek, onTell, this, nullptr) != 0;
        if (!open_) {
            if (error) *error = cur_.failed ? "read error" : "unsupported WAV file";
            return false;
        }
        channels_ = wav_.channels;
        sampleRate_ = wav_.sampleRate;
        totalFrames_ = wav_.totalPCMFrameCount;
        return true;
    }
    std::size_t read(float* out, std::size_t frames) override {
        const auto n = static_cast<std::size_t>(drwav_read_pcm_frames_f32(&wav_, frames, out));
        if (n == 0 && cur_.failed) {
            failed_ = true;
            error_ = "read error";
        }
        return n;
    }
    bool seek(std::uint64_t frame) override { return drwav_seek_to_pcm_frame(&wav_, frame) != 0; }

private:
    static size_t onRead(void* u, void* out, size_t n) { return static_cast<WavStream*>(u)->cur_.read(out, n); }
    static drwav_bool32 onSeek(void* u, int offset, drwav_seek_origin o) {
        return static_cast<WavStream*>(u)->cur_.seek(offset, o == DRWAV_SEEK_SET ? 0 : o == DRWAV_SEEK_CUR ? 1 : 2);
    }
    static drwav_bool32 onTell(void* u, drwav_int64* c) {
        *c = static_cast<drwav_int64>(static_cast<WavStream*>(u)->cur_.pos);
        return 1;
    }
    Cursor cur_;
    drwav wav_{};
    bool open_ = false;
};

class VorbisStream final : public StreamDecoder {
public:
    explicit VorbisStream(std::shared_ptr<const std::string> d) : data_(std::move(d)) {}
    ~VorbisStream() override {
        if (v_) stb_vorbis_close(v_);
    }
    bool open(std::string* error) {
        int err = 0;
        v_ = stb_vorbis_open_memory(reinterpret_cast<const unsigned char*>(data_->data()), static_cast<int>(data_->size()),
                                    &err, nullptr);
        if (!v_) {
            if (error) *error = "unsupported Ogg file (only Vorbis)";
            return false;
        }
        const stb_vorbis_info info = stb_vorbis_get_info(v_);
        channels_ = info.channels;
        sampleRate_ = info.sample_rate;
        totalFrames_ = stb_vorbis_stream_length_in_samples(v_);
        return true;
    }
    std::size_t read(float* out, std::size_t frames) override {
        const int n = stb_vorbis_get_samples_float_interleaved(v_, channels_, out, static_cast<int>(frames) * channels_);
        return n > 0 ? static_cast<std::size_t>(n) : 0;
    }
    bool seek(std::uint64_t frame) override { return stb_vorbis_seek(v_, static_cast<unsigned>(frame)) != 0; }

private:
    std::shared_ptr<const std::string> data_;
    stb_vorbis* v_ = nullptr;
};

} // namespace

std::unique_ptr<StreamDecoder> openStreamDecoder(StreamBytes bytes, bool countFrames, std::string* error) {
    char sig[4] = {};
    if (bytes.read(0, sig, 4) != 4) {
        if (error) *error = "cannot read the file";
        return nullptr;
    }
    auto is = [&](const char* s) { return std::memcmp(sig, s, 4) == 0; };
    if (is("RIFF") || is("RF64") || is("riff")) {
        auto d = std::make_unique<WavStream>(std::move(bytes));
        if (!d->open(error)) return nullptr;
        return d;
    }
    if (is("fLaC")) {
        auto d = std::make_unique<FlacStream>(std::move(bytes));
        if (!d->open(error)) return nullptr;
        return d;
    }
    if (is("OggS")) {
        if (error) *error = "Ogg needs the whole file in memory";
        return nullptr;
    }
    auto d = std::make_unique<Mp3Stream>(std::move(bytes));
    if (!d->open(countFrames, error)) return nullptr;
    return d;
}

std::unique_ptr<StreamDecoder> openVorbisMemory(std::shared_ptr<const std::string> oggData, std::string* error) {
    auto d = std::make_unique<VorbisStream>(std::move(oggData));
    if (!d->open(error)) return nullptr;
    return d;
}

bool decodeAudioMemory(const std::uint8_t* data, std::size_t size, RawAudio& out, double maxSeconds, std::string* error) {
    auto sig = [&](const char* s) { return size >= 4 && std::memcmp(data, s, 4) == 0; };
    if (sig("RIFF") || sig("RF64") || sig("riff")) return decodeWav(data, size, out, maxSeconds, error);
    if (sig("fLaC")) return decodeFlac(data, size, out, maxSeconds, error);
    if (sig("OggS")) return decodeVorbis(data, size, out, maxSeconds, error);
    return decodeMp3(data, size, out, maxSeconds, error);
}

} // namespace dc::mixd
