#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kaiupdater/json_helpers.hpp"
#include "kaiupdater/repo_config.hpp"

namespace kaiupdater {

struct ReleaseAsset {
    std::uint64_t id = 0;
    std::string name;
    std::string download_url;
    std::uint64_t size = 0;
    std::string sha256_digest; // Normalized lowercase 64-hex if GitHub provided "sha256:..."
    std::string content_type;
};

enum class AssetMatchStatus {
    Matched,
    NotFound,
    Ambiguous,
};

struct AssetMatchResult {
    AssetMatchStatus status = AssetMatchStatus::NotFound;
    std::optional<ReleaseAsset> asset;
    std::optional<ReleaseAsset> checksum_asset;
    std::vector<std::string> candidate_names;
};

/// Iterative wildcard match supporting '*' and '?'.
bool glob_match(std::string_view pattern, std::string_view text);

/// Matches `entry.asset` against release assets, refusing ambiguous (>1) or missing (0) matches.
AssetMatchResult match_release_assets(const RepositoryEntry& entry,
                                      std::span<const ReleaseAsset> assets);

bool is_zip_asset_name(std::string_view name);
AssetMatchResult match_custom_release_assets(const RepositoryEntry& entry,
                                             std::span<const ReleaseAsset> assets,
                                             std::string_view self_nro_rel_path);

} // namespace kaiupdater
