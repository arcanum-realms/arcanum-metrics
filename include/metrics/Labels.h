#pragma once
// Prometheus label sets as slot labels: a validator for the renderer and a fixed-buffer builder for writers.
//
// A label set is `name="value"` pairs separated by single commas ("" is the empty set). Values carry only the
// escapes \\ \" \n and are UTF-8. The renderer prints a set verbatim between braces, so it has to be exactly that
// form: a set that is not is skipped there, never repaired. Nothing here allocates on the heap or throws.
#include "metrics/MetricsLayout.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace metrics {

inline constexpr size_t kMaxLabelPairs = 32;

[[nodiscard]] constexpr bool isValidLabelName(std::string_view n) noexcept {
    if (n.empty()) return false;
    for (size_t i = 0; i < n.size(); ++i) {
        const char c = n[i];
        const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!alpha && !(i > 0 && c >= '0' && c <= '9')) return false;
    }
    return !(n.size() >= 2 && n[0] == '_' && n[1] == '_');  // __ names are reserved for Prometheus itself
}

namespace detail {

// Length of the well-formed UTF-8 sequence starting at s[i] (1..4), or 0: overlong forms, surrogates,
// code points above U+10FFFF and truncated sequences are all invalid.
[[nodiscard]] constexpr size_t utf8SequenceLength(std::string_view s, size_t i) noexcept {
    const auto byteAt = [&](size_t k) noexcept { return static_cast<unsigned char>(s[k]); };
    const unsigned char b0 = byteAt(i);
    if (b0 < 0x80) return 1;
    size_t len;
    unsigned char lo = 0x80, hi = 0xBF;  // allowed range of the second byte
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        len = 2;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        len = 3;
        if (b0 == 0xE0) lo = 0xA0;       // below: overlong
        else if (b0 == 0xED) hi = 0x9F;  // above: U+D800..U+DFFF
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        len = 4;
        if (b0 == 0xF0) lo = 0x90;       // below: overlong
        else if (b0 == 0xF4) hi = 0x8F;  // above: > U+10FFFF
    } else {
        return 0;  // a continuation byte, 0xC0, 0xC1 or 0xF5..0xFF
    }
    if (i + len > s.size()) return 0;
    const unsigned char b1 = byteAt(i + 1);
    if (b1 < lo || b1 > hi) return 0;
    for (size_t k = 2; k < len; ++k) {
        const unsigned char b = byteAt(i + k);
        if (b < 0x80 || b > 0xBF) return 0;
    }
    return len;
}

}  // namespace detail

// `reserveLe`: the name le is refused (histogram bucket labels add their own).
[[nodiscard]] constexpr bool isValidLabelSet(std::string_view s, bool reserveLe) noexcept {
    if (s.empty()) return true;
    std::string_view names[kMaxLabelPairs]{};
    size_t count = 0;
    size_t i = 0;
    for (;;) {
        const size_t nameBegin = i;
        while (i < s.size() && s[i] != '=') ++i;
        if (i >= s.size()) return false;
        const std::string_view name = s.substr(nameBegin, i - nameBegin);
        if (!isValidLabelName(name) || (reserveLe && name == "le")) return false;
        if (count == kMaxLabelPairs) return false;
        for (size_t k = 0; k < count; ++k) {
            if (names[k] == name) return false;
        }
        names[count++] = name;
        ++i;  // '='
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        for (;;) {  // the value, up to its closing quote
            if (i >= s.size()) return false;
            const char c = s[i];
            if (c == '"') {
                ++i;
                break;
            }
            if (c == '\n') return false;
            if (c == '\\') {
                if (i + 1 >= s.size() || (s[i + 1] != '\\' && s[i + 1] != '"' && s[i + 1] != 'n')) return false;
                i += 2;
                continue;
            }
            const size_t n = detail::utf8SequenceLength(s, i);
            if (n == 0) return false;
            i += n;
        }
        if (i == s.size()) return true;
        if (s[i] != ',') return false;
        ++i;
        if (i == s.size()) return false;  // trailing comma
    }
}

// Builds a label set in a fixed buffer, escaping the values. The result is accepted by isValidLabelSet(x, false)
// when every value is UTF-8 (add does not check that: the renderer does) and the pair count stays within
// kMaxLabelPairs.
class LabelSet {
public:
    // False, leaving the set unchanged, if the name is invalid or already present, the pair would be the 33rd,
    // or the result would not fit in kMaxLabelLength.
    [[nodiscard]] bool add(std::string_view name, std::string_view value) noexcept {
        if (!isValidLabelName(name) || count_ == kMaxLabelPairs || hasName(name)) return false;
        size_t escaped = 0;
        for (const char c : value) escaped += (c == '\\' || c == '"' || c == '\n') ? 2 : 1;
        const size_t need = (size_ != 0 ? 1 : 0) + name.size() + 2 + escaped + 1;  // [,]name="value"
        if (size_ + need > sizeof buf_) return false;
        size_t p = size_;
        if (size_ != 0) buf_[p++] = ',';
        std::memcpy(buf_ + p, name.data(), name.size());
        p += name.size();
        buf_[p++] = '=';
        buf_[p++] = '"';
        for (const char c : value) {
            if (c == '\\' || c == '"') {
                buf_[p++] = '\\';
                buf_[p++] = c;
            } else if (c == '\n') {
                buf_[p++] = '\\';
                buf_[p++] = 'n';
            } else {
                buf_[p++] = c;
            }
        }
        buf_[p++] = '"';
        size_ = p;
        ++count_;
        return true;
    }
    [[nodiscard]] std::string_view view() const noexcept { return std::string_view(buf_, size_); }
    [[nodiscard]] size_t size() const noexcept { return size_; }

private:
    // The set is built by this class, so it is well formed: names end at '=', a value ends at the first quote
    // that no backslash escapes.
    [[nodiscard]] bool hasName(std::string_view name) const noexcept {
        size_t i = 0;
        while (i < size_) {
            const size_t eq = view().find('=', i);
            if (view().substr(i, eq - i) == name) return true;
            i = eq + 2;  // past ="
            while (buf_[i] != '"') i += buf_[i] == '\\' ? 2 : 1;
            i += 2;  // past the closing quote and the comma
        }
        return false;
    }

    char buf_[kMaxLabelLength]{};
    size_t size_ = 0;
    size_t count_ = 0;
};

}  // namespace metrics
