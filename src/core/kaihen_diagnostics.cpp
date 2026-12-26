#include "kaiupdater/kaihen_diagnostics.hpp"

#include <algorithm>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/json_helpers.hpp"
#include "kaiupdater/repo_config.hpp"
#include "kaiupdater/sha256.hpp"

namespace kaiupdater {
namespace {

constexpr std::size_t kMaxSystemJsonBytes = 256u * 1024u;
constexpr std::size_t kMaxSystemJsonComponents = 32;
constexpr std::size_t kMaxSystemJsonFiles = 128;

bool hex_equal(std::string_view actual, std::string_view expected) {
    return is_lower_hex_64(actual) && is_lower_hex_64(expected) && ascii_iequals(actual, expected);
}

bool directory_exists(const std::filesystem::path& path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    return !ec && !std::filesystem::is_symlink(status) && std::filesystem::is_directory(status);
}

bool mentions_bootstrap(std::string_view rel) {
    return to_lower_ascii(rel).find("bootstrap.bin") != std::string::npos;
}

bool has_control_char(std::string_view text) {
    return std::ranges::any_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

std::vector<std::string> sorted_regular_names(const std::filesystem::path& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    if (!directory_exists(dir)) return names;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        std::error_code entry_ec;
        const auto st = entry.symlink_status(entry_ec);
        if (entry_ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) continue;
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

bool safe_kaihen_lib_rel(std::string_view raw, std::string& out_rel) {
    if (raw.empty() || raw.size() > 255 || raw.find('\\') != std::string_view::npos ||
        raw.find(':') != std::string_view::npos || raw.front() == '/' || has_control_char(raw) ||
        mentions_bootstrap(raw)) {
        return false;
    }
    if (!raw.starts_with("kaihen/lib/") || raw.size() <= 11) return false;
    std::size_t start = 0;
    while (start <= raw.size()) {
        const auto slash = raw.find('/', start);
        const auto segment = raw.substr(start, slash == std::string_view::npos ? raw.npos : slash - start);
        if (segment.empty() || segment == "." || segment == "..") return false;
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    out_rel.assign(raw);
    return true;
}

bool read_required_string(yyjson_val* obj, const char* key, std::size_t max_len, std::string& out) {
    auto* val = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(val)) return false;
    const std::string_view sv(yyjson_get_str(val), yyjson_get_len(val));
    if (sv.empty() || sv.size() > max_len || has_control_char(sv)) return false;
    out.assign(sv);
    return true;
}

void inspect_system_json(KaihenSdDiagnostics& out, const std::filesystem::path& root) {
    const auto path = root / "kaihen" / "system.json";
    FileMetadata meta;
    std::string error;
    if (!probe_file_metadata(path, meta, error)) {
        out.system_json_status = SystemJsonStatus::Malformed;
        out.system_json_error = error.empty() ? "unable to probe system.json" : error;
        return;
    }
    if (!meta.exists) { out.system_json_status = SystemJsonStatus::Missing; return; }
    if (!has_safe_sdmc_path(path, root) || meta.is_symlink || !meta.is_regular) {
        out.system_json_status = SystemJsonStatus::Malformed;
        out.system_json_error = "system.json is not a safe regular file";
        return;
    }

    std::string bytes;
    if (!read_file_bounded(path, kMaxSystemJsonBytes, bytes, error, &meta)) {
        out.system_json_status = SystemJsonStatus::Malformed;
        out.system_json_error = error.empty() ? "unable to read system.json" : error;
        return;
    }

    const YyjsonDoc doc = read_json_document(bytes, error, "system.json");
    if (!doc) { out.system_json_status = SystemJsonStatus::Malformed; out.system_json_error = "system.json is not valid JSON"; return; }
    auto* root_val = doc.root();
    if (!yyjson_is_obj(root_val)) { out.system_json_status = SystemJsonStatus::Malformed; out.system_json_error = "system.json root must be an object"; return; }

    auto* version_val = yyjson_obj_get(root_val, "version");
    auto* components_val = yyjson_obj_get(root_val, "components");
    if (version_val == nullptr && components_val == nullptr) {
        out.system_json_status = SystemJsonStatus::Unverified;
        out.system_json_error = "unsupported system.json schema (missing official version and components)";
        return;
    }
    if (!read_required_string(root_val, "version", 128, out.system_json_version)) {
        out.system_json_status = SystemJsonStatus::Malformed;
        out.system_json_error = "system.json version must be a non-empty string";
        return;
    }
    if (!yyjson_is_arr(components_val)) {
        out.system_json_status = SystemJsonStatus::Malformed;
        out.system_json_error = "system.json components must be an array";
        return;
    }
    const std::size_t comp_count = yyjson_arr_size(components_val);
    if (comp_count == 0 || comp_count > kMaxSystemJsonComponents) {
        out.system_json_status = SystemJsonStatus::Malformed;
        out.system_json_error = comp_count == 0
            ? "system.json components array must not be empty"
            : "system.json exceeds maximum component count";
        return;
    }

    struct DeclaredFile {
        std::string rel;
        std::string sha256;
        std::optional<std::uint64_t> size;
    };
    std::vector<DeclaredFile> declared_files;
    std::set<std::string> seen_paths;

    std::size_t ci = 0;
    std::size_t cc = 0;
    yyjson_val* comp_item = nullptr;
    yyjson_arr_foreach(components_val, ci, cc, comp_item) {
        if (!yyjson_is_obj(comp_item)) {
            out.system_json_status = SystemJsonStatus::Malformed;
            out.system_json_error = "component entry in system.json must be an object";
            return;
        }
        KaihenSystemComponent comp;
        if (!read_required_string(comp_item, "name", 128, comp.name) ||
            !read_required_string(comp_item, "version", 128, comp.version)) {
            out.system_json_status = SystemJsonStatus::Malformed;
            out.system_json_error = "component entry requires non-empty name and version";
            return;
        }
        auto* files_val = yyjson_obj_get(comp_item, "files");
        if (!yyjson_is_arr(files_val) || yyjson_arr_size(files_val) == 0) {
            out.system_json_status = SystemJsonStatus::Malformed;
            out.system_json_error = "component files must be a non-empty array";
            return;
        }
        out.declared_components.push_back(std::move(comp));

        std::size_t fi = 0;
        std::size_t fc = 0;
        yyjson_val* file_item = nullptr;
        yyjson_arr_foreach(files_val, fi, fc, file_item) {
            if (declared_files.size() >= kMaxSystemJsonFiles) {
                out.system_json_status = SystemJsonStatus::Malformed;
                out.system_json_error = "system.json exceeds maximum declared file count";
                return;
            }
            if (!yyjson_is_obj(file_item)) {
                out.system_json_status = SystemJsonStatus::Malformed;
                out.system_json_error = "component file entry must be an object";
                return;
            }
            std::string raw_path;
            std::string normalized_rel;
            if (!read_required_string(file_item, "path", 255, raw_path) ||
                !safe_kaihen_lib_rel(raw_path, normalized_rel) ||
                !seen_paths.insert(to_lower_ascii(normalized_rel)).second) {
                out.system_json_status = SystemJsonStatus::Malformed;
                out.system_json_error = "invalid, duplicate, or unsafe library path in system.json";
                return;
            }
            std::string expected_sha;
            if (!read_required_string(file_item, "sha256", 64, expected_sha) ||
                !is_lower_hex_64(to_lower_ascii(expected_sha))) {
                out.system_json_status = SystemJsonStatus::Malformed;
                out.system_json_error = "file entry in system.json requires a 64-char SHA-256 hex digest";
                return;
            }
            std::optional<std::uint64_t> expected_size;
            if (auto* size_val = yyjson_obj_get(file_item, "size")) {
                if (!yyjson_is_uint(size_val) || yyjson_get_uint(size_val) == 0) {
                    out.system_json_status = SystemJsonStatus::Malformed;
                    out.system_json_error = "file entry size in system.json must be a positive integer";
                    return;
                }
                expected_size = yyjson_get_uint(size_val);
            }
            out.declared_shared_libraries.push_back(normalized_rel);
            declared_files.push_back(DeclaredFile{std::move(normalized_rel), to_lower_ascii(expected_sha), expected_size});
        }
    }

    for (const auto& entry : declared_files) {
        const auto full_path = resolve_sdmc_path(entry.rel, root);
        FileMetadata meta;
        std::string stat_error;
        if (!has_safe_sdmc_path(full_path, root) ||
            !probe_file_metadata(full_path, meta, stat_error) || !meta.exists || meta.is_symlink ||
            !meta.is_regular || meta.size == 0) {
            out.missing_shared_libraries.push_back(entry.rel);
            continue;
        }
        const auto actual_size = meta.size;
        if (entry.size && actual_size != *entry.size) { out.mismatched_shared_libraries.push_back(entry.rel); continue; }
        std::string actual_sha;
        std::string sha_err;
        if (!sha256_file(full_path, actual_sha, sha_err) || !hex_equal(actual_sha, entry.sha256)) { out.mismatched_shared_libraries.push_back(entry.rel); }
    }

    if (!out.missing_shared_libraries.empty() || !out.mismatched_shared_libraries.empty()) {
        out.system_json_status = SystemJsonStatus::ChecksumMismatch;
        out.system_json_error = "shared library verification failed against system.json";
    } else {
        out.system_json_status = SystemJsonStatus::Verified;
    }
}

const char* system_json_label(SystemJsonStatus status) {
    switch (status) {
    case SystemJsonStatus::Unverified: return "unverified";
    case SystemJsonStatus::Missing: return "missing";
    case SystemJsonStatus::Malformed: return "malformed";
    case SystemJsonStatus::ChecksumMismatch: return "checksum_mismatch";
    case SystemJsonStatus::Verified: return "verified";
    }
    return "unverified";
}

std::string join_delim(const std::vector<std::string>& items, std::string_view delim) {
    std::string text;
    for (const auto& item : items) {
        if (!text.empty()) text += delim;
        text += item;
    }
    return text;
}

} // namespace

std::string KaihenDiagnosticsReport::format_runtime_summary() const {
    if (!runtime.queried) return "kaiHEN runtime: not queried.";
    const bool available = runtime.ro_session_available && runtime.hen_session_available && runtime.raw_rc == 0;
    std::string text = available && runtime.initialization_result == 0 ?
        "kaiHEN runtime: active" : "kaiHEN runtime: unavailable";
    if (available) {
        text += "\nHEN PID " + std::to_string(runtime.process_id) +
                ", protocol " + std::to_string(runtime.protocol_version) +
                " (compiled " + std::to_string(runtime.compiled_protocol_version) + ")";
        text += "\nInitialization Result: " + std::to_string(runtime.initialization_result);
        if (runtime.initialization_result != 0) text += " (initialization failed)";
    } else {
        if (!runtime.ro_session_available) text += " (ldr:ro unavailable)";
        text += ". Compiled protocol " + std::to_string(runtime.compiled_protocol_version);
        if (runtime.raw_rc != 0) text += ", IPC Result " + std::to_string(runtime.raw_rc);
    }
    if (!runtime.status_note.empty()) text += "\n" + runtime.status_note;
    if (runtime.hen_session_available) {
        text += "\nActive IPC plugins: ";
        text += runtime.published_plugins.empty() ? "none reported" : join_delim(runtime.published_plugins, ", ");
    }
    return text;
}

std::string KaihenDiagnosticsReport::format_system_json_summary() const {
    if (!sd.inspected && sd.system_json_status == SystemJsonStatus::Unverified &&
        sd.declared_shared_libraries.empty() && sd.system_json_error.empty()) {
        return "sdmc:/kaihen/system.json: unverified (verifying on background worker...).";
    }
    std::string text = "sdmc:/kaihen/system.json: ";
    text += system_json_label(sd.system_json_status);
    if (!sd.system_json_version.empty()) { text += " (manifest version " + sd.system_json_version + ")"; }
    text += ".";
    if (!sd.declared_components.empty()) {
        text += "\nComponents: ";
        for (std::size_t i = 0; i < sd.declared_components.size(); ++i) {
            if (i != 0) text += ", ";
            text += sd.declared_components[i].name + " " + sd.declared_components[i].version;
        }
    }
    if (!sd.declared_shared_libraries.empty()) { text += "\nDeclared files: " + join_delim(sd.declared_shared_libraries, ", "); }
    if (!sd.missing_shared_libraries.empty()) { text += "\nMissing files: " + join_delim(sd.missing_shared_libraries, ", "); }
    if (!sd.mismatched_shared_libraries.empty()) { text += "\nChecksum/size mismatch: " + join_delim(sd.mismatched_shared_libraries, ", "); }
    if (!sd.system_json_error.empty() &&
        (sd.system_json_status == SystemJsonStatus::Malformed ||
         sd.system_json_status == SystemJsonStatus::Unverified)) {
        text += " " + sd.system_json_error;
        if (text.back() != '.') text += '.';
    }
    text += "\nsdmc:/kaihen/lib/: ";
    text += sd.present_lib_files.empty() ? "none" : join_delim(sd.present_lib_files, ", ");
    text += "\nsdmc:/kaihen/plugins/: ";
    text += sd.present_plugin_files.empty() ? "none" : join_delim(sd.present_plugin_files, ", ");
    return text;
}

KaihenSdDiagnostics inspect_kaihen_sd_diagnostics(const std::filesystem::path& sdmc_root) {
    KaihenSdDiagnostics out;
    out.inspected = true;

    out.present_lib_files = sorted_regular_names(sdmc_root / "kaihen" / "lib");
    out.present_plugin_files = sorted_regular_names(sdmc_root / "kaihen" / "plugins");
    inspect_system_json(out, sdmc_root);
    return out;
}

} // namespace kaiupdater
