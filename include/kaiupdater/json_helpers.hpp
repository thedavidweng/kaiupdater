#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "kaiupdater/fs_utils.hpp"
#include "yyjson.h"

namespace kaiupdater {

class YyjsonDoc {
public:
    YyjsonDoc() = default;
    explicit YyjsonDoc(yyjson_doc* doc) noexcept : doc_(doc) {}
    ~YyjsonDoc() { yyjson_doc_free(doc_); }
    YyjsonDoc(const YyjsonDoc&) = delete;
    YyjsonDoc& operator=(const YyjsonDoc&) = delete;
    YyjsonDoc(YyjsonDoc&& other) noexcept : doc_(std::exchange(other.doc_, nullptr)) {}
    YyjsonDoc& operator=(YyjsonDoc&& other) noexcept {
        if (this != &other) { yyjson_doc_free(doc_); doc_ = std::exchange(other.doc_, nullptr); }
        return *this;
    }

    yyjson_doc* get() const noexcept { return doc_; }
    yyjson_val* root() const noexcept { return doc_ ? yyjson_doc_get_root(doc_) : nullptr; }
    explicit operator bool() const noexcept { return doc_ != nullptr; }
private:
    yyjson_doc* doc_ = nullptr;
};

class YyjsonMutDoc {
public:
    YyjsonMutDoc() = default;
    explicit YyjsonMutDoc(yyjson_mut_doc* doc) noexcept : doc_(doc) {}
    ~YyjsonMutDoc() { yyjson_mut_doc_free(doc_); }
    YyjsonMutDoc(const YyjsonMutDoc&) = delete;
    YyjsonMutDoc& operator=(const YyjsonMutDoc&) = delete;
    YyjsonMutDoc(YyjsonMutDoc&& other) noexcept : doc_(std::exchange(other.doc_, nullptr)) {}
    YyjsonMutDoc& operator=(YyjsonMutDoc&& other) noexcept {
        if (this != &other) { yyjson_mut_doc_free(doc_); doc_ = std::exchange(other.doc_, nullptr); }
        return *this;
    }

    static YyjsonMutDoc create() { return YyjsonMutDoc(yyjson_mut_doc_new(nullptr)); }
    yyjson_mut_doc* get() const noexcept { return doc_; }
    yyjson_mut_val* root() const noexcept { return doc_ ? yyjson_mut_doc_get_root(doc_) : nullptr; }
    explicit operator bool() const noexcept { return doc_ != nullptr; }
private:
    yyjson_mut_doc* doc_ = nullptr;
};

YyjsonDoc read_json_document(std::string_view json, std::string& out_error, std::string_view label);
YyjsonDoc read_json_file_bounded(const std::filesystem::path& path, std::size_t max_bytes,
                                 std::string& out_error, std::string_view label = {});
bool write_json_doc_atomic(const std::filesystem::path& path, yyjson_mut_doc* doc,
                           std::string& out_error, const FsFaultHook& fault_hook = nullptr);

std::string get_str(yyjson_val* obj, const char* key, std::size_t max_len = 0);
std::string get_opt_str(yyjson_val* obj, const char* key, std::size_t max_len = 0);
std::uint64_t get_u64(yyjson_val* obj, const char* key);
bool get_bool(yyjson_val* obj, const char* key);

constexpr char ascii_lower_char(char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

inline bool ascii_iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
        std::ranges::equal(a, b, {}, ascii_lower_char, ascii_lower_char);
}

inline bool ascii_iends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && ascii_iequals(text.substr(text.size() - suffix.size()), suffix);
}

inline std::string to_lower_ascii(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), ascii_lower_char);
    return out;
}

inline bool is_lower_hex_64(std::string_view hex) {
    return hex.size() == 64 && std::ranges::all_of(hex, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

} // namespace kaiupdater
