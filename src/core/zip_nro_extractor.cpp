#ifdef __SWITCH2__
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "kaiupdater/zip_nro_extractor.hpp"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <unordered_set>

#include <sys/stat.h>
#include <unistd.h>
#include <zip.h>

#include "kaiupdater/json_helpers.hpp"
#include "kaiupdater/sha256.hpp"

namespace kaiupdater {

namespace {

bool is_documentation_name(std::string_view lower_base) {
    std::string_view stem(lower_base);
    if (stem.ends_with(".md")) {
        stem.remove_suffix(3);
    } else if (stem.ends_with(".txt")) {
        stem.remove_suffix(4);
    }
    return stem == "readme" || stem == "license" || stem == "licence" ||
           stem == "copying" || stem == "changelog" || stem == "notice";
}

bool path_is_safe(std::string_view name, std::string& err) {
    if (name.empty()) {
        err = "ZIP entry has an empty name";
        return false;
    }
    if (name.find('\\') != std::string_view::npos) {
        err = "ZIP entry path contains a backslash";
        return false;
    }
    if (name.find(':') != std::string_view::npos) {
        err = "ZIP entry path contains a drive letter or colon";
        return false;
    }
    if (name.front() == '/') {
        err = "ZIP entry path is absolute";
        return false;
    }
    std::size_t pos = 0;
    while (pos < name.size()) {
        const std::size_t slash = name.find('/', pos);
        const std::string_view seg = slash == std::string_view::npos
            ? name.substr(pos)
            : name.substr(pos, slash - pos);
        if (seg.empty()) {
            err = "ZIP entry path is absolute or has an empty segment";
            return false;
        }
        if (seg == "." || seg == "..") {
            err = "ZIP entry path contains '.' or '..'";
            return false;
        }
        for (const unsigned char ch : seg) {
            if (ch < 0x20 || ch == 0x7F || ch == 0) {
                err = "ZIP entry path contains a control character";
                return false;
            }
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
        if (pos == name.size()) {
            break;
        }
    }
    return true;
}

bool protected_nro_member(std::string_view name) {
    const std::string lower = to_lower_ascii(name);
    if (lower.find("/kaihen/") != std::string::npos ||
        lower.find("/atmosphere/") != std::string::npos ||
        lower.find("/bootloader/") != std::string::npos ||
        lower.rfind("kaihen/", 0) == 0 ||
        lower.rfind("atmosphere/", 0) == 0 ||
        lower.rfind("bootloader/", 0) == 0) {
        return true;
    }
    const auto slash = lower.rfind('/');
    const std::string base = slash == std::string::npos ? lower : lower.substr(slash + 1);
    if (base == "hbmenu.nro" || base == "kaiupdater.nro") {
        return true;
    }
    if (base.size() >= 7 && base.compare(base.size() - 7, 7, "-plugin") == 0) {
        return true;
    }
    return false;
}

struct FileCloser {
    void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};

std::string zip_failure(std::string_view operation, zip_error_t* error) {
    return std::string(operation) + ": " + zip_error_strerror(error) + " [libzip " +
           zip_libzip_version() + ", code " + std::to_string(zip_error_code_zip(error)) +
           ", detail " + std::to_string(zip_error_code_system(error)) + "]";
}

bool allowed_type(zip_t* archive, zip_uint64_t index, bool directory) {
    zip_uint8_t host;
    zip_uint32_t attributes;
    if (zip_file_get_external_attributes(archive, index, 0, &host, &attributes) != 0) {
        return false;
    }
    if (host == ZIP_OPSYS_UNIX || host == ZIP_OPSYS_OS_X) {
        const auto type = (attributes >> 16) & S_IFMT;
        return type == 0 || type == (directory ? S_IFDIR : S_IFREG);
    }
    // The DOS volume-label bit denotes a special entry, independently of the host OS.
    return (attributes & 0x08) == 0;
}

} // namespace

bool extract_single_nro_from_zip(const std::filesystem::path& zip_path,
                                 const std::filesystem::path& dest_staging_file_path,
                                 std::string_view expected_member_path,
                                 std::string_view expected_extracted_nro_sha256,
                                 const ZipExtractLimits& limits,
                                 std::string& out_extracted_sha256,
                                 std::uint64_t& out_extracted_size,
                                 std::string& out_error) {
    out_extracted_sha256.clear();
    out_extracted_size = 0;
    std::error_code fs_error;
    std::filesystem::remove(dest_staging_file_path, fs_error);
    const auto reject = [&](std::string error) {
        out_error = std::move(error);
        return false;
    };

    if (limits.max_entries == 0 || limits.max_entries > kMaxZipEntriesCeiling) {
        return reject("ZIP max_entries exceeds the compiled Contract 1 ceiling");
    }
    const auto expected_hash = normalize_sha256_hex(expected_extracted_nro_sha256);
    if (!expected_extracted_nro_sha256.empty() && !expected_hash) {
        return reject("expected_extracted_nro_sha256 is not valid SHA-256");
    }

    // Open through the same stdio path used to stage and hash the SD file.
    std::unique_ptr<std::FILE, FileCloser> file(std::fopen(zip_path.c_str(), "rb"));
    if (!file) return reject("Could not open the staged ZIP file (errno " + std::to_string(errno) + ")");

    zip_error_t error;
    zip_error_init(&error);
    std::unique_ptr<zip_source_t, decltype(&zip_source_free)> source(
        zip_source_filep_create(file.get(), 0, ZIP_LENGTH_TO_END, &error), zip_source_free);
    if (!source) {
        out_error = zip_failure("ZIP file source", &error);
        zip_error_fini(&error);
        return false;
    }
    file.release();
    std::unique_ptr<zip_t, decltype(&zip_discard)> archive(
        zip_open_from_source(source.get(), ZIP_RDONLY | ZIP_CHECKCONS, &error), zip_discard);
    if (!archive) out_error = zip_failure("ZIP archive open", &error);
    zip_error_fini(&error);
    if (!archive) return false;
    source.release();

    const auto count = zip_get_num_entries(archive.get(), 0);
    if (count < 0 || static_cast<std::uint64_t>(count) > limits.max_entries) {
        return reject("ZIP entry count exceeds the Contract 1 limit");
    }

    std::unordered_set<std::string> paths;
    paths.reserve(static_cast<std::size_t>(count));
    std::uint64_t total_size = 0;
    zip_stat_t nro{};
    bool found_nro = false;
    for (zip_uint64_t index = 0; index < static_cast<zip_uint64_t>(count); ++index) {
        zip_stat_t entry;
        constexpr auto fields = ZIP_STAT_NAME | ZIP_STAT_INDEX | ZIP_STAT_SIZE | ZIP_STAT_COMP_SIZE |
                                ZIP_STAT_COMP_METHOD | ZIP_STAT_ENCRYPTION_METHOD;
        if (zip_stat_index(archive.get(), index, ZIP_FL_ENC_RAW, &entry) != 0) {
            return reject(zip_failure("ZIP member metadata", zip_get_error(archive.get())));
        }
        if ((entry.valid & fields) != fields || !entry.name) {
            return reject("Invalid ZIP entry metadata");
        }
        if (entry.encryption_method != ZIP_EM_NONE) {
            return reject("Encrypted ZIP entries are not supported");
        }
        if (entry.comp_method != ZIP_CM_STORE && entry.comp_method != ZIP_CM_DEFLATE) {
            return reject("Unsupported ZIP compression method");
        }
        if (entry.comp_method == ZIP_CM_STORE && entry.comp_size != entry.size) {
            return reject("Stored ZIP entry compressed and uncompressed sizes differ");
        }
        const std::string_view name = entry.name;
        // libzip guesses UTF-8 and converts legacy CP437. Contract 1 requires UTF-8 as stored.
        const char* decoded = zip_get_name(archive.get(), index, ZIP_FL_ENC_GUESS);
        if (!decoded || name != decoded) {
            return reject("ZIP entry path is not UTF-8");
        }
        if (!path_is_safe(name, out_error)) {
            return false;
        }
        const bool directory = name.ends_with('/');
        if (!allowed_type(archive.get(), index, directory) || (directory && entry.size != 0)) {
            return reject("ZIP entry is a symlink or unsupported file type");
        }

        const auto path = directory ? name.substr(0, name.size() - 1) : name;
        const std::string lower_path = to_lower_ascii(path);
        if (!paths.insert(lower_path).second) {
            return reject("ZIP contains a case-insensitive duplicate path");
        }
        if (entry.size > limits.max_total_uncompressed_bytes - total_size) {
            return reject("ZIP uncompressed size exceeds the Contract 1 limit");
        }
        total_size += entry.size;
        if (directory) {
            continue;
        }

        if (!ascii_iends_with(lower_path, ".nro")) {
            const std::string_view lower_view(lower_path);
            const auto slash = lower_view.rfind('/');
            const auto base = slash == std::string_view::npos ? lower_view : lower_view.substr(slash + 1);
            if (!is_documentation_name(base)) {
                return reject("Multi-file resource archive is not supported in Contract 1");
            }
            continue;
        }
        if (found_nro) {
            return reject("ZIP archive contains more than one .nro member");
        }
        if (entry.size > limits.max_single_nro_uncompressed_bytes) {
            return reject("NRO uncompressed size exceeds the Contract 1 limit");
        }
        if (entry.comp_size > 4096 &&
            (limits.max_expansion_ratio == 0 ||
             (entry.size > 0 && (entry.size - 1) / limits.max_expansion_ratio >= entry.comp_size))) {
            return reject("ZIP expansion ratio exceeds the Contract 1 limit");
        }
        nro = entry;
        found_nro = true;
    }

    if (!found_nro) {
        return reject("ZIP archive does not contain exactly one .nro member");
    }
    if (protected_nro_member(nro.name)) {
        return reject("ZIP .nro member targets a protected component");
    }
    if (!expected_member_path.empty() && expected_member_path != nro.name) {
        return reject("ZIP .nro member path does not match expected_zip_nro_member");
    }

    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> member(
        zip_fopen_index(archive.get(), nro.index, 0), zip_fclose);
    if (!member) {
        return reject(zip_failure("ZIP member open", zip_get_error(archive.get())));
    }
    std::filesystem::create_directories(dest_staging_file_path.parent_path(), fs_error);
    std::unique_ptr<std::FILE, FileCloser> output(std::fopen(dest_staging_file_path.c_str(), "wb"));
    if (!output) {
        return reject("Failed to create extracted NRO staging file");
    }

    const auto fail = [&](std::string error) {
        output.reset();
        std::filesystem::remove(dest_staging_file_path, fs_error);
        return reject(std::move(error));
    };

    Sha256 hasher;
    std::uint64_t written = 0;
    constexpr std::size_t kBufferSize = 64 * 1024;
    const auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(kBufferSize);
    for (;;) {
        const auto bytes = zip_fread(member.get(), buffer.get(), kBufferSize);
        if (bytes < 0) {
            return fail(zip_failure("Invalid ZIP member data (size or CRC-32)", zip_file_get_error(member.get())));
        }
        if (bytes == 0) {
            break;
        }
        const auto size = static_cast<std::size_t>(bytes);
        if (size > nro.size - written) {
            return fail("Extracted NRO size or CRC-32 does not match the central directory");
        }
        if (std::fwrite(buffer.get(), 1, size, output.get()) != size) {
            return fail("Failed writing extracted NRO");
        }
        hasher.update(std::span(buffer.get(), size));
        written += size;
    }
    if (zip_fclose(member.release()) != 0 || written != nro.size) {
        return fail("Extracted NRO size or CRC-32 does not match the central directory");
    }

    const auto actual_hash = hasher.finalize_hex();
    if (expected_hash && actual_hash != *expected_hash) {
        return fail("Extracted NRO SHA-256 does not match expected_extracted_nro_sha256");
    }
    if (std::fflush(output.get()) != 0 || ::fsync(fileno(output.get())) != 0) {
        return fail("Failed to sync extracted NRO staging file");
    }
    if (std::fclose(output.release()) != 0) {
        return fail("Failed to close extracted NRO staging file");
    }
    out_extracted_sha256 = actual_hash;
    out_extracted_size = written;
    return true;
}

} // namespace kaiupdater
