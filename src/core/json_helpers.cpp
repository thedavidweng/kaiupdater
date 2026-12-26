#include "kaiupdater/json_helpers.hpp"

#include <cstdlib>
#include <memory>

namespace kaiupdater {

YyjsonDoc read_json_document(std::string_view json, std::string& out_error, std::string_view label) {
    yyjson_read_err err{};
    yyjson_doc* doc = yyjson_read_opts(const_cast<char*>(json.data()), json.size(), 0, nullptr, &err);
    if (!doc) {
        out_error = "Invalid " + std::string(label) + ": " + (err.msg ? err.msg : "parse error");
        return {};
    }
    return YyjsonDoc(doc);
}

YyjsonDoc read_json_file_bounded(const std::filesystem::path& path, std::size_t max_bytes,
                                 std::string& out_error, std::string_view label) {
    std::string text;
    if (!read_file_bounded(path, max_bytes, text, out_error)) return {};
    return read_json_document(text, out_error, label.empty() ? path.filename().string() : label);
}

bool write_json_doc_atomic(const std::filesystem::path& path, yyjson_mut_doc* doc,
                           std::string& out_error, const FsFaultHook& fault_hook) {
    std::size_t len = 0;
    const std::unique_ptr<char, decltype(&std::free)> json(
        yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &len), std::free);
    if (!json) { out_error = "Failed serializing " + path.filename().string(); return false; }
    return write_file_atomic(path, std::string_view(json.get(), len), out_error, fault_hook);
}

std::string get_str(yyjson_val* obj, const char* key, std::size_t max_len) {
    yyjson_val* value = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(value)) return {};
    const std::size_t len = max_len > 0 ? std::min<std::size_t>(yyjson_get_len(value), max_len)
                                        : yyjson_get_len(value);
    return {yyjson_get_str(value), len};
}

std::string get_opt_str(yyjson_val* obj, const char* key, std::size_t max_len) {
    return get_str(obj, key, max_len);
}

std::uint64_t get_u64(yyjson_val* obj, const char* key) {
    yyjson_val* value = yyjson_obj_get(obj, key);
    return yyjson_is_uint(value) ? yyjson_get_uint(value) : 0;
}

bool get_bool(yyjson_val* obj, const char* key) {
    yyjson_val* value = yyjson_obj_get(obj, key);
    return yyjson_is_bool(value) && yyjson_get_bool(value);
}

} // namespace kaiupdater
