#pragma once

#include <functional>
#include <map>
#include <set>

#include "kaiupdater/catalog_client.hpp"
#include "kaiupdater/install_state.hpp"

namespace kaiupdater {

enum class SourceKind { CatalogPackage, CustomRepo };
enum class IdentificationLevel { PersistedBinding, ExactSha256, NacpHeuristic, FilenameSuggestion, Unidentified };

struct SourceBinding {
    std::string canonical_target_rel;
    SourceKind source_kind = SourceKind::CustomRepo;
    std::string package_id;
    std::uint64_t github_repo_id = 0;
    std::string repo_slug;
    bool confirmed = false;
    bool reconfirmation_required = false;
    std::string confirmed_local_sha256;
    bool source_switched_pending_install = false;
    std::string original_package_id;
    std::uint64_t original_github_repo_id = 0;
    std::string original_repo_slug;

    bool can_restore_upstream() const;
};

struct SourceBindingStore {
    std::map<std::string, SourceBinding> entries;
    std::set<std::string> unbound_targets;
    std::set<std::string> manual_update_targets;
    bool load(const std::filesystem::path& path, std::string& error);
    bool save(const std::filesystem::path& path, std::string& error) const;
};

using CustomRepoEntry = RepositoryEntry;

struct CustomRepoStore {
    // Retain definitions for previous forks when the active binding changes.
    std::map<std::pair<std::string, std::string>, CustomRepoEntry> entries;
    bool load(const std::filesystem::path& path, std::string& error);
    bool save(const std::filesystem::path& path, std::string& error) const;
};

using CatalogCandidate = CatalogPackageRecord;

struct LocalIdentification {
    IdentificationLevel level = IdentificationLevel::Unidentified;
    std::vector<CatalogCandidate> candidates;
    bool identity_conflict = false;
};

std::vector<LocalInventoryItem> discover_local_inventory(
    const std::filesystem::path& root, const std::filesystem::path& hash_cache_path,
    const SourceBindingStore& bindings, const CustomRepoStore& custom_repos,
    const InstallStateStore& state, std::string_view self_nro_rel_path,
    bool force_rehash = false,
    const std::function<void(std::size_t, std::size_t)>& progress = {});

const CatalogPackageRecord* find_catalog_package(const CatalogSnapshot* snapshot, std::string_view package_id);
std::string_view catalog_nro_sha256(const CatalogPackageRecord& pkg);
const char* catalog_channel_label(CatalogChannel channel);
LocalIdentification identify_local_app(const LocalInventoryItem& local, const CatalogSnapshot* snapshot,
                                       const SourceBinding* binding,
                                       std::string_view verified_custom_nro_sha256 = {});
SourceBinding make_catalog_binding(const LocalInventoryItem& local, const CatalogPackageRecord& pkg);
void set_catalog_source(SourceBinding& binding, const CatalogPackageRecord& pkg);
bool binding_externally_changed(const SourceBinding& binding, const LocalInventoryItem& local);
bool binding_matches_verified_catalog(const SourceBinding& binding, const CatalogPackageRecord& pkg,
                                      const LocalInventoryItem& local);

} // namespace kaiupdater
