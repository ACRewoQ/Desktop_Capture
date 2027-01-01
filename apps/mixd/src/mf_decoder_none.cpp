#include "mf_decoder.hpp"

namespace dc::mixd {

std::unique_ptr<StreamDecoder> openMfDecoder(std::shared_ptr<mediaclient::ByteSource>, const std::string& ext,
                                             std::string* error) {
    if (error) *error = "unsupported format (" + ext + ") on this system";
    return nullptr;
}

} // namespace dc::mixd
