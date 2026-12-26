#include "kaiupdater/asset_matcher.hpp"

namespace kaiupdater {

bool glob_match(std::string_view pattern, std::string_view text) {
    std::size_t pi = 0;
    std::size_t ti = 0;
    std::size_t star_pi = std::string_view::npos;
    std::size_t star_ti = 0;

    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti])) {
            ++pi;
            ++ti;
        } else if (pi < pattern.size() && pattern[pi] == '*') {
            star_pi = pi++;
            star_ti = ti;
        } else if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            ti = ++star_ti;
        } else {
            return false;
        }
    }

    while (pi < pattern.size() && pattern[pi] == '*') {
        ++pi;
    }
    return pi == pattern.size();
}

AssetMatchResult match_release_assets(const RepositoryEntry& entry,
                                      std::span<const ReleaseAsset> assets) {
    AssetMatchResult res;
    std::vector<ReleaseAsset> matches;

    for (const auto& a : assets) {
        if (!entry.sha256_asset.empty() && a.name == entry.sha256_asset) { res.checksum_asset = a; continue; }
        if (entry.asset == "*.nro" ? ascii_iends_with(a.name, ".nro") : glob_match(entry.asset, a.name)) { res.candidate_names.push_back(a.name); matches.push_back(a); }
    }

    if (matches.empty()) {
        res.status = AssetMatchStatus::NotFound;
    } else if (matches.size() == 1) {
        res.status = AssetMatchStatus::Matched;
        res.asset = std::move(matches.front());
    } else {
        res.status = AssetMatchStatus::Ambiguous;
    }
    return res;
}

bool is_zip_asset_name(std::string_view name) {
    return ascii_iends_with(name, ".zip");
}

AssetMatchResult match_custom_release_assets(const RepositoryEntry& entry,
                                             std::span<const ReleaseAsset> assets,
                                             std::string_view self_nro_rel_path) {
    auto query = entry;
    if (query.asset.empty()) query.asset = "*";
    std::vector<ReleaseAsset> eligible;
    for (const auto& asset : assets) {
        if (asset.name == query.sha256_asset || (query.sha256_asset.empty() && asset.name == "SHA256SUMS")) {
            if (query.sha256_asset.empty()) query.sha256_asset = asset.name;
            eligible.push_back(asset);
            continue;
        }
        if (asset.name.find_first_of("/\\:*?") != std::string::npos) continue;
        auto target = "switch/" + asset.name;
        if (is_zip_asset_name(asset.name)) target.replace(target.size() - 4, 4, ".nro");
        if (is_authorized_v1_nro_target(target, self_nro_rel_path) && is_eligible_component(target)) { eligible.push_back(asset); }
    }
    return match_release_assets(query, eligible);
}

} // namespace kaiupdater
