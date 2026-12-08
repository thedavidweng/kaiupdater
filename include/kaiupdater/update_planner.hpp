#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kaiupdater/asset_matcher.hpp"
#include "kaiupdater/github_client.hpp"
#include "kaiupdater/local_discovery.hpp"
#include "kaiupdater/version.hpp"

namespace kaiupdater {

enum class UpdateStatus {
    NotChecked,
    UpToDate,
    UpdateAvailable,
    AssetChanged,
    NotInstalled,
    LocalNewer,
    UnknownVersion,
    AmbiguousAsset,
    MissingChecksumManifest,
    UnauthorizedTarget,
    RateLimited,
    CheckError,
    UnsupportedPackageType,
};

struct ManagedAppStatus {
    LocalInventoryItem local;
    UpdateStatus status = UpdateStatus::NotChecked;
    std::optional<ReleaseMetadata> release;
    std::optional<ReleaseAsset> selected_asset;
    std::optional<ReleaseAsset> checksum_asset;
    std::vector<std::string> candidate_assets;
    ReleaseFreshness freshness = ReleaseFreshness::Fresh;
    bool from_cache = false;
    bool protected_target = false;
    bool unauthorized_target = false;
    bool has_cryptographic_verification = false;
    bool configured_checksum_missing = false;
    std::string status_detail;
    std::optional<CatalogAppStatus> catalog_status;
    IdentificationLevel identification_level = IdentificationLevel::Unidentified;
    std::vector<CatalogCandidate> catalog_candidates;
    std::optional<SourceBinding> binding;
    std::string remote_nacp_version;
    bool has_custom_source = false;
    bool identity_conflict = false;
    bool manual_update_by_user = false;
    bool manual_update_by_catalog = false;
    bool auto_batch_eligible = true;
    bool explicit_install_confirmation = false;
};

inline constexpr std::string_view kLocalHashOnlyLabel = "Custom source: no publisher checksum to verify downloads";

AssetMatchResult match_custom_release_assets(const RepositoryEntry& entry, std::span<const ReleaseAsset> assets,
                                             std::string_view self_nro_rel_path);

ManagedAppStatus resolve_app_status(
    const LocalInventoryItem& local,
    const ReleaseFetchResult& fetch,
    std::string_view self_nro_rel_path = "switch/kaiupdater/kaiupdater.nro");

ManagedAppStatus resolve_catalog_status(const LocalInventoryItem& local,
                                        const CatalogPackageRecord& pkg, bool fresh);
bool can_install_app(const ManagedAppStatus& app);
const char* app_status_label(const ManagedAppStatus& app);

/// Returns indices of entries eligible for unattended batch update (UpdateAvailable only).
std::vector<std::size_t> select_batch_update_indices(std::span<const ManagedAppStatus> apps);

const char* update_status_label(UpdateStatus status);

} // namespace kaiupdater
