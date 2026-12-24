/*license*/
#pragma once
#include <format>
#include <string>
#include <string_view>

namespace ebm2llvm {
    // The inside of a c"..." constant: `\HH` is the only escape.
    inline std::string escape_bytes(std::string_view bytes) {
        std::string out;
        for (unsigned char c : bytes) {
            if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
                out += static_cast<char>(c);
            }
            else {
                out += std::format("\\{:02X}", c);
            }
        }
        return out;
    }
}  // namespace ebm2llvm
