#include "minitest.h"

#include "Utf8.h"

#include <nlohmann/json.hpp>

#include <string>

TEST_CASE("utf8: truncation never cuts a multi-byte character") {
    // 1-, 2-, 3- and 4-byte characters, box drawing as in the tool's own banners
    const std::string text = "a╔═Ä€😀b══║ÖÜ\n";
    REQUIRE(utf8_valid(text));
    for (size_t max = 0; max <= text.size() + 1; ++max) {
        const std::string cut = utf8_safe_truncate(text, max);
        CHECK(cut.size() <= max);
        CHECK(utf8_valid(cut));
        CHECK(text.compare(0, cut.size(), cut) == 0);
        // what made the old code crash: dump a cut string followed by "\n"
        bool dumped = true;
        try { (void)nlohmann::json(cut + "\n...").dump(); } catch (...) { dumped = false; }
        CHECK(dumped);

        CHECK(utf8_valid(utf8_safe_tail(text, max)));
        CHECK(utf8_valid(utf8_head_tail(text, max)));
    }
    CHECK(utf8_safe_truncate(text, 1000) == text);
}

TEST_CASE("utf8: the report output of the redash crash (byte 500 inside a box character)") {
    std::string output(499, 'x');
    for (int i = 0; i < 400; ++i) output += "═";   // byte 499..: 3-byte characters
    // old limit(output, 1000): substr(0, 500) + "\n" -> invalid byte at index 500
    const std::string shortened = utf8_head_tail(output, 1000);
    CHECK(utf8_valid(shortened));
    bool dumped = true;
    try { (void)nlohmann::json({{"output", shortened}}).dump(2); } catch (...) { dumped = false; }
    CHECK(dumped);
}

TEST_CASE("utf8: sanitize replaces invalid sequences and keeps valid text") {
    CHECK(utf8_sanitize("Grüße ═") == "Grüße ═");
    const std::string latin1 = "Gr\xFC\xDF" "e";                 // ISO-8859-1 "Grüße"
    const std::string clean = utf8_sanitize(latin1);
    CHECK(utf8_valid(clean));
    CHECK(clean == "Gr\xEF\xBF\xBD\xEF\xBF\xBD" "e");
    CHECK(utf8_valid(utf8_sanitize("\xC0\xAF")));              // overlong
    CHECK(utf8_valid(utf8_sanitize("\xED\xA0\x80")));          // surrogate
    CHECK(utf8_valid(utf8_sanitize("abc\xE2\x95")));           // cut at the end
    CHECK(!utf8_valid("\x80"));
}
