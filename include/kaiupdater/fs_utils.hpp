#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace kaiupdater {

/// Fault-injection hook for testing persistence/swap failure boundaries cleanly.
/// Returning false simulates an I/O or rename failure at `stage` and rolls back.
using FsFaultHook = std::function<bool(std::string_view stage)>;

/// Exit status used when a host crash-recovery test terminates inside a replace.
inline constexpr int kProcessCrashExitCode = 86;

/// Result of reconciling `path`, `path.prev`, and `path.tmp`.
/// The commit point is a completed rename of `.tmp` onto `path`.
enum class MetadataPresence {
    Absent,
    Ready,
    Unresolved,
};

struct MetadataReconcileResult {
    MetadataPresence presence = MetadataPresence::Absent;
    std::string error;
};

struct FileMetadata {
    bool exists = false;
    bool is_regular = false;
    bool is_directory = false;
    bool is_symlink = false;
    std::uint64_t size = 0;
    std::int64_t mtime_ticks = 0;
};

/// Captures type, size, and modification time in one metadata probe.
bool probe_file_metadata(const std::filesystem::path& path,
                         FileMetadata& out_metadata,
                         std::string& out_error);

/// Restores a missing primary from `.prev` and drops an uncommitted `.tmp`
/// once a committed primary is present. A lone `.tmp` is left in place.
MetadataReconcileResult reconcile_metadata_file(const std::filesystem::path& path);

bool metadata_sidecar_exists(const std::filesystem::path& path);
bool discard_metadata_predecessor(const std::filesystem::path& path, std::string& out_error);

/// Host-test seam. Forces the non-overwriting replace sequence
/// (rename destination to `.prev`, then rename `.tmp` into place).
void set_force_fat_style_replace(bool enabled);
bool force_fat_style_replace();

/// Host-test seam. `_exit(kProcessCrashExitCode)` at the matching stage
/// without rollback. `occurrence` counts matches of `stage` whose path
/// contains `path_filter` (empty filter matches every path).
void set_process_crash_stage(std::string_view stage,
                             int occurrence = 1,
                             std::string_view path_filter = {});
void crash_process_if_stage(std::string_view stage, const std::filesystem::path& path);

bool read_file_bounded(const std::filesystem::path& path,
                       std::size_t max_bytes,
                       std::string& out_text,
                       std::string& out_error,
                       const FileMetadata* probed_metadata = nullptr);

/// Non-destructive file replacement: writes & flushes temp file, attempts rename,
/// and if destination exists on filesystems disallowing overwrite-rename, preserves
/// `<path>.prev` before swapping and restores `<path>.prev` if swap fails.
bool write_file_atomic(const std::filesystem::path& path,
                       std::string_view content,
                       std::string& out_error,
                       const FsFaultHook& fault_hook = nullptr);

/// Non-destructive move with optional overwrite preservation (`<dst>.prev`),
/// flush/sync verification for cross-device copy fallback, and rollback if promotion fails.
bool move_file_safe(const std::filesystem::path& src,
                    const std::filesystem::path& dst,
                    std::string& out_error,
                    bool allow_overwrite = true,
                    const FsFaultHook& fault_hook = nullptr);

/// Queries available free space in bytes at `path` (via statvfs / fsdev_statvfs).
bool available_storage_bytes(const std::filesystem::path& path,
                             std::uint64_t& out_bytes,
                             std::string& out_error);

} // namespace kaiupdater
