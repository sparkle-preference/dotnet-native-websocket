#pragma once

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

// The *_w exports take UTF-16 (C#'s LPWStr), so no string depends on how the host marshals a
// narrow one: text goes out as UTF-8, and paths reach the file system without the ANSI code page.

inline std::string utf8(const char16_t* s) {
    std::string out;
    for (; s != nullptr && *s != 0; ++s) {
        char32_t c = *s;
        if (c >= 0xD800 && c < 0xDC00 && s[1] >= 0xDC00 && s[1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (*++s - 0xDC00);
        } else if (c >= 0xD800 && c < 0xE000) {
            c = 0xFFFD;  // an unpaired surrogate
        }

        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }

    return out;
}

inline std::filesystem::path wide_path(const char16_t* s) {
    return std::filesystem::path(std::u16string(s == nullptr ? u"" : s));
}

// caFile for a bundle path: its PEM text, which ixwebsocket takes in place of a name (mbedtls opens
// names through the ANSI code page); an unreadable file keeps its name, so the handshake fails.
inline std::string ca_file_option(const char16_t* path) {
    std::ifstream in(wide_path(path), std::ios::binary);
    if (!in) {
        return utf8(path);
    }

    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
