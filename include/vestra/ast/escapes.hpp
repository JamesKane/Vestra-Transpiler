// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane
#pragma once

// §17.1 escapes in a string or char literal's raw text. Vestra's escapes are
// C++'s, except the Unicode scalar escape `\u{HEX}` (one to six hex digits),
// which C++ spells `\UXXXXXXXX`.

#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace vestra::ast {

[[nodiscard]] inline bool is_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// The raw text with every `\u{HEX}` rewritten as C++'s `\UXXXXXXXX`.
[[nodiscard]] inline std::string cpp_escapes(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            if (raw[i + 1] == 'u' && i + 2 < raw.size() && raw[i + 2] == '{') {
                const auto close = raw.find('}', i + 3);
                if (close != std::string_view::npos) {
                    std::uint32_t v = 0;
                    for (std::size_t k = i + 3; k < close; ++k) {
                        const char c = raw[k];
                        v = v * 16
                            + static_cast<std::uint32_t>(c <= '9'   ? c - '0'
                                                         : c <= 'F' ? c - 'A' + 10
                                                                    : c - 'a' + 10);
                    }
                    out += std::format("\\U{:08X}", v);
                    i = close;
                    continue;
                }
            }
            out += raw[i];
            out += raw[i + 1];
            ++i;
            continue;
        }
        out += raw[i];
    }
    return out;
}

// The bytes a literal's raw text stands for: C++'s escapes (as clang reads
// an ordinary literal, UTF-8) plus `\u{HEX}`. Nothing when an escape is
// malformed or names no Unicode scalar value.
[[nodiscard]] inline std::optional<std::string> decode_escapes(std::string_view raw) {
    std::string out;
    auto utf8 = [&](std::uint32_t v) {
        if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
            return false;
        }
        if (v < 0x80) {
            out += static_cast<char>(v);
        } else if (v < 0x800) {
            out += static_cast<char>(0xC0 | (v >> 6));
            out += static_cast<char>(0x80 | (v & 0x3F));
        } else if (v < 0x10000) {
            out += static_cast<char>(0xE0 | (v >> 12));
            out += static_cast<char>(0x80 | ((v >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (v & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (v >> 18));
            out += static_cast<char>(0x80 | ((v >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((v >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (v & 0x3F));
        }
        return true;
    };
    auto hex_value = [](char c) {
        return static_cast<std::uint32_t>(c <= '9' ? c - '0' : c <= 'F' ? c - 'A' + 10 : c - 'a' + 10);
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '\\') {
            out += raw[i];
            continue;
        }
        if (++i >= raw.size()) {
            return std::nullopt;
        }
        const char e = raw[i];
        switch (e) {
        case 'n': out += '\n'; continue;
        case 't': out += '\t'; continue;
        case 'r': out += '\r'; continue;
        case 'a': out += '\a'; continue;
        case 'b': out += '\b'; continue;
        case 'f': out += '\f'; continue;
        case 'v': out += '\v'; continue;
        case '\\':
        case '\'':
        case '"':
        case '?': out += e; continue;
        default: break;
        }
        if (e >= '0' && e <= '7') {
            std::uint32_t v = 0;
            std::size_t n = 0;
            while (n < 3 && i < raw.size() && raw[i] >= '0' && raw[i] <= '7') {
                v = v * 8 + static_cast<std::uint32_t>(raw[i] - '0');
                ++i;
                ++n;
            }
            --i;
            if (v > 0xFF) {
                return std::nullopt;
            }
            out += static_cast<char>(v);
            continue;
        }
        if (e == 'x') {
            std::uint32_t v = 0;
            std::size_t n = 0;
            while (i + 1 < raw.size() && is_hex_digit(raw[i + 1])) {
                v = v * 16 + hex_value(raw[++i]);
                if (++n > 2 && v > 0xFF) {
                    return std::nullopt;
                }
            }
            if (n == 0 || v > 0xFF) {
                return std::nullopt;
            }
            out += static_cast<char>(v);
            continue;
        }
        if (e == 'u' || e == 'U') {
            std::size_t first = i + 1;
            std::size_t last = 0;
            const bool braced = e == 'u' && first < raw.size() && raw[first] == '{';
            if (braced) {
                const auto close = raw.find('}', first + 1);
                if (close == std::string_view::npos || close == first + 1 || close - first - 1 > 6) {
                    return std::nullopt;
                }
                ++first;
                last = close;
            } else {
                last = first + (e == 'u' ? 4 : 8);
                if (last > raw.size()) {
                    return std::nullopt;
                }
            }
            std::uint32_t v = 0;
            for (std::size_t k = first; k < last; ++k) {
                if (!is_hex_digit(raw[k])) {
                    return std::nullopt;
                }
                v = v * 16 + hex_value(raw[k]);
            }
            if (!utf8(v)) {
                return std::nullopt;
            }
            i = braced ? last : last - 1;  // the `}`, or the last hex digit
            continue;
        }
        return std::nullopt;
    }
    return out;
}

}  // namespace vestra::ast
