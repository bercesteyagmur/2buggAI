#include "Utf8.h"

namespace {

bool isContinuation(unsigned char c) { return (c & 0xC0) == 0x80; }

// Length of the valid UTF-8 sequence starting at s[i], 0 if it is invalid.
size_t sequenceLength(const std::string& s, size_t i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) return 1;

    size_t len = 0;
    unsigned int cp = 0;
    if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; }
    else return 0;   // continuation byte, 0xC0/0xC1 (overlong) or > 0xF4

    if (i + len > s.size()) return 0;
    for (size_t k = 1; k < len; ++k) {
        const auto b = static_cast<unsigned char>(s[i + k]);
        if (!isContinuation(b)) return 0;
        cp = (cp << 6) | (b & 0x3F);
    }
    if (len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return 0;   // overlong / surrogate
    if (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return 0;
    return len;
}

} // namespace

std::string utf8_safe_truncate(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    // s[cut] is the first byte that is dropped: if it continues a character, the
    // character started before the cut and must be dropped as well
    while (cut > 0 && isContinuation(static_cast<unsigned char>(s[cut]))) --cut;
    return s.substr(0, cut);
}

std::string utf8_safe_tail(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t start = s.size() - maxBytes;
    while (start < s.size() && isContinuation(static_cast<unsigned char>(s[start]))) ++start;
    return s.substr(start);
}

std::string utf8_head_tail(const std::string& s, size_t maxBytes, const std::string& marker) {
    if (s.size() <= maxBytes) return s;
    return utf8_safe_truncate(s, maxBytes / 2) + marker + utf8_safe_tail(s, maxBytes / 2);
}

bool utf8_valid(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const size_t len = sequenceLength(s, i);
        if (len == 0) return false;
        i += len;
    }
    return true;
}

std::string utf8_sanitize(const std::string& s) {
    if (utf8_valid(s)) return s;
    static const std::string replacement = "\xEF\xBF\xBD";   // U+FFFD
    std::string out;
    out.reserve(s.size() + 16);
    for (size_t i = 0; i < s.size();) {
        const size_t len = sequenceLength(s, i);
        if (len == 0) {
            out += replacement;
            ++i;
        } else {
            out.append(s, i, len);
            i += len;
        }
    }
    return out;
}
