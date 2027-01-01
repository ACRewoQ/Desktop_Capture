// Media Foundation as a StreamDecoder (Windows): AAC / M4A / ALAC / WMA and whatever else the system
// has decoders for, read through our own IMFByteStream (no WinINet, no disk cache).

#include "mf_decoder.hpp"

#include "dc/mediaclient/mf_byte_stream.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <objbase.h>

#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

namespace dc::mixd {

namespace {

std::string hrText(const char* what, HRESULT hr) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
    return buf;
}

template <class T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

constexpr DWORD kAudio = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);

class MfDecoder final : public StreamDecoder {
public:
    ~MfDecoder() override {
        release(reader_);
        if (source_) source_->Shutdown();
        release(source_);
        if (stream_) stream_->Close();
        release(stream_);
        if (mfStarted_) MFShutdown();
        if (comStarted_) CoUninitialize();
    }

    bool open(std::shared_ptr<mediaclient::ByteSource> bytes, const std::string& ext, std::string* error) {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comStarted_ = SUCCEEDED(co); // S_FALSE (already) is balanced too; RPC_E_CHANGED_MODE is not
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) return fail(error, hrText("MFStartup", hr));
        mfStarted_ = true;

        stream_ = mediaclient::createMfByteStream(std::move(bytes));
        std::wstring hint = L"stream.";
        for (char c : ext) hint.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
        std::string err;
        source_ = mediaclient::createMfMediaSource(stream_, hint, &err);
        if (!source_) return fail(error, err);

        hr = MFCreateSourceReaderFromMediaSource(source_, nullptr, &reader_);
        if (FAILED(hr)) return fail(error, hrText("MFCreateSourceReaderFromMediaSource", hr));
        reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        hr = reader_->SetStreamSelection(kAudio, TRUE);
        if (FAILED(hr)) return fail(error, "no audio in the file");

        IMFMediaType* want = nullptr;
        MFCreateMediaType(&want);
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        hr = reader_->SetCurrentMediaType(kAudio, nullptr, want);
        release(want);
        if (FAILED(hr)) return fail(error, hrText("decoding to float", hr));

        IMFMediaType* cur = nullptr;
        hr = reader_->GetCurrentMediaType(kAudio, &cur);
        if (FAILED(hr)) return fail(error, hrText("GetCurrentMediaType", hr));
        channels_ = static_cast<int>(MFGetAttributeUINT32(cur, MF_MT_AUDIO_NUM_CHANNELS, 0));
        sampleRate_ = MFGetAttributeUINT32(cur, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
        const UINT32 bits = MFGetAttributeUINT32(cur, MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
        release(cur);
        if (channels_ < 1 || channels_ > 8 || sampleRate_ < 8000 || sampleRate_ > 384000 || bits != 32)
            return fail(error, "unsupported audio layout");

        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(reader_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &var)) &&
            var.vt == VT_UI8)
            totalFrames_ = static_cast<std::uint64_t>(static_cast<double>(var.uhVal.QuadPart) * sampleRate_ / 1e7);
        PropVariantClear(&var);
        return true;
    }

    std::size_t read(float* out, std::size_t frames) override {
        std::size_t done = 0;
        const auto ch = static_cast<std::size_t>(channels_);
        while (done < frames && !failed_) {
            if (pendingPos_ < pending_.size()) {
                const std::size_t avail = (pending_.size() - pendingPos_) / ch;
                const std::size_t n = std::min(avail, frames - done);
                std::memcpy(out + done * ch, pending_.data() + pendingPos_, n * ch * sizeof(float));
                pendingPos_ += n * ch;
                done += n;
                continue;
            }
            if (ended_) break;
            if (!readSample()) break;
        }
        return done;
    }

    bool seek(std::uint64_t frame) override {
        PROPVARIANT var;
        PropVariantInit(&var);
        var.vt = VT_I8;
        var.hVal.QuadPart = static_cast<LONGLONG>(static_cast<double>(frame) * 1e7 / sampleRate_);
        const HRESULT hr = reader_->SetCurrentPosition(GUID_NULL, var);
        PropVariantClear(&var);
        pending_.clear();
        pendingPos_ = 0;
        ended_ = false;
        if (FAILED(hr)) {
            failed_ = true;
            error_ = hrText("seek", hr);
            return false;
        }
        // Media Foundation lands on a frame boundary before the target: drop up to it
        skipTo_ = frame;
        return true;
    }

private:
    bool fail(std::string* error, std::string text) {
        if (error) *error = std::move(text);
        return false;
    }

    bool readSample() {
        DWORD flags = 0;
        LONGLONG time = 0;
        IMFSample* sample = nullptr;
        const HRESULT hr = reader_->ReadSample(kAudio, 0, nullptr, &flags, &time, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
            release(sample);
            failed_ = true;
            error_ = hrText("reading the file", hr);
            return false;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) ended_ = true;
        if (!sample) return !ended_;
        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
            BYTE* data = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                const auto ch = static_cast<std::size_t>(channels_);
                std::size_t count = len / sizeof(float);
                count -= count % ch;
                const float* f = reinterpret_cast<const float*>(data);
                std::size_t skip = 0;
                if (skipTo_) {
                    const auto at = static_cast<std::uint64_t>(static_cast<double>(time) * sampleRate_ / 1e7);
                    if (at < *skipTo_) skip = std::min<std::size_t>(static_cast<std::size_t>(*skipTo_ - at), count / ch) * ch;
                    if (skip < count) skipTo_.reset();
                }
                pending_.assign(f + skip, f + count);
                pendingPos_ = 0;
                buf->Unlock();
            }
            buf->Release();
        }
        sample->Release();
        return true;
    }

    bool comStarted_ = false;
    bool mfStarted_ = false;
    IMFByteStream* stream_ = nullptr;
    IMFMediaSource* source_ = nullptr;
    IMFSourceReader* reader_ = nullptr;
    std::vector<float> pending_;
    std::size_t pendingPos_ = 0;
    bool ended_ = false;
    std::optional<std::uint64_t> skipTo_;
};

} // namespace

std::unique_ptr<StreamDecoder> openMfDecoder(std::shared_ptr<mediaclient::ByteSource> source, const std::string& ext,
                                             std::string* error) {
    auto d = std::make_unique<MfDecoder>();
    if (!d->open(std::move(source), ext, error)) return nullptr;
    return d;
}

} // namespace dc::mixd
