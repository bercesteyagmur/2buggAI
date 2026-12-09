#ifndef INC_2BUGGAI_UTF8_H
#define INC_2BUGGAI_UTF8_H

#include <string>

// UTF-8 helpers. nlohmann::json throws type_error.316 on invalid UTF-8 when a string is
// dumped, so every text that ends up in a report goes through these functions:
//  - shortened text never ends in the middle of a multi-byte character
//  - output of other programs (any encoding, binary garbage) is made valid UTF-8

// At most maxBytes bytes of s, cut at a character boundary (never inside a multi-byte
// character). s itself is returned when it is short enough.
std::string utf8_safe_truncate(const std::string& s, size_t maxBytes);

// The last bytes of s (at most maxBytes), starting at a character boundary.
std::string utf8_safe_tail(const std::string& s, size_t maxBytes);

// First and last part of s with `marker` in between when s is longer than maxBytes;
// both cuts are at character boundaries.
std::string utf8_head_tail(const std::string& s, size_t maxBytes,
                           const std::string& marker = "\n...[truncated]...\n");

// s with every invalid UTF-8 sequence (stray continuation bytes, truncated or overlong
// sequences, surrogates, bytes > 0xF4) replaced by U+FFFD. Valid text is unchanged.
std::string utf8_sanitize(const std::string& s);

// true when s is valid UTF-8.
bool utf8_valid(const std::string& s);

#endif //INC_2BUGGAI_UTF8_H
