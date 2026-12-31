#include "dc/mediaclient/mf_byte_stream.hpp"

#include <mfapi.h>
#include <mferror.h>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace dc::mediaclient {

namespace {

std::string hrText(const char* what, HRESULT hr) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
    return buf;
}

class ByteStream final : public IMFByteStream {
public:
    explicit ByteStream(std::shared_ptr<ByteSource> source) : source_(std::move(source)) {}

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFByteStream)) {
            *ppv = static_cast<IMFByteStream*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    // IMFByteStream
    STDMETHODIMP GetCapabilities(DWORD* caps) override {
        if (!caps) return E_POINTER;
        *caps = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE;
        return S_OK;
    }
    STDMETHODIMP GetLength(QWORD* length) override {
        if (!length) return E_POINTER;
        *length = source_->size();
        return S_OK;
    }
    STDMETHODIMP SetLength(QWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetCurrentPosition(QWORD* pos) override {
        if (!pos) return E_POINTER;
        std::lock_guard lock(mutex_);
        *pos = position_;
        return S_OK;
    }
    STDMETHODIMP SetCurrentPosition(QWORD pos) override {
        std::lock_guard lock(mutex_);
        position_ = pos;
        return S_OK;
    }
    STDMETHODIMP IsEndOfStream(BOOL* end) override {
        if (!end) return E_POINTER;
        std::lock_guard lock(mutex_);
        *end = position_ >= source_->size() ? TRUE : FALSE;
        return S_OK;
    }
    STDMETHODIMP Read(BYTE* pb, ULONG cb, ULONG* read) override {
        if (!pb || !read) return E_POINTER;
        std::lock_guard lock(mutex_);
        return readLocked(pb, cb, read);
    }
    // Done at once; the result goes to the callback through Media Foundation's work queue.
    STDMETHODIMP BeginRead(BYTE* pb, ULONG cb, IMFAsyncCallback* callback, IUnknown* state) override {
        if (!pb || !callback) return E_POINTER;
        auto* op = new ReadOp();
        {
            std::lock_guard lock(mutex_);
            op->hr = readLocked(pb, cb, &op->read);
        }
        IMFAsyncResult* result = nullptr;
        HRESULT hr = MFCreateAsyncResult(op, callback, state, &result);
        op->Release();
        if (FAILED(hr)) return hr;
        result->SetStatus(op->hr);
        hr = MFInvokeCallback(result);
        result->Release();
        return hr;
    }
    STDMETHODIMP EndRead(IMFAsyncResult* result, ULONG* read) override {
        if (!result || !read) return E_POINTER;
        IUnknown* obj = nullptr;
        HRESULT hr = result->GetObject(&obj);
        if (FAILED(hr)) return hr;
        *read = static_cast<ReadOp*>(obj)->read;
        obj->Release();
        return result->GetStatus();
    }
    STDMETHODIMP Write(const BYTE*, ULONG, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP BeginWrite(const BYTE*, ULONG, IMFAsyncCallback*, IUnknown*) override { return E_NOTIMPL; }
    STDMETHODIMP EndWrite(IMFAsyncResult*, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP Seek(MFBYTESTREAM_SEEK_ORIGIN origin, LONGLONG offset, DWORD, QWORD* current) override {
        std::lock_guard lock(mutex_);
        LONGLONG base = origin == msoCurrent ? static_cast<LONGLONG>(position_) : 0;
        const LONGLONG target = base + offset;
        if (target < 0) return E_INVALIDARG;
        position_ = static_cast<QWORD>(target);
        if (current) *current = position_;
        return S_OK;
    }
    STDMETHODIMP Flush() override { return S_OK; }
    STDMETHODIMP Close() override {
        source_->cancel();
        return S_OK;
    }

private:
    // the object behind an asynchronous read's result
    struct ReadOp final : public IUnknown {
        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown)) {
                *ppv = this;
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
        STDMETHODIMP_(ULONG) Release() override {
            const ULONG n = --refs;
            if (n == 0) delete this;
            return n;
        }
        std::atomic<ULONG> refs{1};
        HRESULT hr = S_OK;
        ULONG read = 0;
    };

    HRESULT readLocked(BYTE* pb, ULONG cb, ULONG* read) {
        *read = 0;
        while (*read < cb) {
            const long long n = source_->read(position_, pb + *read, cb - *read);
            if (n < 0) return MF_E_NET_READ;
            if (n == 0) break;
            *read += static_cast<ULONG>(n);
            position_ += static_cast<QWORD>(n);
        }
        return S_OK;
    }

    std::atomic<ULONG> refs_{1};
    std::shared_ptr<ByteSource> source_;
    std::mutex mutex_;
    QWORD position_ = 0;
};

} // namespace

IMFByteStream* createMfByteStream(std::shared_ptr<ByteSource> source) { return new ByteStream(std::move(source)); }

IMFMediaSource* createMfMediaSource(IMFByteStream* stream, const std::wstring& nameHint, std::string* error) {
    IMFSourceResolver* resolver = nullptr;
    HRESULT hr = MFCreateSourceResolver(&resolver);
    if (FAILED(hr)) {
        if (error) *error = hrText("MFCreateSourceResolver", hr);
        return nullptr;
    }
    MF_OBJECT_TYPE type = MF_OBJECT_INVALID;
    IUnknown* obj = nullptr;
    hr = resolver->CreateObjectFromByteStream(stream, nameHint.c_str(),
                                              MF_RESOLUTION_MEDIASOURCE | MF_RESOLUTION_CONTENT_DOES_NOT_HAVE_TO_MATCH_EXTENSION_OR_MIME_TYPE,
                                              nullptr, &type, &obj);
    resolver->Release();
    if (FAILED(hr) || !obj) {
        if (error) *error = hr == MF_E_UNSUPPORTED_BYTESTREAM_TYPE ? std::string("unsupported format")
                                                                    : hrText("opening the media", hr);
        return nullptr;
    }
    IMFMediaSource* source = nullptr;
    hr = obj->QueryInterface(__uuidof(IMFMediaSource), reinterpret_cast<void**>(&source));
    obj->Release();
    if (FAILED(hr)) {
        if (error) *error = hrText("IMFMediaSource", hr);
        return nullptr;
    }
    return source;
}

} // namespace dc::mediaclient
