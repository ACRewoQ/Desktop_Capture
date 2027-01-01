#pragma once

// Windows only: a ByteSource as an IMFByteStream, so Media Foundation reads server files through our
// own Range requests (memory only) and never through its http scheme handler, which keeps a copy in
// the WinINet cache on the disk. Also used for local files and whole files held in memory.

#ifdef _WIN32

#include "dc/mediaclient/byte_source.hpp"

#include <mfidl.h>
#include <mfobjects.h>

#include <memory>
#include <string>

namespace dc::mediaclient {

// A new byte stream (reference count 1; the caller releases it). Reads block the calling thread;
// BeginRead completes before it returns. cancel() on the source makes pending and later reads fail.
IMFByteStream* createMfByteStream(std::shared_ptr<ByteSource> source);

// Opens an IMFMediaSource from the byte stream; `nameHint` ("x.m4a") picks the container. Needs
// MFStartup. Returns null with error set.
IMFMediaSource* createMfMediaSource(IMFByteStream* stream, const std::wstring& nameHint, std::string* error);

} // namespace dc::mediaclient

#endif
