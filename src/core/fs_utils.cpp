#ifdef __SWITCH2__
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "kaiupdater/fs_utils.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdio.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <vector>

namespace kaiupdater {

namespace {

std::atomic<bool> g_force_fat_replace{false};

constexpr std::size_t kCrashTextLen = 96;
char g_crash_stage[kCrashTextLen] = {};
char g_crash_path_filter[kCrashTextLen] = {};
std::atomic<int> g_crash_occurrence{0};
std::atomic<int> g_crash_seen{0};
std::atomic<int> g_crash_enabled{0};

std::filesystem::path with_suffix(const std::filesystem::path& path, std::string_view suffix) {
    std::filesystem::path out = path;
    out += std::string(suffix);
    return out;
}

bool probe_exists(const std::filesystem::path& path, bool& out_exists, std::string& out_error) {
    std::error_code ec;
    out_exists = std::filesystem::exists(path, ec);
    if (ec) { out_error = "Failed probing " + path.string() + ": " + ec.message(); return false; }
    return true;
}

std::int64_t stat_mtime_ticks([[maybe_unused]] const std::filesystem::path& path, [[maybe_unused]] const struct stat& st) {
#if defined(__APPLE__)
    return st.st_mtimespec.tv_sec * 1000000000ll + st.st_mtimespec.tv_nsec;
#elif defined(__linux__)
    return st.st_mtim.tv_sec * 1000000000ll + st.st_mtim.tv_nsec;
#else
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(path, ec);
    return ec ? 0 : static_cast<std::int64_t>(time.time_since_epoch().count());
#endif
}

bool check_hook(const FsFaultHook& hook, std::string_view stage, std::string& out_error) {
    if (hook && !hook(stage)) { out_error = std::string("Injected filesystem fault at ") + std::string(stage); return false; }
    return true;
}

bool flush_sync_close(std::FILE* fp, const std::filesystem::path& path, std::string& out_error) {
    if (std::fflush(fp) != 0) { const int err = errno; std::fclose(fp); out_error = "Failed flushing file " + path.string() + ": " + std::strerror(err); return false; }
    const int fd = fileno(fp);
    if (fd >= 0 && ::fsync(fd) != 0) {
        const int err = errno;
        if (err != EINVAL && err != ENOTSUP && err != ENOSYS) {
            std::fclose(fp);
            out_error = "Failed syncing file " + path.string() + ": " + std::strerror(err);
            return false;
        }
    }
    if (std::fclose(fp) != 0) { const int err = errno; out_error = "Failed closing file " + path.string() + ": " + std::strerror(err); return false; }
    return true;
}

bool copy_file_verified(const std::filesystem::path& src,
                        const std::filesystem::path& dst,
                        std::string& out_error) {
    std::error_code ec;
    FileMetadata source_meta;
    if (!probe_file_metadata(src, source_meta, out_error) || !source_meta.exists ||
        !source_meta.is_regular) {
        if (out_error.empty()) out_error = "Cannot stat source file for copy";
        return false;
    }
    const auto src_size = source_meta.size;

    std::FILE* in = std::fopen(src.string().c_str(), "rb");
    if (!in) { out_error = "Cannot open source file for copy: " + src.string(); return false; }
    std::FILE* out = std::fopen(dst.string().c_str(), "wb");
    if (!out) { std::fclose(in); out_error = "Cannot open destination file for copy: " + dst.string(); return false; }

    std::uint64_t copied = 0;
#if defined(__linux__) && defined(SYS_copy_file_range)
    bool kernel_copy_failed = false;
    while (copied < src_size) {
        const auto n = ::syscall(SYS_copy_file_range, fileno(in), nullptr, fileno(out), nullptr, src_size - copied, 0);
        if (n > 0) { copied += static_cast<std::uint64_t>(n); continue; }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno != ENOSYS && errno != EINVAL && errno != EXDEV && errno != EPERM && errno != EOPNOTSUPP) kernel_copy_failed = true;
        break;
    }
    if (kernel_copy_failed) { std::fclose(in); std::fclose(out); std::filesystem::remove(dst, ec); out_error = "Write failure while copying file"; return false; }
#endif
    std::vector<char> buf(256u * 1024u);
    while (copied < src_size) {
        const std::size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n > 0) {
            if (std::fwrite(buf.data(), 1, n, out) != n) {
                std::fclose(in);
                std::fclose(out);
                std::filesystem::remove(dst, ec);
                out_error = "Write failure while copying file";
                return false;
            }
            copied += n;
        }
        if (n < buf.size()) {
            if (std::ferror(in)) { std::fclose(in); std::fclose(out); std::filesystem::remove(dst, ec); out_error = "Read failure while copying file"; return false; }
            break;
        }
    }

    std::fclose(in);
    if (!flush_sync_close(out, dst, out_error)) { std::filesystem::remove(dst, ec); return false; }
    if (copied != src_size) { std::filesystem::remove(dst, ec); out_error = "Copied byte count mismatch"; return false; }
    return true;
}

bool rename_or_copy(const std::filesystem::path& src,
                    const std::filesystem::path& dst,
                    std::string& out_error) {
    std::error_code ec;
    std::filesystem::rename(src, dst, ec);
    if (!ec) { return true; }
    // Cross-device fallback (or when rename isn't supported across mount points)
    std::filesystem::path part = dst;
    part += ".copytmp";
    std::filesystem::remove(part, ec);
    if (!copy_file_verified(src, part, out_error)) { return false; }
    ec.clear();
    std::filesystem::rename(part, dst, ec);
    if (ec) { std::filesystem::remove(part, ec); out_error = "Failed renaming copied temp file: " + ec.message(); return false; }
    std::filesystem::remove(src, ec);
    return true;
}

} // namespace

bool probe_file_metadata(const std::filesystem::path& path,
                         FileMetadata& out_metadata,
                         std::string& out_error) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            out_metadata = FileMetadata{};
            out_error.clear();
            return true;
        }
        out_error = "Failed to stat " + path.string() + ": " + std::strerror(errno);
        return false;
    }
    out_metadata.exists = true;
    out_metadata.is_regular = S_ISREG(st.st_mode);
    out_metadata.is_directory = S_ISDIR(st.st_mode);
    out_metadata.is_symlink = S_ISLNK(st.st_mode);
    out_metadata.size = out_metadata.is_regular ? static_cast<std::uint64_t>(st.st_size) : 0;
    out_metadata.mtime_ticks = stat_mtime_ticks(path, st);
    out_error.clear();
    return true;
}

void set_force_fat_style_replace(bool enabled) {
    g_force_fat_replace.store(enabled, std::memory_order_release);
}

bool force_fat_style_replace() {
    return g_force_fat_replace.load(std::memory_order_acquire);
}

void set_process_crash_stage(std::string_view stage,
                             int occurrence,
                             std::string_view path_filter) {
    const auto copy_text = [](char* dest, std::string_view text) {
        const std::size_t n = text.size() < (kCrashTextLen - 1) ? text.size() : (kCrashTextLen - 1);
        if (n > 0) { std::memcpy(dest, text.data(), n); }
        dest[n] = '\0';
    };
    g_crash_enabled.store(0, std::memory_order_release);
    copy_text(g_crash_stage, stage);
    copy_text(g_crash_path_filter, path_filter);
    g_crash_seen.store(0, std::memory_order_release);
    g_crash_occurrence.store(occurrence, std::memory_order_release);
    if (!stage.empty() && occurrence > 0) { g_crash_enabled.store(1, std::memory_order_release); }
}

void crash_process_if_stage(std::string_view stage, const std::filesystem::path& path) {
    if (g_crash_enabled.load(std::memory_order_acquire) == 0) { return; }
    if (stage != std::string_view(g_crash_stage)) { return; }
    if (g_crash_path_filter[0] != '\0') {
        const std::string rendered = path.generic_string();
        if (rendered.find(g_crash_path_filter) == std::string::npos) { return; }
    }
    const int seen = g_crash_seen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (seen == g_crash_occurrence.load(std::memory_order_acquire)) { _exit(kProcessCrashExitCode); }
}

bool metadata_sidecar_exists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(with_suffix(path, ".prev"), ec) ||
           std::filesystem::exists(with_suffix(path, ".tmp"), ec) ||
           static_cast<bool>(ec);
}

bool discard_metadata_predecessor(const std::filesystem::path& path, std::string& out_error) {
    const std::filesystem::path prev = with_suffix(path, ".prev");
    std::error_code ec;
    if (!std::filesystem::exists(prev, ec)) {
        if (ec) { out_error = "Failed probing metadata predecessor: " + ec.message(); return false; }
        out_error.clear();
        return true;
    }
    std::filesystem::remove(prev, ec);
    if (ec || std::filesystem::exists(prev)) {
        out_error = "Failed removing metadata predecessor " + prev.string() +
                    (ec ? (": " + ec.message()) : "");
        return false;
    }
    out_error.clear();
    return true;
}

MetadataReconcileResult reconcile_metadata_file(const std::filesystem::path& path) {
    MetadataReconcileResult out;
    const std::filesystem::path prev = with_suffix(path, ".prev");
    const std::filesystem::path tmp = with_suffix(path, ".tmp");
    bool has_primary = false;
    bool has_prev = false;
    bool has_tmp = false;
    if (!probe_exists(path, has_primary, out.error) ||
        !probe_exists(prev, has_prev, out.error) ||
        !probe_exists(tmp, has_tmp, out.error)) {
        out.presence = MetadataPresence::Unresolved;
        return out;
    }

    if (!has_primary && !has_prev && !has_tmp) { out.presence = MetadataPresence::Absent; return out; }

    // Rename onto the primary is the commit point. A crash after
    // `primary → .prev` and before `.tmp → primary` leaves the previous
    // bytes only in `.prev`. Restore them and drop the uncommitted temp.
    if (!has_primary && has_prev) {
        std::error_code ec;
        std::filesystem::rename(prev, path, ec);
        if (ec) { out.presence = MetadataPresence::Unresolved; out.error = "Failed restoring metadata from " + prev.string() + ": " + ec.message(); return out; }
        has_primary = true;
        has_prev = false;
    }

    if (has_primary && has_tmp) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        if (ec || std::filesystem::exists(tmp)) {
            out.presence = MetadataPresence::Unresolved;
            out.error = "Failed removing uncommitted metadata temp " + tmp.string();
            return out;
        }
        has_tmp = false;
    }

    if (!has_primary && has_tmp) {
        out.presence = MetadataPresence::Unresolved;
        out.error = "Uncommitted metadata temp exists without a committed file: " + tmp.string();
        return out;
    }

    out.presence = has_primary ? MetadataPresence::Ready : MetadataPresence::Absent;
    out.error.clear();
    return out;
}

bool read_file_bounded(const std::filesystem::path& path,
                       std::size_t max_bytes,
                       std::string& out_text,
                       std::string& out_error,
                       const FileMetadata* probed_metadata) {
    FileMetadata probed;
    const FileMetadata& meta = probed_metadata ? *probed_metadata : probed;
    if (!probed_metadata &&
        (!probe_file_metadata(path, probed, out_error) || !probed.exists || !probed.is_regular)) {
        if (out_error.empty()) out_error = "Cannot stat file: " + path.string();
        return false;
    }
    if (!meta.exists || !meta.is_regular) { out_error = "Cannot stat file: " + path.string(); return false; }
    if (meta.size > max_bytes) { out_error = "File exceeds maximum allowed size: " + path.string(); return false; }
    std::FILE* fp = std::fopen(path.string().c_str(), "rb");
    if (!fp) { out_error = "Cannot open file: " + path.string(); return false; }
    out_text.resize(static_cast<std::size_t>(meta.size));
    if (meta.size > 0 && std::fread(out_text.data(), 1, out_text.size(), fp) != out_text.size()) {
        std::fclose(fp);
        out_error = "Failed reading file: " + path.string();
        return false;
    }
    std::fclose(fp);
    out_error.clear();
    return true;
}

bool write_file_atomic(const std::filesystem::path& path,
                       std::string_view content,
                       std::string& out_error,
                       const FsFaultHook& fault_hook) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) { out_error = "Failed creating directory: " + path.parent_path().string(); return false; }
    }

    const std::filesystem::path tmp = with_suffix(path, ".tmp");
    const std::filesystem::path prev = with_suffix(path, ".prev");
    bool primary_exists = false;
    bool prev_exists = false;
    bool tmp_exists = false;
    if (!probe_exists(path, primary_exists, out_error) ||
        !probe_exists(prev, prev_exists, out_error) ||
        !probe_exists(tmp, tmp_exists, out_error)) {
        return false;
    }
    // Never destroy recovery metadata left by a crashed replace.
    if (prev_exists || (!primary_exists && tmp_exists)) { out_error = "Unresolved recovery metadata exists for " + path.string(); return false; }
    if (tmp_exists) {
        std::filesystem::remove(tmp, ec);
        if (ec || std::filesystem::exists(tmp)) { out_error = "Failed clearing uncommitted temp file: " + tmp.string(); return false; }
    }

    std::FILE* fp = std::fopen(tmp.string().c_str(), "wb");
    if (!fp) { out_error = "Unable to open temp file for write: " + tmp.string(); return false; }
    if (!content.empty() && std::fwrite(content.data(), 1, content.size(), fp) != content.size()) {
        std::fclose(fp);
        std::filesystem::remove(tmp, ec);
        out_error = "Failed writing temp file: " + tmp.string();
        return false;
    }
    if (!flush_sync_close(fp, tmp, out_error)) { std::filesystem::remove(tmp, ec); return false; }

    if (!check_hook(fault_hook, "write_before_swap", out_error)) { std::filesystem::remove(tmp, ec); return false; }
    crash_process_if_stage("write_before_swap", path);

    // POSIX rename replaces an existing destination atomically. FAT/exFAT
    // refuses that overwrite, so tests can force the preserve-and-swap path.
    const bool force_fat = primary_exists && (force_fat_style_replace() || static_cast<bool>(fault_hook));
    if (!force_fat) {
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (!ec) { out_error.clear(); return true; }
        if (!primary_exists) {
            const std::string rename_error = ec.message();
            std::filesystem::remove(tmp, ec);
            out_error = "Failed moving file into place: " + rename_error;
            return false;
        }
    }

    if (!primary_exists) { std::filesystem::remove(tmp, ec); out_error = "Failed moving file into place"; return false; }

    ec.clear();
    std::filesystem::rename(path, prev, ec);
    if (ec) { std::filesystem::remove(tmp, ec); out_error = "Failed preserving existing file before replacement: " + ec.message(); return false; }

    // Process death here must leave `.prev` in place. Do not roll it back.
    crash_process_if_stage("write_after_prev_backup", path);

    if (!check_hook(fault_hook, "write_after_prev_backup", out_error)) {
        std::error_code rb_ec;
        std::filesystem::rename(prev, path, rb_ec);
        std::filesystem::remove(tmp, ec);
        if (rb_ec) { out_error += " (failed restoring previous file: " + rb_ec.message() + ")"; }
        return false;
    }

    ec.clear();
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::error_code rb_ec;
        std::filesystem::rename(prev, path, rb_ec);
        std::filesystem::remove(tmp, ec);
        if (rb_ec) {
            out_error = "Failed replacing file (" + ec.message() +
                        ") and failed restoring previous file (" + rb_ec.message() + ")";
        } else {
            out_error = "Failed replacing file (previous file restored): " + ec.message();
        }
        return false;
    }

    crash_process_if_stage("write_after_promote", path);

    std::filesystem::remove(prev, ec);
    if (ec || std::filesystem::exists(prev)) {
        // Primary already holds the new bytes. Report failure so the caller
        // does not delete that primary while `.prev` could be restored later.
        out_error = "Replaced file but failed removing predecessor " + prev.string();
        return false;
    }
    out_error.clear();
    return true;
}

bool move_file_safe(const std::filesystem::path& src,
                    const std::filesystem::path& dst,
                    std::string& out_error,
                    bool allow_overwrite,
                    const FsFaultHook& fault_hook) {
    std::error_code ec;
    FileMetadata source_meta;
    std::string stat_error;
    if (!probe_file_metadata(src, source_meta, stat_error) || !source_meta.exists ||
        !source_meta.is_regular) {
        out_error = "Source file missing for move: " + src.string();
        return false;
    }

    if (dst.has_parent_path()) {
        std::filesystem::create_directories(dst.parent_path(), ec);
        if (ec) { out_error = "Failed creating destination directory: " + ec.message(); return false; }
    }

    const bool dst_exists = std::filesystem::exists(dst, ec);
    if (ec) { out_error = "Failed probing destination path: " + ec.message(); return false; }
    if (dst_exists && !allow_overwrite) { out_error = "Destination already exists: " + dst.string(); return false; }

    if (!check_hook(fault_hook, "move_before_swap", out_error)) { return false; }

    if (!dst_exists) {
        if (!rename_or_copy(src, dst, out_error)) { return false; }
        out_error.clear();
        return true;
    }

    const std::filesystem::path prev = with_suffix(dst, ".prev");
    bool prev_exists = false;
    if (!probe_exists(prev, prev_exists, out_error)) { return false; }
    if (prev_exists) { out_error = "Unresolved recovery metadata exists for " + dst.string(); return false; }

    // Overwrite path: attempt POSIX atomic rename first unless the FAT
    // sequence is required (fault hook or forced non-overwriting replace).
    if (!fault_hook && !force_fat_style_replace()) {
        ec.clear();
        std::filesystem::rename(src, dst, ec);
        if (!ec) { out_error.clear(); return true; }
    }

    ec.clear();
    std::filesystem::rename(dst, prev, ec);
    if (ec) { out_error = "Failed preserving destination before overwrite: " + ec.message(); return false; }

    crash_process_if_stage("move_after_prev_backup", dst);

    if (!check_hook(fault_hook, "move_after_prev_backup", out_error) ||
        !rename_or_copy(src, dst, out_error)) {
        std::string rb_err;
        if (!rename_or_copy(prev, dst, rb_err)) {
            out_error += " (additionally failed restoring .prev: " + rb_err + ")";
        } else {
            out_error += " (destination restored from .prev)";
        }
        return false;
    }

    std::filesystem::remove(prev, ec);
    out_error.clear();
    return true;
}

bool available_storage_bytes(const std::filesystem::path& path,
                             std::uint64_t& out_bytes,
                             std::string& out_error) {
    std::error_code ec;
    std::filesystem::path probe = path;
    while (!probe.empty() && !std::filesystem::exists(probe, ec)) {
        const auto parent = probe.parent_path();
        if (parent == probe) break;
        probe = parent;
    }
    if (probe.empty()) { probe = "/"; }
    const std::filesystem::space_info info = std::filesystem::space(probe, ec);
    if (ec) { out_error = "Unable to query available storage space: " + ec.message(); return false; }
    out_bytes = static_cast<std::uint64_t>(info.available);
    out_error.clear();
    return true;
}

} // namespace kaiupdater
