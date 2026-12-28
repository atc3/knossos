/*
 *  This file is a part of KNOSSOS.
 *
 *  (C) Copyright 2007-2018
 *  Max-Planck-Gesellschaft zur Foerderung der Wissenschaften e.V.
 *
 *  KNOSSOS is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 2 of
 *  the License as published by the Free Software Foundation.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 *  For further information, visit https://knossos.app
 *  or contact knossosteam@gmail.com
 */

#pragma once

/* Reads the Inventory's saved state, object_inventory.json in a .k.zip, in one pass over the
 * text.
 *
 * It was read through QJsonDocument, which builds the whole document as Qt values before
 * anything can be taken out of it, and then an object for each added row: at the peak about
 * 14 times the file's size, 3.9 GB for a file of 1.1 million added rows (200 MB). This keeps
 * only what it reads.
 *
 * What it reads is what that reader read. A value of the wrong type reads as Qt's toString(),
 * toInt() or toDouble() read it, and a row the old reader skipped is skipped. Text that is not
 * JSON, as Qt judged it, reads as nothing at all, so the caller leaves its state as it was. Qt
 * was lax in places, and so is this: an unknown escape stands for its character, and a number
 * may lack digits before or after its point (".5", "1."). Three differences remain, all in
 * text no writer makes: a key given twice in one object is read twice rather than once, an
 * unpaired surrogate escape reads as U+FFFD, and bytes that are not UTF-8 are read as they are
 * rather than failing the file.
 *
 * Free of Qt and of any KNOSSOS type but Record, so it can be tested on its own — see
 * tests/inventorystate_test.cpp. */

#include "segmentation/inventoryaccumulator.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdint>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace invstate {

struct State {
    std::vector<std::pair<std::uint64_t, int>> flags;// id, and the value as toInt() reads it
    std::vector<std::uint64_t> visited;// version 1
    std::vector<std::pair<std::uint64_t, std::string>> tags;// id, name in UTF-8; in Qt's key order
    std::vector<objinv::Record> added;// the rows the old reader accepted, in file order
};

namespace detail {

inline bool isSpace(const char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

inline bool isDigit(const char c) {
    return c >= '0' && c <= '9';
}

/* QString::toULongLong() and toLongLong() in base 10: whitespace around it, a sign, then digits
 * only, and in range. */
template<typename T>
std::optional<T> integer(std::string_view s) {
    while (!s.empty() && isSpace(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && isSpace(s.back())) {
        s.remove_suffix(1);
    }
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
        if (!s.empty() && s.front() == '-') {
            return std::nullopt;
        }
    }
    if (s.empty()) {
        return std::nullopt;
    }
    T value{};
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (error != std::errc{} || end != s.data() + s.size()) {
        return std::nullopt;
    }
    return value;
}

// a value as the old reader saw it, once it had asked for a string or a number
struct Scalar {
    enum class Kind : std::uint8_t { Other, String, Number } kind{Kind::Other};
    std::string text;// a string's
    bool integral{false};// a number without fraction or exponent that fits in 64 bits, as Qt kept one
    std::int64_t i{0};
    double d{0};

    void clear() {
        kind = Kind::Other;
        text.clear();
    }
    // QJsonValue::toString(): a string's text, and nothing for anything else
    std::string_view string() const {
        return kind == Kind::String ? std::string_view{text} : std::string_view{};
    }
    // QJsonValue::toInt(): a whole number in range, else 0
    int toInt() const {
        if (kind != Kind::Number) {
            return 0;
        }
        if (integral) {
            return i >= INT_MIN && i <= INT_MAX ? static_cast<int>(i) : 0;
        }
        if (!(d >= INT_MIN && d <= INT_MAX)) {
            return 0;
        }
        const auto whole = static_cast<int>(d);
        return whole == d ? whole : 0;
    }
    // QJsonValue::toDouble()
    double toDouble() const {
        return kind != Kind::Number ? 0 : integral ? static_cast<double>(i) : d;
    }
};

struct Triple {
    bool isArray{false};
    std::size_t count{0};
    Scalar v[3];

    void clear() {
        isArray = false;
        count = 0;
        for (auto & s : v) {
            s.clear();
        }
    }
};

struct Fields {
    Scalar id, voxels, best, measures;
    Triple sum, rep, min, max, faces;

    void clear() {
        for (auto * s : {&id, &voxels, &best, &measures}) {
            s->clear();
        }
        for (auto * t : {&sum, &rep, &min, &max, &faces}) {
            t->clear();
        }
    }
};

// a double cast as the old reader cast it, without the undefined behaviour out of range
inline std::uint32_t toUint32(const double d) {
    return d >= 0 && d < 4294967296.0 ? static_cast<std::uint32_t>(d) : 0;
}

// what recordFromJson() made of an added row
inline std::optional<objinv::Record> recordOf(const Fields & f) {
    objinv::Record r;
    const auto id = integer<std::uint64_t>(f.id.string());
    if (!id || *id == 0) {
        return std::nullopt;
    }
    r.id = *id;
    r.voxels = integer<std::uint64_t>(f.voxels.string()).value_or(0);
    for (const auto * t : {&f.sum, &f.rep, &f.min, &f.max}) {
        if (!t->isArray || t->count != 3) {
            return std::nullopt;
        }
    }
    const bool faces = f.faces.isArray && f.faces.count == 3;
    for (int a = 0; a < 3; ++a) {
        r.sum[a] = integer<std::int64_t>(f.sum.v[a].string()).value_or(0);
        r.rep[a] = f.rep.v[a].toInt();
        r.bboxMin[a] = f.min.v[a].toInt();
        r.bboxMax[a] = f.max.v[a].toInt();
        r.faces[a] = faces ? integer<std::uint64_t>(f.faces.v[a].string()).value_or(0) : 0;
    }
    r.bestCubeVoxels = toUint32(f.best.toDouble());
    r.measures = toUint32(f.measures.toDouble());
    return r;
}

class Reader {
public:
    Reader(const char * begin, const char * end) : p{begin}, end{end} {}

    std::optional<State> read() {
        if (end - p >= 3 && static_cast<unsigned char>(p[0]) == 0xEF && static_cast<unsigned char>(p[1]) == 0xBB
                && static_cast<unsigned char>(p[2]) == 0xBF) {
            p += 3;// a byte order mark, which Qt skipped
        }
        space();
        if (p == end || *p != '{') {
            return std::nullopt;// not an object, which the old reader took as nothing to read
        }
        State state;
        std::vector<std::pair<std::string, std::string>> tagText;// key, name
        const bool parsed = members([&](const std::string & key) {
            if (key == "flags") {
                return objectOr([&](const std::string & idText) {
                    Scalar value;
                    if (!scalar(value)) {
                        return false;
                    }
                    if (const auto id = integer<std::uint64_t>(idText)) {
                        state.flags.emplace_back(*id, value.toInt());
                    }
                    return true;
                });
            }
            if (key == "visited") {
                return arrayOr([&]() {
                    Scalar value;
                    if (!scalar(value)) {
                        return false;
                    }
                    if (const auto id = integer<std::uint64_t>(value.string())) {
                        state.visited.push_back(*id);
                    }
                    return true;
                });
            }
            if (key == "tags") {
                return objectOr([&](const std::string & idText) {
                    Scalar value;
                    if (!scalar(value)) {
                        return false;
                    }
                    tagText.emplace_back(idText, std::string{value.string()});
                    return true;
                });
            }
            if (key == "added") {
                Fields fields;
                return arrayOr([&]() {
                    bool isObject = false;
                    if (!record(fields, isObject)) {
                        return false;
                    }
                    if (isObject) {
                        if (auto r = recordOf(fields)) {
                            state.added.push_back(*r);
                        }
                    }
                    return true;
                });
            }
            return skip();
        });
        if (!parsed) {
            return std::nullopt;
        }
        space();
        if (p != end) {
            return std::nullopt;// Qt refused anything after the document
        }
        /* Qt kept an object's keys sorted, a repeated key once with its last value, and the old
         * reader went through them in that order: the order new tag names were numbered in. */
        std::stable_sort(std::begin(tagText), std::end(tagText), [](const auto & a, const auto & b) { return a.first < b.first; });
        for (std::size_t k = 0; k < tagText.size(); ++k) {
            if (k + 1 < tagText.size() && tagText[k + 1].first == tagText[k].first) {
                continue;
            }
            if (const auto id = integer<std::uint64_t>(tagText[k].first)) {
                state.tags.emplace_back(*id, std::move(tagText[k].second));
            }
        }
        return state;
    }

private:
    static constexpr int maxDepth = 1024;// Qt's limit; deeper fails the file, as it did there

    const char * p;
    const char * const end;
    int depth{0};
    std::string key;

    void space() {
        while (p != end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
            ++p;
        }
    }

    bool literal(const std::string_view word) {
        if (static_cast<std::size_t>(end - p) < word.size() || std::string_view{p, word.size()} != word) {
            return false;
        }
        p += word.size();
        return true;
    }

    bool hex4(std::uint32_t & out) {
        if (end - p < 4) {
            return false;
        }
        out = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = *p++;
            out <<= 4;
            if (c >= '0' && c <= '9') {
                out |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                out |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                out |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        return true;
    }

    static void utf8(std::string & out, const std::uint32_t u) {
        if (u < 0x80) {
            out += static_cast<char>(u);
        } else if (u < 0x800) {
            out += static_cast<char>(0xC0 | (u >> 6));
            out += static_cast<char>(0x80 | (u & 0x3F));
        } else if (u < 0x10000) {
            out += static_cast<char>(0xE0 | (u >> 12));
            out += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (u & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (u >> 18));
            out += static_cast<char>(0x80 | ((u >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (u & 0x3F));
        }
    }

    // at a quote: the string, escapes decoded, in UTF-8
    bool string(std::string & out) {
        ++p;
        out.clear();
        for (;;) {
            const char * const run = p;
            while (p != end && *p != '"' && *p != '\\') {
                ++p;
            }
            out.append(run, p);
            if (p == end) {
                return false;
            }
            if (*p++ == '"') {
                return true;
            }
            if (p == end) {
                return false;
            }
            switch (*p++) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                std::uint32_t u;
                if (!hex4(u)) {
                    return false;
                }
                if (u >= 0xD800 && u <= 0xDBFF && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    const char * const after = p;
                    p += 2;
                    std::uint32_t low;
                    if (!hex4(low)) {
                        return false;
                    }
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        u = 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00);
                    } else {
                        p = after;// not a pair: that escape is read on its own next
                    }
                }
                utf8(out, u >= 0xD800 && u <= 0xDFFF ? 0xFFFD : u);
                break;
            }
            default:
                out += p[-1];// as Qt read it, rather than failing the file
                break;
            }
        }
    }

    /* As Qt's parser read a number, which was laxer than JSON: digits are optional before the
     * point and after it, so ".5" and "1." read, though "." and "-" do not. Anything else
     * where a value should be comes here too, and fails. */
    bool number(Scalar & out) {
        const char * const start = p;
        if (p != end && *p == '-') {
            ++p;
        }
        bool digits = false;
        if (p != end && *p == '0') {
            ++p;
            digits = true;
        } else {
            while (p != end && isDigit(*p)) {
                ++p;
                digits = true;
            }
        }
        bool integral = true;
        if (p != end && *p == '.') {
            integral = false;
            ++p;
            while (p != end && isDigit(*p)) {
                ++p;
                digits = true;
            }
        }
        if (!digits) {
            return false;
        }
        if (p != end && (*p == 'e' || *p == 'E')) {
            integral = false;
            ++p;
            if (p != end && (*p == '+' || *p == '-')) {
                ++p;
            }
            if (p == end || !isDigit(*p)) {
                return false;
            }
            while (p != end && isDigit(*p)) {
                ++p;
            }
        }
        out.kind = Scalar::Kind::Number;
        if (integral) {
            const auto [stop, error] = std::from_chars(start, p, out.i);
            if (error == std::errc{} && stop == p) {
                out.integral = true;
                return true;
            }
        }
        // a fraction, an exponent or past 64 bits, which no writer makes: read in the C locale
        std::istringstream text{std::string{start, p}};
        text.imbue(std::locale::classic());
        double d = 0;
        text >> d;
        if (text.fail() || !std::isfinite(d)) {
            return false;
        }
        out.integral = false;
        out.d = d;
        return true;
    }

    // `each(key)` reads the member's value
    template<typename Each>
    bool members(Each && each) {
        if (++depth > maxDepth) {
            return false;
        }
        ++p;
        space();
        if (p != end && *p == '}') {
            ++p;
            --depth;
            return true;
        }
        for (;;) {
            space();
            if (p == end || *p != '"' || !string(key)) {
                return false;
            }
            space();
            if (p == end || *p != ':') {
                return false;
            }
            ++p;
            space();
            const std::string name = key;// `key` is reused by anything nested
            if (!each(name)) {
                return false;
            }
            space();
            if (p != end && *p == ',') {
                ++p;
                continue;
            }
            if (p != end && *p == '}') {
                ++p;
                --depth;
                return true;
            }
            return false;
        }
    }

    // `each()` reads the element
    template<typename Each>
    bool elements(Each && each) {
        if (++depth > maxDepth) {
            return false;
        }
        ++p;
        space();
        if (p != end && *p == ']') {
            ++p;
            --depth;
            return true;
        }
        for (;;) {
            space();
            if (!each()) {
                return false;
            }
            space();
            if (p != end && *p == ',') {
                ++p;
                continue;
            }
            if (p != end && *p == ']') {
                ++p;
                --depth;
                return true;
            }
            return false;
        }
    }

    // the members of an object, or, for anything else, nothing: what toObject() gave
    template<typename Each>
    bool objectOr(Each && each) {
        space();
        return p != end && *p == '{' ? members(each) : skip();
    }

    template<typename Each>
    bool arrayOr(Each && each) {
        space();
        return p != end && *p == '[' ? elements(each) : skip();
    }

    bool skip() {
        space();
        if (p == end) {
            return false;
        }
        switch (*p) {
        case '"': {
            std::string ignored;
            return string(ignored);
        }
        case '{':
            return members([this](const std::string &) { return skip(); });
        case '[':
            return elements([this]() { return skip(); });
        case 't':
            return literal("true");
        case 'f':
            return literal("false");
        case 'n':
            return literal("null");
        default: {
            Scalar ignored;
            return number(ignored);
        }
        }
    }

    // a string or a number kept; anything else read and kept as neither
    bool scalar(Scalar & out) {
        out.clear();
        space();
        if (p == end) {
            return false;
        }
        if (*p == '"') {
            out.kind = Scalar::Kind::String;
            return string(out.text);
        }
        if (*p == '{' || *p == '[' || *p == 't' || *p == 'f' || *p == 'n') {
            return skip();
        }
        return number(out);// whatever else starts here, as in skip()
    }

    bool triple(Triple & out) {
        out.clear();
        space();
        if (p == end || *p != '[') {
            return skip();
        }
        out.isArray = true;
        return elements([&]() {
            const auto at = out.count++;
            return at < 3 ? scalar(out.v[at]) : skip();
        });
    }

    bool record(Fields & f, bool & isObject) {
        f.clear();
        space();
        isObject = p != end && *p == '{';
        if (!isObject) {
            return skip();
        }
        return members([&](const std::string & name) {
            if (name == "id") return scalar(f.id);
            if (name == "voxels") return scalar(f.voxels);
            if (name == "sum") return triple(f.sum);
            if (name == "rep") return triple(f.rep);
            if (name == "min") return triple(f.min);
            if (name == "max") return triple(f.max);
            if (name == "faces") return triple(f.faces);
            if (name == "best") return scalar(f.best);
            if (name == "measures") return scalar(f.measures);
            return skip();
        });
    }
};

}// namespace detail

inline std::optional<State> read(const char * const begin, const char * const end) {
    return detail::Reader{begin, end}.read();
}

}// namespace invstate
