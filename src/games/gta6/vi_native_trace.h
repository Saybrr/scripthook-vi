// GAME-SPECIFIC (GTA VI), pure logic: no OS calls, unit-tested in tests/tests.cpp.
//
// Native call tracer (phone logger, docs/PHONE_LOGGER.md). The profile detours selected native handlers
// (void handler(ViNativeContext*)) and logs each call's caller, arguments and return cells. This header
// holds the parts that need no game: the config file, which table entries to hook, how a cell or the
// memory behind a pointer is printed, and the per-native de-duplication that keeps per-frame polls
// from flooding the log.
//
// Config: <game>\shvi\native_trace.txt. One directive per line, '#' starts a comment.
//   NAME                     hook this native (a name from the installed native table, e.g. _0xB256...)
//   PREFIX*                  every table name that starts with PREFIX (e.g. _DATABINDING_*)
//   rva 0x44CB300            the table entry at this RVA
//   range 0x44BB000 0x44CF000  every table entry with lo <= rva < hi
//   exclude NAME|PREFIX*     never hook these (applied last)
//   max_lines N              distinct lines logged per native before it only counts (default 400)
//   summary_seconds N        call-count summary interval (default 10, 0 = off)
//   ptr_bytes N              bytes dumped behind a pointer argument (default 48, max 128)
//   file_writes on|off       also log files the process opens for writing (default on)
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace shvi::gta6::trace {

struct Config {
    std::vector<std::string> names, prefixes, excludeNames, excludePrefixes;
    std::vector<std::uint32_t> rvas;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;  // [lo, hi)
    std::uint32_t maxLines = 400;
    std::uint32_t summarySeconds = 10;
    std::uint32_t ptrBytes = 48;
    bool fileWrites = true;
    std::vector<std::string> errors;  // "line N: ..." for anything not understood
    bool Empty() const { return names.empty() && prefixes.empty() && rvas.empty() && ranges.empty(); }
};

inline std::string_view Trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

inline bool ParseU32(std::string_view s, std::uint32_t* out) {
    std::string t(Trim(s));
    if (t.empty()) return false;
    char* end = nullptr;
    unsigned long long v = std::strtoull(t.c_str(), &end, 0);  // 0x.. or decimal
    if (!end || *end || v > 0xFFFFFFFFull) return false;
    *out = static_cast<std::uint32_t>(v);
    return true;
}

inline Config ParseConfig(std::string_view text) {
    Config c;
    std::size_t lineNo = 0;
    while (!text.empty()) {
        std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        ++lineNo;
        if (std::size_t h = line.find('#'); h != std::string_view::npos) line = line.substr(0, h);
        line = Trim(line);
        if (line.empty()) continue;
        std::vector<std::string_view> w;
        for (std::size_t i = 0; i < line.size();) {
            while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
            std::size_t j = i;
            while (j < line.size() && !std::isspace(static_cast<unsigned char>(line[j]))) ++j;
            if (j > i) w.push_back(line.substr(i, j - i));
            i = j;
        }
        auto err = [&](const char* what) {
            c.errors.push_back("line " + std::to_string(lineNo) + ": " + what + ": " + std::string(line));
        };
        auto num = [&](std::size_t i, std::uint32_t* v) { return i < w.size() && ParseU32(w[i], v); };
        std::string key(w[0]);
        std::string lower = key;
        for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::uint32_t a = 0, b = 0;
        if (lower == "rva") {
            if (w.size() == 2 && num(1, &a)) c.rvas.push_back(a);
            else err("expected: rva 0xRVA");
        } else if (lower == "range") {
            if (w.size() == 3 && num(1, &a) && num(2, &b) && a < b) c.ranges.push_back({a, b});
            else err("expected: range 0xLO 0xHI (LO < HI)");
        } else if (lower == "exclude") {
            if (w.size() != 2) { err("expected: exclude NAME or exclude PREFIX*"); continue; }
            std::string n(w[1]);
            if (n.back() == '*') c.excludePrefixes.push_back(n.substr(0, n.size() - 1));
            else c.excludeNames.push_back(n);
        } else if (lower == "max_lines") {
            if (w.size() == 2 && num(1, &a)) c.maxLines = a;
            else err("expected: max_lines N");
        } else if (lower == "summary_seconds") {
            if (w.size() == 2 && num(1, &a)) c.summarySeconds = a;
            else err("expected: summary_seconds N");
        } else if (lower == "ptr_bytes") {
            if (w.size() == 2 && num(1, &a)) c.ptrBytes = std::min<std::uint32_t>(a, 128);
            else err("expected: ptr_bytes N");
        } else if (lower == "file_writes") {
            if (w.size() == 2 && (w[1] == "on" || w[1] == "off")) c.fileWrites = w[1] == "on";
            else err("expected: file_writes on|off");
        } else if (w.size() == 1) {
            if (key.back() == '*') {
                if (key.size() == 1) err("a bare '*' would hook every native; use ranges instead");
                else c.prefixes.push_back(key.substr(0, key.size() - 1));
            } else {
                c.names.push_back(key);
            }
        } else {
            err("unknown directive");
        }
    }
    return c;
}

// True when a table entry {name, rva} is selected by the config.
inline bool Selected(const Config& c, std::string_view name, std::uint32_t rva) {
    auto starts = [&](const std::string& p) { return name.substr(0, p.size()) == p; };
    for (const auto& n : c.excludeNames) if (name == n) return false;
    for (const auto& p : c.excludePrefixes) if (starts(p)) return false;
    for (const auto& n : c.names) if (name == n) return true;
    for (const auto& p : c.prefixes) if (starts(p)) return true;
    for (auto r : c.rvas) if (rva == r) return true;
    for (const auto& [lo, hi] : c.ranges) if (rva >= lo && rva < hi) return true;
    return false;
}

// A cell that could be a pointer into user-mode memory (Windows x64 user space, not tiny ints). Strings
// need not be aligned. The caller still checks the page is mapped before reading.
inline bool LooksLikePointer(std::uint64_t v) { return v >= 0x10000 && v < 0x00007FFFFFFF0000ull; }

// Printable text at the start of `b` (n bytes): a NUL-terminated ASCII/UTF-8 string of at least
// `minLen` characters, or UTF-16LE ASCII of the same. Returns "" when neither.
inline std::string TextAt(const std::uint8_t* b, std::size_t n, std::size_t minLen = 3) {
    auto printable = [](std::uint8_t ch) { return ch == '\t' || (ch >= 0x20 && ch < 0x7F) || ch >= 0x80; };
    std::size_t i = 0;
    while (i < n && b[i] && printable(b[i])) ++i;
    if (i >= minLen && i < n && b[i] == 0) return std::string(reinterpret_cast<const char*>(b), i);
    std::string w;
    for (std::size_t k = 0; k + 1 < n; k += 2) {
        if (b[k + 1] != 0 || b[k] == 0) break;
        if (!(b[k] >= 0x20 && b[k] < 0x7F)) { w.clear(); break; }
        w.push_back(static_cast<char>(b[k]));
    }
    if (w.size() >= minLen) return "u16:" + w;
    return {};
}

// Escapes a string for one TSV field.
inline std::string Escape(std::string_view s) {
    std::string o;
    for (char ch : s) {
        if (ch == '\t') o += "\\t";
        else if (ch == '\n') o += "\\n";
        else if (ch == '\r') o += "\\r";
        else if (ch == '"') o += "\\\"";
        else o.push_back(ch);
    }
    return o;
}

inline void AppendHex(std::string& o, const std::uint8_t* b, std::size_t n) {
    static const char* d = "0123456789abcdef";
    for (std::size_t i = 0; i < n; ++i) {
        if (i && i % 8 == 0) o.push_back('_');
        o.push_back(d[b[i] >> 4]);
        o.push_back(d[b[i] & 15]);
    }
}

// One argument or return cell. `mem`/`memAfter` hold the bytes behind it when it looked like a pointer
// and was readable (empty otherwise); memAfter is what they were after the handler returned.
inline std::string FormatCell(std::uint64_t v, const std::vector<std::uint8_t>& mem,
                              const std::vector<std::uint8_t>& memAfter) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    std::string o = buf;
    // A float in the low half that reads as a plausible value: print it too (coords, scales).
    std::uint32_t lo = static_cast<std::uint32_t>(v);
    if ((v >> 32) == 0 && lo > 0x00FFFFFF) {
        float f;
        std::memcpy(&f, &lo, 4);
        float a = f < 0 ? -f : f;
        if (a >= 1e-3f && a < 1e5f) {
            std::snprintf(buf, sizeof(buf), "(f%g)", static_cast<double>(f));
            o += buf;
        }
    }
    if (mem.empty()) return o;
    std::string text = TextAt(mem.data(), mem.size());
    if (!text.empty()) o += "{\"" + Escape(text) + "\"}";
    o += "{";
    AppendHex(o, mem.data(), mem.size());
    o += "}";
    if (!memAfter.empty() && memAfter != mem) {
        o += "->{";
        AppendHex(o, memAfter.data(), memAfter.size());
        o += "}";
    }
    return o;
}

// FNV-1a over a call's distinguishing content (caller, args, returns, pointed-to bytes).
struct Fingerprint {
    std::uint64_t h = 1469598103934665603ull;
    void Add(const void* p, std::size_t n) {
        auto b = static_cast<const std::uint8_t*>(p);
        for (std::size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    }
    template <class T> void Add(const T& v) { Add(&v, sizeof(v)); }
};

// Per native: which call shapes were already logged. Not thread-safe: the caller holds a lock.
class Dedupe {
public:
    explicit Dedupe(std::uint32_t maxLines = 400) : max_(maxLines) {}
    // True when this fingerprint is new and under the line budget (log it).
    bool ShouldLog(std::uint64_t fp) {
        ++calls_;
        if (seen_.size() >= max_) { ++suppressed_; return false; }
        if (!seen_.insert(fp).second) return false;
        return true;
    }
    std::uint64_t Calls() const { return calls_; }
    std::uint64_t Suppressed() const { return suppressed_; }
    std::size_t Distinct() const { return seen_.size(); }
    bool Full() const { return seen_.size() >= max_; }

private:
    std::uint32_t max_;
    std::uint64_t calls_ = 0, suppressed_ = 0;
    std::unordered_set<std::uint64_t> seen_;
};

// Machine code of one detour stub: mov edx, index; mov rax, dispatch; jmp rax. The handler takes one
// argument (rcx = ViNativeContext*), so edx is free to carry which hook fired.
inline constexpr std::size_t kStubSize = 17;
inline void WriteStub(std::uint8_t* out, std::uint32_t index, std::uint64_t dispatch) {
    out[0] = 0xBA;  // mov edx, imm32
    std::memcpy(out + 1, &index, 4);
    out[5] = 0x48;  // mov rax, imm64
    out[6] = 0xB8;
    std::memcpy(out + 7, &dispatch, 8);
    out[15] = 0xFF;  // jmp rax
    out[16] = 0xE0;
}

}  // namespace shvi::gta6::trace
