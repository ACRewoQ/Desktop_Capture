#pragma once

// Media Foundation (Windows) as a StreamDecoder for the formats the vendored decoders do not read
// (AAC / M4A / ALAC / WMA ...). The bytes come from a ByteSource (a local file or Range reads from the
// media client) through an IMFByteStream of our own, so nothing goes through WinINet or its disk
// cache. Elsewhere it only reports that the format is not supported.

#include "audio_decoders.hpp"

#include "dc/mediaclient/byte_source.hpp"

#include <memory>
#include <string>

namespace dc::mixd {

// ext: the file's extension in lower case, the hint Media Foundation picks the container by.
std::unique_ptr<StreamDecoder> openMfDecoder(std::shared_ptr<mediaclient::ByteSource> source, const std::string& ext,
                                             std::string* error);

} // namespace dc::mixd
