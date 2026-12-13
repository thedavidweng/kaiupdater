#include "kaiupdater/installer.hpp"

#include <cstdlib>
#include <cstdio>
#include <unistd.h>

#include "kaiupdater/nro_parser.hpp"
#include "kaiupdater/transaction_journal.hpp"
#include "kaiupdater/sha256.hpp"
#include "kaiupdater/zip_nro_extractor.hpp"

namespace kaiupdater {

namespace {

struct ZipInstallHints {
    std::string member;
    std::string extracted_sha256;
};

ZipInstallHints zip_hints_from_asset(const ReleaseAsset& asset) {
    ZipInstallHints hints;
    constexpr std::string_view kPrefix = "kaiupdater-zip-nro;";
    const std::string_view text = asset.content_type;
    if (text.compare(0, kPrefix.size(), kPrefix) != 0) {
        return hints;
    }
    std::size_t pos = kPrefix.size();
    while (pos < text.size()) {
        const std::size_t semi = text.find(';', pos);
        const std::string_view field = text.substr(pos, semi == std::string_view::npos ? std::string_view::npos : semi - pos);
        constexpr std::string_view kMember = "member=";
        constexpr std::string_view kSha = "nro_sha256=";
        if (field.compare(0, kMember.size(), kMember) == 0) {
            hints.member = std::string(field.substr(kMember.size()));
        } else if (field.compare(0, kSha.size(), kSha) == 0) {
            hints.extracted_sha256 = std::string(field.substr(kSha.size()));
        }
        if (semi == std::string_view::npos) {
            break;
        }
        pos = semi + 1;
    }
    return hints;
}

} // namespace

std::string single_nro_zip_content_type(std::string_view expected_member_path,
                                        std::string_view expected_extracted_nro_sha256) {
    std::string out = "kaiupdater-zip-nro";
    if (!expected_member_path.empty()) {
        out += ";member=";
        out.append(expected_member_path);
    }
    if (!expected_extracted_nro_sha256.empty()) {
        out += ";nro_sha256=";
        out.append(expected_extracted_nro_sha256);
    }
    return out;
}

namespace {

constexpr std::uint64_t kStorageMarginBytes = 512u * 1024u; // 512 KiB headroom for metadata/FAT

bool file_matches_sha256(const std::filesystem::path& path, const std::string& expected_hex) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || expected_hex.empty()) {
        return false;
    }
    std::string actual;
    std::string err;
    return sha256_file(path, actual, err) && actual == expected_hex;
}

bool persist_state_record(const TransactionJournal& j,
                          const std::filesystem::path& sdmc_root,
                          InstallStateStore* state,
                          const std::filesystem::path* state_path,
                          std::string& out_error) {
    if (!state || !state_path) {
        return true;
    }
    InstallStateStore disk;
    if (!disk.load(*state_path, out_error)) {
        out_error = "Refusing to overwrite unreadable state.json: " + out_error;
        return false;
    }
    state->merge_missing_from(disk);
    InstallationRecord rec;
    rec.canonical_target_rel = j.canonical_target_rel;
    rec.package_id = j.package_id;
    rec.github_repo_id = j.github_repo_id;
    rec.nacp_version = j.nacp_version;
    rec.repo = j.repo;
    rec.target_path = j.canonical_target_rel;
    rec.release_id = j.release_id;
    rec.release_tag = j.release_tag;
    rec.asset_id = j.asset_id;
    rec.asset_name = j.asset_name;
    rec.installed_paths = {j.canonical_target_rel};
    rec.installed_sha256 = j.staged_sha256;
    rec.installed_at = j.installed_at;
    const bool replace_case_equivalent = count_physical_case_matches(sdmc_root, j.canonical_target_rel) <= 1;
    state->upsert(std::move(rec), replace_case_equivalent);
    return state->save(*state_path, out_error);
}

bool validate_expected_local_before_backup(const ManagedAppStatus& app,
                                           const std::filesystem::path& target_abs,
                                           bool& out_exists,
                                           std::string& out_orig_hash,
                                           std::string& out_error) {
    std::error_code ec;
    out_exists = std::filesystem::exists(target_abs, ec);
    if (ec) {
        out_error = "Failed probing destination before install: " + ec.message();
        return false;
    }
    if (out_exists && !std::filesystem::is_regular_file(target_abs, ec)) {
        out_error = "Destination exists and is not a regular file";
        return false;
    }

    if (out_exists != app.local.installed) {
        out_error = "Target presence changed externally since check; refresh before installing";
        return false;
    }

    if (out_exists) {
        if (!sha256_file(target_abs, out_orig_hash, out_error)) {
            return false;
        }
        if (out_orig_hash != app.local.disk_sha256) {
            out_error = "Target modified externally since check; refresh and review before updating";
            return false;
        }
    } else {
        out_orig_hash.clear();
    }
    return true;
}

} // namespace

std::string make_transaction_id(std::string_view repo_id,
                                std::string_view target_rel,
                                std::uint64_t now_epoch,
                                std::uint64_t sequence,
                                std::uint64_t pid,
                                std::uint64_t nonce,
                                int attempt) {
    std::string material;
    material.reserve(repo_id.size() + target_rel.size() + 128);
    material.append(repo_id);
    material.push_back('|');
    material.append(target_rel);
    material.push_back('|');
    material.append(std::to_string(now_epoch));
    material.push_back('|');
    material.append(std::to_string(sequence));
    material.push_back('|');
    material.append(std::to_string(pid));
    material.push_back('|');
    material.append(std::to_string(nonce));
    material.push_back('|');
    material.append(std::to_string(attempt));
    return sha256_hex(material).substr(0, 16);
}

std::string transaction_stage_rel(std::string_view tx_id) {
    return std::string("config/kaiupdater/tmp/tx_") + std::string(tx_id) + "_stage.part";
}

std::string transaction_backup_rel(std::string_view tx_id) {
    return std::string("config/kaiupdater/tmp/tx_") + std::string(tx_id) + "_backup.bak";
}

TransactionInstaller::TransactionInstaller(std::filesystem::path sdmc_root,
                                           std::string self_nro_rel_path,
                                           StorageQueryFn storage_query)
    : sdmc_root_(std::move(sdmc_root)),
      self_nro_rel_path_(std::move(self_nro_rel_path)),
      storage_query_(storage_query ? std::move(storage_query) : StorageQueryFn(available_storage_bytes)) {}

void TransactionInstaller::set_install_plan(const InstallPlan& plan) {
    install_plan_ = plan;
}

std::filesystem::path TransactionInstaller::journal_path() const {
    return resolve_sdmc_path("config/kaiupdater/journal.json", sdmc_root_);
}

std::filesystem::path TransactionInstaller::tmp_dir() const {
    return resolve_sdmc_path("config/kaiupdater/tmp", sdmc_root_);
}

bool TransactionInstaller::has_unresolved_journal() const {
    std::error_code ec;
    const std::filesystem::path jpath = journal_path();
    if (std::filesystem::exists(jpath, ec) || ec || metadata_sidecar_exists(jpath)) {
        return true;
    }
    const std::filesystem::path state_path = resolve_sdmc_path("config/kaiupdater/state.json", sdmc_root_);
    return metadata_sidecar_exists(state_path);
}

RecoveryOutcome TransactionInstaller::recover_pending_transactions(InstallStateStore* state,
                                                                   const std::filesystem::path* state_path) {
    RecoveryOutcome out;
    if (state_path) {
        const MetadataReconcileResult state_meta = reconcile_metadata_file(*state_path);
        if (state_meta.presence == MetadataPresence::Unresolved) {
            out.status = RecoveryStatus::Failed;
            out.recovery_required = true;
            out.error = state_meta.error.empty()
                ? "Unresolved state.json recovery metadata"
                : state_meta.error;
            return out;
        }
    }

    const std::filesystem::path jpath = journal_path();
    const MetadataReconcileResult journal_meta = reconcile_metadata_file(jpath);
    if (journal_meta.presence == MetadataPresence::Unresolved) {
        out.status = RecoveryStatus::Failed;
        out.recovery_required = true;
        out.error = journal_meta.error.empty()
            ? "Unresolved journal.json recovery metadata"
            : journal_meta.error;
        return out;
    }
    if (journal_meta.presence == MetadataPresence::Absent) {
        if (state_path && metadata_sidecar_exists(*state_path)) {
            InstallStateStore probe;
            std::string state_err;
            if (!probe.load(*state_path, state_err)) {
                out.status = RecoveryStatus::Failed;
                out.recovery_required = true;
                out.error = "Unresolved state.json recovery metadata: " + state_err;
                return out;
            }
        }
        out.status = RecoveryStatus::Clean;
        return out;
    }

    TransactionJournal j;
    if (!read_journal_strict(jpath, self_nro_rel_path_, j, out.error)) {
        // Preserve corrupt or unsupported journal.json, including any `.prev`, for diagnosis.
        out.status = RecoveryStatus::CorruptJournalPreserved;
        out.recovery_required = true;
        return out;
    }
    std::string pred_err;
    if (!discard_metadata_predecessor(jpath, pred_err)) {
        out.status = RecoveryStatus::Failed;
        out.recovery_required = true;
        out.error = pred_err;
        return out;
    }

    const std::filesystem::path target_abs = resolve_sdmc_path(j.canonical_target_rel, sdmc_root_);
    const std::filesystem::path staged_abs = resolve_sdmc_path(j.staged_rel, sdmc_root_);
    const std::filesystem::path backup_abs =
        j.original_existed ? resolve_sdmc_path(j.backup_rel, sdmc_root_) : std::filesystem::path{};

    enum class TargetClass { Absent, Staged, Original, Conflict };
    const auto classify_target = [&]() -> TargetClass {
        if (!has_safe_sdmc_path(target_abs, sdmc_root_)) return TargetClass::Conflict;
        std::error_code probe_ec;
        if (!std::filesystem::exists(target_abs, probe_ec)) {
            return probe_ec ? TargetClass::Conflict : TargetClass::Absent;
        }
        std::string actual_hash;
        std::string hash_err;
        if (!sha256_file(target_abs, actual_hash, hash_err)) {
            return TargetClass::Conflict;
        }
        if (actual_hash == j.staged_sha256) {
            return TargetClass::Staged;
        }
        if (j.original_existed && actual_hash == j.original_sha256) {
            return TargetClass::Original;
        }
        return TargetClass::Conflict;
    };

    auto restore_original = [&]() -> bool {
        const TargetClass klass = classify_target();
        if (klass == TargetClass::Conflict) {
            out.error = "Recovery conflict: " + j.canonical_target_rel +
                        " matches neither the original nor the staged binary";
            return false;
        }
        if (klass == TargetClass::Original || !j.original_existed) {
            return true;
        }
        if (!file_matches_sha256(backup_abs, j.original_sha256)) {
            out.error = "Original backup missing or checksum mismatch during recovery";
            return false;
        }
        // Only replace a target that is absent or is the staged bytes we wrote.
        if (klass == TargetClass::Staged || klass == TargetClass::Absent) {
            std::string mv_err;
            if (!move_file_safe(backup_abs, target_abs, mv_err, klass == TargetClass::Staged)) {
                out.error = "Failed restoring backup during recovery: " + mv_err;
                return false;
            }
        }
        if (!file_matches_sha256(target_abs, j.original_sha256)) {
            out.error = "Restored target checksum verification failed during recovery";
            return false;
        }
        return true;
    };

    auto cleanup_recovered = [&]() -> bool {
        if (!remove_transaction_artifact(backup_abs, "backup", out.error)) {
            return false;
        }
        if (!remove_transaction_artifact(staged_abs, "staged file", out.error)) {
            return false;
        }
        if (!remove_transaction_artifact(jpath, "journal.json", out.error)) {
            return false;
        }
        return true;
    };

    const auto mark_cleanup_failed = [&]() {
        out.status = RecoveryStatus::Failed;
        out.recovery_required = true;
        if (out.error.empty()) {
            out.error = "Recovered target but failed removing recovery metadata";
        }
    };

    const TargetClass klass = classify_target();
    if (klass == TargetClass::Conflict) {
        out.status = RecoveryStatus::Failed;
        out.recovery_required = true;
        out.error = "Recovery conflict: " + j.canonical_target_rel +
                    " matches neither the original nor the staged binary";
        return out;
    }

    if (j.phase == JournalPhase::Committed) {
        if (klass != TargetClass::Staged) {
            out.status = RecoveryStatus::Failed;
            out.recovery_required = true;
            out.error = "Committed transaction target is missing or does not match the staged binary";
            return out;
        }
        if (!cleanup_recovered()) {
            mark_cleanup_failed();
            return out;
        }
        out.status = RecoveryStatus::Recovered;
        out.summary = "Cleaned committed transaction metadata for " + j.canonical_target_rel;
        return out;
    }

    if (klass == TargetClass::Staged) {
        std::string state_err;
        if (!persist_state_record(j, sdmc_root_, state, state_path, state_err)) {
            out.status = RecoveryStatus::Failed;
            out.recovery_required = true;
            out.error = "Promoted binary verified, but state save failed: " + state_err;
            return out;
        }
        out.summary = "Finalized promoted transaction for " + j.canonical_target_rel;
    } else {
        if (!restore_original()) {
            out.status = RecoveryStatus::Failed;
            out.recovery_required = true;
            return out;
        }
        out.summary = "Restored original binary for interrupted transaction of " + j.canonical_target_rel;
    }
    if (!cleanup_recovered()) {
        mark_cleanup_failed();
        return out;
    }
    out.status = RecoveryStatus::Recovered;
    return out;
}


namespace {

struct TransactionContext {
    TransactionInstaller& installer;
    const ManagedAppStatus& app;
    GitHubClient& gh;
    const AppConfig& config;
    InstallStateStore& state;
    const std::filesystem::path& state_path;
    DownloadProgressFn progress_cb;
    const std::atomic<bool>* cancel_flag;
    std::uint64_t now_epoch;
    InstallFaultPoint fault;
    const FsFaultHook& fs_fault_hook;
    const std::filesystem::path& sdmc_root;
    const std::string& self_nro_rel_path;
    StorageQueryFn& storage_query;
    std::atomic<std::uint64_t>& tx_counter;
    const InstallPlan& install_plan;

    TransactionContext(TransactionInstaller& installer_,
                       const ManagedAppStatus& app_,
                       GitHubClient& gh_,
                       const AppConfig& config_,
                       InstallStateStore& state_,
                       const std::filesystem::path& state_path_,
                       DownloadProgressFn progress_cb_,
                       const std::atomic<bool>* cancel_flag_,
                       std::uint64_t now_epoch_,
                       InstallFaultPoint fault_,
                       const FsFaultHook& fs_fault_hook_,
                       const std::filesystem::path& sdmc_root_,
                       const std::string& self_nro_rel_path_,
                       StorageQueryFn& storage_query_,
                       std::atomic<std::uint64_t>& tx_counter_,
                       const InstallPlan& install_plan_)
        : installer(installer_), app(app_), gh(gh_), config(config_), state(state_),
          state_path(state_path_), progress_cb(std::move(progress_cb_)), cancel_flag(cancel_flag_),
          now_epoch(now_epoch_), fault(fault_), fs_fault_hook(fs_fault_hook_),
          sdmc_root(sdmc_root_), self_nro_rel_path(self_nro_rel_path_),
          storage_query(storage_query_), tx_counter(tx_counter_), install_plan(install_plan_) {}

    InstallResult res;
    bool single_nro_zip = false;
    ZipInstallHints zip_hints;
    std::string expected_sha256;
    std::uint64_t free_bytes = 0;
    std::string sp_err;
    std::string tx_id;
    std::string staged_rel;
    std::string backup_rel;
    std::filesystem::path payload_abs;
    std::filesystem::path download_abs;
    std::filesystem::path staged_abs;
    std::filesystem::path backup_abs;
    std::filesystem::path target_abs;
    std::filesystem::path jpath;
    std::string downloaded_sha256;
    std::string actual_sha256;
    bool orig_exists = false;
    std::string orig_sha256;
    TransactionJournal j;
};

bool preflight_and_resolve_checksum(TransactionContext& ctx) {
    InstallResult& res = ctx.res;
    const ManagedAppStatus& app = ctx.app;
    GitHubClient& gh = ctx.gh;
    const AppConfig& config = ctx.config;
    const std::atomic<bool>* cancel_flag = ctx.cancel_flag;


    if (ctx.installer.has_unresolved_journal()) {
        res.recovery_required = true;
        res.error = "Unresolved transaction journal present; recovery required before installing";
        return false;
    }

    const auto& rel = app.local.entry.canonical_target_rel;
    const auto normalized = normalize_sdmc_relative_path(rel);
    if (!normalized || *normalized != rel || !is_authorized_v1_nro_target(rel, ctx.self_nro_rel_path) ||
        !is_eligible_component(rel) || !is_eligible_repo(app.local.entry.repo)) {
        res.error = "Refused unauthorized or protected destination: " + app.local.entry.canonical_target_rel;
        return false;
    }
    const InstallPlan& plan = ctx.install_plan;
    const bool single_nro_zip = app.local.entry.type == PackageType::Zip ||
                                plan.package_type == PackageType::Zip ||
                                plan.is_single_nro_zip;
    if (!single_nro_zip && app.local.entry.type != PackageType::Nro) {
        res.error = "Unsupported package type";
        return false;
    }
    if (!app.release.has_value() || !app.selected_asset.has_value()) {
        res.error = "No resolved release asset to install";
        return false;
    }
    if (app.configured_checksum_missing) {
        res.error = "Configured checksum manifest '" + app.local.entry.sha256_asset +
                    "' missing from release";
        return false;
    }

    const ReleaseAsset& asset = *app.selected_asset;
    ZipInstallHints zip_hints = single_nro_zip ? zip_hints_from_asset(asset) : ZipInstallHints{};
    if (!plan.expected_zip_nro_member.empty()) {
        zip_hints.member = plan.expected_zip_nro_member;
    }
    if (!plan.expected_extracted_nro_sha256.empty()) {
        zip_hints.extracted_sha256 = plan.expected_extracted_nro_sha256;
    }
    std::string expected_sha256 = !plan.expected_sha256.empty() ? plan.expected_sha256 : asset.sha256_digest;

    if (app.checksum_asset.has_value()) {
        std::string sums_text;
        std::string sums_err;
        if (!gh.download_text(app.checksum_asset->download_url, config, 256u * 1024u,
                              cancel_flag, sums_text, sums_err)) {
            res.cancelled = (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) ||
                            sums_err == "Download cancelled";
            res.error = "Failed fetching checksum manifest: " + sums_err;
            return false;
        }
        const auto manifest_hash = parse_checksum_manifest(sums_text, asset.name);
        if (!manifest_hash.has_value()) {
            res.error = "Checksum manifest did not contain valid entry for " + asset.name;
            return false;
        }
        if (!expected_sha256.empty() && expected_sha256 != *manifest_hash) {
            res.error = "Checksum mismatch between GitHub digest and " + app.checksum_asset->name;
            return false;
        }
        expected_sha256 = *manifest_hash;
    }

    // Pre-download SD free-space check (staging + backup + margin).
    std::uint64_t free_bytes = 0;
    std::string sp_err;
    if (!ctx.storage_query(ctx.sdmc_root, free_bytes, sp_err)) {
        res.error = sp_err;
        return false;
    }
    if (asset.size > 0) {
        // Reserve archive download plus estimated extracted NRO staging headroom;
        // exact extracted NRO size + margin is re-checked right after extraction.
        const std::uint64_t required_pre = single_nro_zip
            ? asset.size * 4u + kStorageMarginBytes
            : asset.size * 2u + kStorageMarginBytes;
        if (free_bytes < required_pre) {
            res.error = "Insufficient SD free space before download";
            return false;
        }
    }


    ctx.single_nro_zip = single_nro_zip;
    ctx.zip_hints = zip_hints;
    ctx.expected_sha256 = expected_sha256;
    ctx.free_bytes = free_bytes;
    ctx.sp_err = sp_err;
    return true;
}

bool allocate_transaction_paths(TransactionContext& ctx) {
    InstallResult& res = ctx.res;
    const ManagedAppStatus& app = ctx.app;
    const std::uint64_t now_epoch = ctx.now_epoch;
    const bool single_nro_zip = ctx.single_nro_zip;

    const std::uint64_t seq = ctx.tx_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    std::uint64_t nonce = 0;
    if (const char* fixed_nonce = std::getenv("KAIUPDATER_TEST_TX_NONCE")) {
        nonce = std::strtoull(fixed_nonce, nullptr, 10);
    } else if (std::FILE* urandom = std::fopen("/dev/urandom", "rb")) {
        if (std::fread(&nonce, 1, sizeof(nonce), urandom) != sizeof(nonce)) {
            nonce = 0;
        }
        std::fclose(urandom);
    }
    const auto pid = static_cast<std::uint64_t>(::getpid());
    const auto artifact_blocked = [](const std::filesystem::path& path) {
        std::error_code probe_ec;
        return std::filesystem::exists(path, probe_ec) || probe_ec || metadata_sidecar_exists(path);
    };

    std::string tx_id;
    std::string staged_rel;
    std::string backup_rel;
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::string candidate = make_transaction_id(
            app.local.entry.id, app.local.entry.canonical_target_rel,
            now_epoch, seq, pid, nonce, attempt);
        const std::string stage_rel = transaction_stage_rel(candidate);
        const std::string back_rel = transaction_backup_rel(candidate);
        if (artifact_blocked(resolve_sdmc_path(stage_rel, ctx.sdmc_root)) ||
            artifact_blocked(resolve_sdmc_path(back_rel, ctx.sdmc_root))) {
            continue;
        }
        tx_id = candidate;
        staged_rel = stage_rel;
        backup_rel = back_rel;
        break;
    }
    if (tx_id.empty()) {
        res.recovery_required = true;
        res.error = "Refusing to overwrite existing recovery artifacts";
        return false;
    }

    const std::filesystem::path payload_abs = resolve_sdmc_path(staged_rel, ctx.sdmc_root);
    const std::filesystem::path download_abs = single_nro_zip
        ? std::filesystem::path(payload_abs.string() + ".zip")
        : payload_abs;
    const std::filesystem::path staged_abs = payload_abs;
    const std::filesystem::path backup_abs = resolve_sdmc_path(backup_rel, ctx.sdmc_root);
    const std::filesystem::path target_abs =
        resolve_sdmc_path(app.local.entry.canonical_target_rel, ctx.sdmc_root);
    const std::filesystem::path jpath = ctx.installer.journal_path();


    ctx.tx_id = tx_id;
    ctx.staged_rel = staged_rel;
    ctx.backup_rel = backup_rel;
    ctx.payload_abs = payload_abs;
    ctx.download_abs = download_abs;
    ctx.staged_abs = staged_abs;
    ctx.backup_abs = backup_abs;
    ctx.target_abs = target_abs;
    ctx.jpath = jpath;
    return true;
}

bool stage_and_verify_payload(TransactionContext& ctx) {
    InstallResult& res = ctx.res;
    const ManagedAppStatus& app = ctx.app;
    GitHubClient& gh = ctx.gh;
    const AppConfig& config = ctx.config;
    DownloadProgressFn& progress_cb = ctx.progress_cb;
    const std::atomic<bool>* cancel_flag = ctx.cancel_flag;
    const std::uint64_t now_epoch = ctx.now_epoch;
    const bool single_nro_zip = ctx.single_nro_zip;
    const ZipInstallHints& zip_hints = ctx.zip_hints;
    const std::string& expected_sha256 = ctx.expected_sha256;
    const ReleaseAsset& asset = *app.selected_asset;
    const std::filesystem::path& download_abs = ctx.download_abs;
    const std::filesystem::path& staged_abs = ctx.staged_abs;
    const std::filesystem::path& target_abs = ctx.target_abs;
    const std::filesystem::path& jpath = ctx.jpath;
    const std::string& tx_id = ctx.tx_id;
    const std::string& staged_rel = ctx.staged_rel;
    const std::string& backup_rel = ctx.backup_rel;
    std::uint64_t free_bytes = ctx.free_bytes;
    std::string sp_err = ctx.sp_err;

    std::error_code ec;
    std::filesystem::create_directories(ctx.installer.tmp_dir(), ec);

    std::string dl_err;
    if (!gh.download_asset(asset.download_url, config, download_abs, asset.size,
                           std::move(progress_cb), cancel_flag, dl_err)) {
        std::filesystem::remove(download_abs, ec);
        res.cancelled = (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) ||
                        dl_err == "Download cancelled";
        res.error = dl_err;
        return false;
    }

    if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
        std::filesystem::remove(download_abs, ec);
        res.cancelled = true;
        res.error = "Cancelled after download before verification";
        return false;
    }

    std::string downloaded_sha256;
    std::string hash_err;
    if (!sha256_file(download_abs, downloaded_sha256, hash_err)) {
        std::filesystem::remove(download_abs, ec);
        res.error = hash_err;
        return false;
    }
    if (!expected_sha256.empty() && downloaded_sha256 != expected_sha256) {
        std::filesystem::remove(download_abs, ec);
        res.error = "SHA-256 verification failed for " + asset.name;
        return false;
    }

    std::string actual_sha256 = downloaded_sha256;
    if (single_nro_zip) {
        std::uint64_t extracted_size = 0;
        std::string extract_err;
        if (!extract_single_nro_from_zip(download_abs, staged_abs, zip_hints.member,
                                         zip_hints.extracted_sha256, ZipExtractLimits{},
                                         actual_sha256, extracted_size, extract_err)) {
            std::filesystem::remove(download_abs, ec);
            std::filesystem::remove(staged_abs, ec);
            res.error = extract_err;
            const auto report_path = jpath.parent_path() / "last-install-error.log";
            const std::string report = "KaiUpdater ZIP install failure\n"
                "Time (Unix seconds): " + std::to_string(now_epoch) +
                "\nExpected archive size: " + std::to_string(asset.size) +
                "\nDownloaded SHA-256: " + downloaded_sha256 +
                "\nExpected archive SHA-256: " + expected_sha256 +
                "\nExpected NRO SHA-256: " + zip_hints.extracted_sha256 +
                "\nError: " + extract_err + "\n";
            std::string report_error;
            if (has_safe_sdmc_path(report_path, ctx.sdmc_root) && write_file_atomic(report_path, report, report_error)) {
                res.error += "\nReport: config/kaiupdater/last-install-error.log";
            }
            return false;
        }
        std::filesystem::remove(download_abs, ec);
        if (ec || std::filesystem::exists(download_abs)) {
            std::filesystem::remove(staged_abs, ec);
            res.error = "Failed removing downloaded ZIP after extraction";
            return false;
        }
    }

    const NroMetadata staged_nro = parse_nro_file(staged_abs);
    if (!staged_nro.valid_nro || !staged_nro.valid_aset || !staged_nro.valid_nacp ||
        staged_nro.platform != NroPlatformTarget::Switch2) {
        std::filesystem::remove(staged_abs, ec);
        res.error = staged_nro.platform != NroPlatformTarget::Switch2
            ? "Staged NRO is not built for Switch 2 (missing OUN0 platform=2)"
            : "Staged NRO has invalid NRO0/ASET/NACP structure";
        return false;
    }

    if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
        std::filesystem::remove(staged_abs, ec);
        res.cancelled = true;
        res.error = "Cancelled before commit";
        return false;
    }

    // Revalidate local target right before commit and re-check SD storage.
    bool orig_exists = false;
    std::string orig_sha256;
    std::string val_err;
    if (!has_safe_sdmc_path(target_abs, ctx.sdmc_root)) {
        std::filesystem::remove(staged_abs, ec);
        res.error = "Destination contains a symbolic link or is inaccessible";
        return false;
    }
    if (!validate_expected_local_before_backup(app, target_abs, orig_exists, orig_sha256, val_err)) {
        std::filesystem::remove(staged_abs, ec);
        res.error = val_err;
        return false;
    }

    const std::uint64_t staged_sz = std::filesystem::file_size(staged_abs, ec);
    if (ec || !ctx.storage_query(ctx.sdmc_root, free_bytes, sp_err) ||
        free_bytes < staged_sz + kStorageMarginBytes) {
        std::filesystem::remove(staged_abs, ec);
        res.error = sp_err.empty() ? "Insufficient SD free space to commit transaction" : sp_err;
        return false;
    }

    TransactionJournal j;
    j.schema_version = kJournalSchemaVersion;
    j.tx_id = tx_id;
    j.phase = JournalPhase::Prepared;
    j.package_id = app.local.entry.package_id;
    j.github_repo_id = app.local.entry.github_repo_id;
    j.nacp_version = staged_nro.display_version;
    j.repo = app.local.entry.repo;
    j.canonical_target_rel = app.local.entry.canonical_target_rel;
    j.staged_rel = staged_rel;
    j.backup_rel = backup_rel;
    j.original_existed = orig_exists;
    j.original_sha256 = orig_sha256;
    j.staged_sha256 = actual_sha256;
    j.staged_size = staged_sz;
    j.release_id = app.release->id;
    j.release_tag = app.release->tag_name;
    j.asset_id = asset.id;
    j.asset_name = asset.name;
    j.installed_at = now_epoch;


    ctx.free_bytes = free_bytes;
    ctx.sp_err = sp_err;
    ctx.downloaded_sha256 = downloaded_sha256;
    ctx.actual_sha256 = actual_sha256;
    ctx.orig_exists = orig_exists;
    ctx.orig_sha256 = orig_sha256;
    ctx.j = j;
    return true;
}


enum class JournalAdvanceResult {
    Advanced,
    WriteNotCommitted,
    PredecessorRemaining,
};

JournalAdvanceResult advance_journal_phase(TransactionJournal& journal,
                                           JournalPhase phase,
                                           const std::filesystem::path& journal_path,
                                           std::string_view self_nro_rel_path,
                                           const FsFaultHook& fault_hook,
                                           std::string& write_error,
                                           std::string& predecessor_error) {
    journal.phase = phase;
    if (write_journal(journal_path, journal, write_error, fault_hook)) {
        return JournalAdvanceResult::Advanced;
    }
    if (!journal_has_phase(journal_path, self_nro_rel_path, phase)) {
        return JournalAdvanceResult::WriteNotCommitted;
    }
    if (!discard_metadata_predecessor(journal_path, predecessor_error)) {
        return JournalAdvanceResult::PredecessorRemaining;
    }
    return JournalAdvanceResult::Advanced;
}

bool commit_staged_transaction(TransactionContext& ctx) {
    InstallResult& res = ctx.res;
    InstallStateStore& state = ctx.state;
    const std::filesystem::path& state_path = ctx.state_path;
    const InstallFaultPoint fault = ctx.fault;
    const FsFaultHook& fs_fault_hook = ctx.fs_fault_hook;
    const std::filesystem::path& staged_abs = ctx.staged_abs;
    const std::filesystem::path& backup_abs = ctx.backup_abs;
    const std::filesystem::path& target_abs = ctx.target_abs;
    const std::filesystem::path& jpath = ctx.jpath;
    const std::string& actual_sha256 = ctx.actual_sha256;
    const bool orig_exists = ctx.orig_exists;
    const std::string& orig_sha256 = ctx.orig_sha256;
    TransactionJournal& j = ctx.j;
    std::error_code ec;

    auto rollback_verified = [&](const std::string& why) -> bool {
        auto refuse = [&](const std::string& detail) {
            res.rollback = RollbackOutcome::Failed;
            res.recovery_required = true;
            res.error = why + " (" + detail + ")";
        };
        std::error_code probe_ec;
        const bool target_exists = std::filesystem::exists(target_abs, probe_ec);
        if (probe_ec) {
            refuse("failed probing target during rollback: " + probe_ec.message());
            return false;
        }
        bool target_is_original = false;
        bool target_is_staged = false;
        if (target_exists) {
            std::string target_hash;
            std::string hash_err;
            if (!sha256_file(target_abs, target_hash, hash_err)) {
                refuse("failed hashing target during rollback: " + hash_err);
                return false;
            }
            target_is_original = target_hash == orig_sha256;
            target_is_staged = target_hash == actual_sha256;
        }
        if (!orig_exists) {
            if (target_exists && target_is_staged) {
                std::filesystem::remove(target_abs, probe_ec);
                if (probe_ec || std::filesystem::exists(target_abs)) {
                    refuse("failed removing partial target");
                    return false;
                }
            } else if (target_exists) {
                refuse("rollback refused: unexpected target contents");
                return false;
            }
            res.rollback = RollbackOutcome::Succeeded;
            return true;
        }
        if (target_exists && !target_is_original && !target_is_staged) {
            refuse("rollback refused: target matches neither original nor staged binary");
            return false;
        }
        if (target_is_original) {
            res.rollback = RollbackOutcome::Succeeded;
            return true;
        }
        if (!file_matches_sha256(backup_abs, orig_sha256)) {
            refuse("rollback refused: backup checksum mismatch");
            return false;
        }
        std::string rb_err;
        if (!move_file_safe(backup_abs, target_abs, rb_err, true) ||
            !file_matches_sha256(target_abs, orig_sha256)) {
            refuse(rb_err.empty() ? "rollback target checksum mismatch" : rb_err);
            return false;
        }
        res.rollback = RollbackOutcome::Succeeded;
        return true;
    };
    auto discard_after_verified_rollback = [&]() {
        std::error_code rm_ec;
        std::filesystem::remove(staged_abs, rm_ec);
        std::string artifact_err;
        if (!remove_transaction_artifact(jpath, "journal.json", artifact_err) || std::filesystem::exists(jpath)) {
            res.recovery_required = true;
            res.error += " (rollback verified but journal.json remains)";
        }
    };

    if (fault == InstallFaultPoint::BeforePreparedJournal) {
        std::filesystem::remove(staged_abs, ec);
        res.error = "Simulated fault before Prepared journal";
        return false;
    }

    std::string j_err;
    if (!write_journal(jpath, j, j_err, fs_fault_hook)) {
        std::filesystem::remove(staged_abs, ec);
        res.error = j_err;
        return false;
    }

    if (fault == InstallFaultPoint::AfterPreparedBeforeBackup) {
        res.recovery_required = true;
        res.error = "Simulated crash after Prepared journal before backup";
        return false;
    }

    if (orig_exists) {
        std::string bk_err;
        if (!move_file_safe(target_abs, backup_abs, bk_err, false, fs_fault_hook)) {
            std::filesystem::remove(staged_abs, ec);
            if (file_matches_sha256(target_abs, orig_sha256)) {
                std::filesystem::remove(jpath, ec);
                res.error = "Failed backing up existing NRO: " + bk_err;
            } else {
                res.recovery_required = true;
                res.rollback = RollbackOutcome::Failed;
                res.error = "Failed backing up existing NRO and target is no longer the original: " + bk_err;
            }
            return false;
        }
    }

    crash_process_if_stage("install_after_backup", backup_abs);

    if (fault == InstallFaultPoint::AfterBackupBeforePromotingJournal) {
        res.recovery_required = true;
        res.error = "Simulated crash after backup before Promoting journal";
        return false;
    }

    std::string pred_err;
    const auto promoting_advance = advance_journal_phase(
        j, JournalPhase::Promoting, jpath, ctx.self_nro_rel_path, fs_fault_hook, j_err, pred_err);
    if (promoting_advance == JournalAdvanceResult::PredecessorRemaining) {
        res.recovery_required = true;
        res.error = "Promoting journal committed but predecessor remains: " + pred_err;
        return false;
    }
    if (promoting_advance == JournalAdvanceResult::WriteNotCommitted) {
        if (!rollback_verified(j_err)) {
            return false;
        }
        discard_after_verified_rollback();
        if (!res.recovery_required) {
            res.error = j_err;
        }
        return false;
    }

    if (fault == InstallFaultPoint::AfterPromotingJournalBeforeMove) {
        res.recovery_required = true;
        res.error = "Simulated crash after Promoting journal before target promotion";
        return false;
    }

    std::string mv_err;
    const bool promote_ok = (fault != InstallFaultPoint::PromoteMoveFails) &&
                            move_file_safe(staged_abs, target_abs, mv_err, true, fs_fault_hook) &&
                            file_matches_sha256(target_abs, actual_sha256);
    if (!promote_ok) {
        if (fault == InstallFaultPoint::PromoteMoveFails) {
            mv_err = "Simulated promote move failure";
        }
        if (!rollback_verified("Failed promoting staged NRO: " + mv_err)) {
            return false;
        }
        discard_after_verified_rollback();
        if (!res.recovery_required) {
            res.error = "Failed promoting staged NRO: " + mv_err;
        }
        return false;
    }

    crash_process_if_stage("install_after_promote", target_abs);

    if (fault == InstallFaultPoint::AfterPromoteBeforePromotedJournal) {
        res.recovery_required = true;
        res.error = "Simulated crash after target promotion before Promoted journal";
        return false;
    }

    const auto promoted_advance = advance_journal_phase(
        j, JournalPhase::Promoted, jpath, ctx.self_nro_rel_path, fs_fault_hook, j_err, pred_err);
    if (promoted_advance != JournalAdvanceResult::Advanced) {
        res.recovery_required = true;
        res.error = promoted_advance == JournalAdvanceResult::PredecessorRemaining
            ? ("Promoted journal committed but predecessor remains: " + pred_err)
            : ("Target promoted, but journal update failed (backup preserved): " + j_err);
        return false;
    }

    if (fault == InstallFaultPoint::AfterPromotedBeforeStateSave) {
        res.recovery_required = true;
        res.error = "Simulated crash after Promoted journal before state.json save";
        return false;
    }

    std::string state_err;
    if (!persist_state_record(j, ctx.sdmc_root, &state, &state_path, state_err)) {
        // Preserve backup and Promoted journal so startup recovery can commit state.json or restore.
        res.recovery_required = true;
        res.error = "State persistence failed (backup and journal preserved): " + state_err;
        return false;
    }

    if (fault == InstallFaultPoint::AfterStateSaveBeforeCommittedJournal) {
        res.recovery_required = true;
        res.error = "Simulated crash after state.json save before Committed journal";
        return false;
    }

    const auto committed_advance = advance_journal_phase(
        j, JournalPhase::Committed, jpath, ctx.self_nro_rel_path, fs_fault_hook, j_err, pred_err);
    if (committed_advance != JournalAdvanceResult::Advanced) {
        res.recovery_required = true;
        res.error = committed_advance == JournalAdvanceResult::PredecessorRemaining
            ? ("Committed journal committed but predecessor remains: " + pred_err)
            : ("State saved, but Committed journal write failed: " + j_err);
        return false;
    }

    if (fault == InstallFaultPoint::AfterCommittedBeforeCleanup) {
        res.recovery_required = true;
        res.error = "Simulated crash after Committed journal before cleanup";
        return false;
    }

    crash_process_if_stage("install_during_cleanup", jpath);

    if (orig_exists && fs_fault_hook && !fs_fault_hook("cleanup_backup")) {
        res.recovery_required = true;
        res.error = "Cleanup failed removing backup; committed journal retained";
        return false;
    }

    auto remove_committed_artifact = [&](const std::filesystem::path& artifact, const char* label) -> bool {
        std::string cleanup_err;
        if (!remove_transaction_artifact(artifact, label, cleanup_err)) {
            res.recovery_required = true;
            res.error = "Cleanup failed: " + cleanup_err + "; committed journal retained";
            return false;
        }
        return true;
    };
    if (orig_exists && !remove_committed_artifact(backup_abs, "backup")) {
        return false;
    }
    if (!remove_committed_artifact(staged_abs, "staged file")) {
        return false;
    }
    std::string journal_cleanup_err;
    if (!remove_transaction_artifact(jpath, "journal.json", journal_cleanup_err) ||
        std::filesystem::exists(jpath) || metadata_sidecar_exists(jpath)) {
        res.recovery_required = true;
        res.error = "Cleanup failed removing journal.json";
        return false;
    }

    res.ok = true;
    res.installed_sha256 = actual_sha256;
    return true;
}

} // namespace

InstallResult TransactionInstaller::install_nro(const ManagedAppStatus& app,
                                                GitHubClient& gh,
                                                const AppConfig& config,
                                                InstallStateStore& state,
                                                const std::filesystem::path& state_path,
                                                DownloadProgressFn progress_cb,
                                                const std::atomic<bool>* cancel_flag,
                                                std::uint64_t now_epoch,
                                                InstallFaultPoint fault,
                                                const FsFaultHook& fs_fault_hook) {
    TransactionContext ctx(*this, app, gh, config, state, state_path, std::move(progress_cb),
                           cancel_flag, now_epoch, fault, fs_fault_hook, sdmc_root_,
                           self_nro_rel_path_, storage_query_, tx_counter_, install_plan_);
    if (!preflight_and_resolve_checksum(ctx)) {
        return ctx.res;
    }
    if (!allocate_transaction_paths(ctx)) {
        return ctx.res;
    }
    if (!stage_and_verify_payload(ctx)) {
        return ctx.res;
    }
    commit_staged_transaction(ctx);
    return ctx.res;
}

} // namespace kaiupdater
