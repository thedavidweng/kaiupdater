#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "kaiupdater/asset_matcher.hpp"
#include "kaiupdater/install_state.hpp"
#include "kaiupdater/repo_config.hpp"
#include "kaiupdater/sha256.hpp"
#include "kaiupdater/update_planner.hpp"

namespace {

void write_le32(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

void write_le64(std::vector<std::uint8_t>& buf, std::size_t off, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

void write_test_nro(const std::filesystem::path& path, const char* version) {
    std::filesystem::create_directories(path.parent_path());
    constexpr std::uint32_t kNroSize = 0x200;
    constexpr std::uint32_t kAsetHdr = 0x38;
    constexpr std::uint32_t kNacpSize = 0x4000;
    std::vector<std::uint8_t> buf(kNroSize + kAsetHdr + kNacpSize, 0);
    write_le32(buf, 4, 0x80);
    write_le32(buf, 0x10, 0x304F524Eu);
    write_le32(buf, 0x18, kNroSize);
    write_le32(buf, 0x80, 0x30444F4Du);
    write_le32(buf, 0x80 + 0x1C, 0x304E554Fu);
    write_le32(buf, 0x80 + 0x20, 2);
    write_le32(buf, 0x80 + 0x24, 1);
    write_le32(buf, kNroSize, 0x54455341u);
    write_le64(buf, kNroSize + 24, kAsetHdr);
    write_le64(buf, kNroSize + 32, kNacpSize);
    const std::size_t nacp = kNroSize + kAsetHdr;
    std::memcpy(buf.data() + nacp, "TestApp", 7);
    std::memcpy(buf.data() + nacp + 0x3060, version, std::strlen(version));
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
}

void test_repos_and_protected_paths() {
    const std::string json = R"({
      "apps": [
        {
          "name": "KaiLocale",
          "repo": "thedavidweng/kailocale",
          "asset": "KaiLocale.nro",
          "target": "sdmc:/switch/KaiLocale/KaiLocale.nro",
          "sha256_asset": "SHA256SUMS"
        },
        {
          "name": "BetaApp",
          "repo": "owner/beta-app",
          "asset": "Beta-*.nro",
          "target": "/switch/BetaApp/BetaApp.nro",
          "prerelease": true
        }
      ]
    })";
    std::vector<kaiupdater::RepositoryEntry> entries;
    std::string err;
    assert(kaiupdater::parse_repos_json(json, entries, err));
    assert(entries.size() == 2);
    assert(entries[0].canonical_target_rel == "switch/KaiLocale/KaiLocale.nro");
    assert(entries[1].canonical_target_rel == "switch/BetaApp/BetaApp.nro");
    assert(entries[1].prerelease);

    // Reject path traversal and bad repo
    std::string bad_json = R"({"apps":[{"name":"X","repo":"bad","asset":"*.nro","target":"sdmc:/switch/x.nro"}]})";
    assert(!kaiupdater::parse_repos_json(bad_json, entries, err));
    bad_json = R"({"apps":[{"name":"X","repo":"a/b","asset":"*.nro","target":"sdmc:/switch/../kaihen/x.nro"}]})";
    assert(!kaiupdater::parse_repos_json(bad_json, entries, err));

    // Protected paths & authorized v0.1.0 NRO destinations
    assert(kaiupdater::is_protected_path("sdmc:/kaihen/bin/hen/main"));
    assert(kaiupdater::is_protected_path("sdmc:/hbmenu.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/switch/hbmenu.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/switch/KaiUpdater/KaiUpdater.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/switch/kaiupdater/kaiupdater.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/SWITCH/KaiUpdater/KAIUPDATER.NRO"));
    assert(kaiupdater::is_protected_path("sdmc:/switch/KaiUpdater/KaiUpdater.nro", "switch/kaiupdater/kaiupdater.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/switch/kaiupdater/kaiupdater.nro", "switch/KaiUpdater/KaiUpdater.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/switch/CustomDir/MyUpdater.nro", "sdmc:/switch/customdir/myupdater.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/switch/kaiupdater/kaiupdater.nro", "switch/CustomDir/MyUpdater.nro"));
    assert(kaiupdater::is_protected_path("sdmc:/config/kaiupdater/state.json"));
    assert(kaiupdater::is_protected_path("nand:/title/something"));
    assert(!kaiupdater::is_protected_path("sdmc:/switch/KaiLocale/KaiLocale.nro"));

    assert(kaiupdater::is_authorized_v1_nro_target("sdmc:/switch/KaiLocale/KaiLocale.nro"));
    assert(!kaiupdater::is_authorized_v1_nro_target("sdmc:/foo.nro"));
    assert(!kaiupdater::is_authorized_v1_nro_target("sdmc:/switch/KaiUpdater/KaiUpdater.nro"));
    assert(!kaiupdater::is_authorized_v1_nro_target("sdmc:/switch/kaiupdater/kaiupdater.nro"));
    assert(!kaiupdater::is_authorized_v1_nro_target("sdmc:/switch/App/not_an_nro.bin"));
    assert(!kaiupdater::is_authorized_v1_nro_target("sdmc:/hbmenu.nro"));
}

void test_asset_matcher() {
    kaiupdater::RepositoryEntry entry;
    entry.asset = "App-*.nro";
    entry.sha256_asset = "SHA256SUMS";

    std::vector<kaiupdater::ReleaseAsset> assets = {
        {1, "App-v1.0.nro", "https://example/App-v1.0.nro", 100, "", ""},
        {2, "SHA256SUMS", "https://example/SHA256SUMS", 64, "", ""},
        {3, "App-v1.0.zip", "https://example/App-v1.0.zip", 200, "", ""},
    };

    const auto m1 = kaiupdater::match_release_assets(entry, assets);
    assert(m1.status == kaiupdater::AssetMatchStatus::Matched);
    assert(m1.asset.has_value() && m1.asset->id == 1);
    assert(m1.checksum_asset.has_value() && m1.checksum_asset->id == 2);

    // Ambiguous when 2 assets match
    assets.push_back({4, "App-v1.0-debug.nro", "https://example/App-v1.0-debug.nro", 120, "", ""});
    const auto m2 = kaiupdater::match_release_assets(entry, assets);
    assert(m2.status == kaiupdater::AssetMatchStatus::Ambiguous);
    assert(m2.candidate_names.size() == 2);

    // NotFound
    entry.asset = "Other-*.nro";
    const auto m3 = kaiupdater::match_release_assets(entry, assets);
    assert(m3.status == kaiupdater::AssetMatchStatus::NotFound);
}

void test_state_invalidation() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_state";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    const std::filesystem::path nro_path = sdmc / "switch/TestApp/TestApp.nro";
    write_test_nro(nro_path, "0.2.0");

    std::string hash_v020;
    std::string err;
    assert(kaiupdater::sha256_file(nro_path, hash_v020, err));

    kaiupdater::RepositoryEntry entry;
    entry.name = "TestApp";
    entry.repo = "owner/testapp";
    entry.asset = "TestApp.nro";
    entry.target = "sdmc:/switch/TestApp/TestApp.nro";
    entry.canonical_target_rel = "switch/TestApp/TestApp.nro";
    entry.id = entry.repo + "|" + entry.canonical_target_rel;

    kaiupdater::InstallStateStore store;
    kaiupdater::InstallationRecord rec;
    rec.repo = entry.repo;
    rec.target_path = entry.canonical_target_rel;
    rec.release_id = 42;
    rec.release_tag = "v0.2.0-ns2";
    rec.asset_id = 7;
    rec.asset_name = "TestApp.nro";
    rec.installed_paths = {entry.canonical_target_rel};
    rec.installed_sha256 = hash_v020;
    store.upsert(rec);

    const std::filesystem::path state_path = sdmc / "config/kaiupdater/state.json";
    assert(store.save(state_path, err));

    kaiupdater::InstallStateStore reloaded;
    assert(reloaded.load(state_path, err));
    auto inv1 = kaiupdater::inspect_local_inventory({entry}, reloaded, sdmc, true);
    assert(inv1.size() == 1);
    assert(inv1[0].installed && inv1[0].state_valid && !inv1[0].state_invalidated_externally);
    assert(inv1[0].effective_local_version == "0.2.0");

    // External modification: overwrite NRO with version 0.2.5 outside KaiUpdater
    write_test_nro(nro_path, "0.2.5");
    auto inv2 = kaiupdater::inspect_local_inventory({entry}, reloaded, sdmc, true);
    assert(inv2[0].installed && !inv2[0].state_valid && inv2[0].state_invalidated_externally);
    assert(inv2[0].effective_local_version == "0.2.5");
    assert(!reloaded.find(entry.id).has_value());

    std::filesystem::remove_all(tmp);
}

void test_update_resolution_edge_cases() {
    kaiupdater::RepositoryEntry entry;
    entry.name = "EdgeApp";
    entry.repo = "owner/edge";
    entry.asset = "Edge*.nro";
    entry.target = "sdmc:/switch/Edge/Edge.nro";
    entry.canonical_target_rel = "switch/Edge/Edge.nro";
    entry.id = entry.repo + "|" + entry.canonical_target_rel;

    kaiupdater::LocalInventoryItem local;
    local.entry = entry;
    local.installed = true;
    local.state_valid = true;
    local.disk_sha256 = std::string(64, 'a');
    local.effective_local_version = "v1.0.0";
    local.record = kaiupdater::InstallationRecord{
        entry.repo, entry.canonical_target_rel, 10, "v1.0.0", 200, "Edge-v1.0.nro",
        {entry.canonical_target_rel}, std::string(64, 'a'), 100};

    kaiupdater::ReleaseFetchResult fetch;
    fetch.status = kaiupdater::ReleaseFetchStatus::Ok;
    kaiupdater::ReleaseMetadata rel;
    rel.id = 10;
    rel.tag_name = "v1.0.0";
    rel.assets = {{201, "Edge-v1.0.nro", "https://github.com/o/r/releases/download/v1.0.0/Edge-v1.0.nro",
                   100, std::string(64, 'b'), ""}};
    fetch.release = rel;

    // 1. Same tag/release ID with changed asset ID & digest -> AssetChanged (distinct from UpToDate)
    const auto st_changed = kaiupdater::resolve_app_status(local, fetch);
    assert(st_changed.status == kaiupdater::UpdateStatus::AssetChanged);

    // 2. Configured sha256_asset missing from release -> MissingChecksumManifest
    local.entry.sha256_asset = "SHA256SUMS";
    rel.id = 11;
    rel.tag_name = "v1.1.0";
    fetch.release = rel;
    const auto st_missing_sums = kaiupdater::resolve_app_status(local, fetch);
    assert(st_missing_sums.status == kaiupdater::UpdateStatus::MissingChecksumManifest);
    assert(st_missing_sums.configured_checksum_missing);

    // 3. Unverified asset (no digest and no sha256_asset) -> disclosed & excluded from batch
    local.entry.sha256_asset.clear();
    rel.assets[0].sha256_digest.clear();
    fetch.release = rel;
    const auto st_unverified = kaiupdater::resolve_app_status(local, fetch);
    assert(st_unverified.status == kaiupdater::UpdateStatus::UpdateAvailable);
    assert(!st_unverified.has_cryptographic_verification);
    assert(st_unverified.status_detail.find("no publisher checksum") != std::string::npos);

    // 4. A verified custom release still uses a best-effort GitHub tag hint
    rel.assets[0].sha256_digest = std::string(64, 'c');
    fetch.release = rel;
    const auto st_verified = kaiupdater::resolve_app_status(local, fetch);
    assert(st_verified.status == kaiupdater::UpdateStatus::UpdateAvailable);
    assert(st_verified.has_cryptographic_verification);

    kaiupdater::LocalInventoryItem unauth_local = local;
    unauth_local.entry.target = "sdmc:/Edge.nro";
    unauth_local.entry.canonical_target_rel = "Edge.nro";
    const auto st_unauth = kaiupdater::resolve_app_status(unauth_local, fetch);
    assert(st_unauth.status == kaiupdater::UpdateStatus::UnauthorizedTarget);

    std::vector<kaiupdater::ManagedAppStatus> batch_inputs = {
        st_changed, st_missing_sums, st_unverified, st_unauth, st_verified};
    const auto batch = kaiupdater::select_batch_update_indices(batch_inputs);
    assert(batch.empty());

    // Stale cache and rate-limit fallbacks are not fresh enough for unattended batch.
    auto stale_cache = st_verified;
    stale_cache.freshness = kaiupdater::ReleaseFreshness::StaleCache;
    auto stale_limit = st_verified;
    stale_limit.freshness = kaiupdater::ReleaseFreshness::StaleOnRateLimit;
    auto validated = st_verified;
    validated.freshness = kaiupdater::ReleaseFreshness::ValidatedNotModified;
    const auto fresh_batch = kaiupdater::select_batch_update_indices(
        std::vector<kaiupdater::ManagedAppStatus>{stale_cache, stale_limit, validated, st_verified});
    assert(fresh_batch.empty());
}

} // namespace

int main() {
    test_repos_and_protected_paths();
    test_asset_matcher();
    test_state_invalidation();
    test_update_resolution_edge_cases();
    return 0;
}
