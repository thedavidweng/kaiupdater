#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "kaiupdater/catalog_client.hpp"
#include "kaiupdater/github_client.hpp"
#include "kaiupdater/http_client.hpp"
#include "kaiupdater/install_state.hpp"
#include "kaiupdater/installer.hpp"
#include "kaiupdater/local_discovery.hpp"
#include "kaiupdater/platform_services.hpp"

namespace kaiupdater {

enum class SourceAction { Confirm, Bind, Restore, ToggleChannel, Unbind, ToggleManual, SelectAsset };

/// Thread-free synchronous inventory/source domain logic, driven by AsyncWorker's thread shell.
class SourceInventoryService final {
public:
    using EventSink = std::function<void(WorkerEvent)>;

    SourceInventoryService(HttpClient& http,
                           std::filesystem::path sdmc_root,
                           IconDecoderFn icon_decoder,
                           std::string self_nro_rel_path,
                           std::function<std::uint64_t()> clock_fn,
                           std::atomic<bool>* cancel_requested,
                           EventSink sink);

    void handle_load_inventory();
    void handle_check_all(bool force_refresh);
    void handle_install_indices(const std::vector<std::size_t>& indices, bool batch);
    void handle_source_change(SourceAction action, std::size_t index, const std::string& text);
    void handle_edit_source(SourceAction action, std::size_t index, const std::string& text);
    void handle_add_app(std::string_view input);
    void handle_release_notes(std::size_t index);
    void handle_kaihen_diagnostics();

    bool recovery_required() const { return recovery_required_; }

private:
    class CaseFoldCache;
    class InventoryLookupIndex;

    struct CustomResolution {
        std::optional<ManagedAppStatus> status;
        std::string verified_nro_sha256;
    };
    struct IconCacheEntry {
        std::shared_ptr<const DecodedIcon> icon;
        std::uint64_t generation = 0;
    };

    std::uint64_t now_epoch() const;
    std::filesystem::path config_path(std::string_view filename) const;
    const CatalogSnapshot* snapshot() const;
    bool load_sources(std::string& error);
    bool set_binding(const SourceBinding& binding, const CustomRepoEntry* custom, std::string& error,
                     CaseFoldCache* case_cache = nullptr,
                     InventoryLookupIndex* lookup_index = nullptr);
    bool flush_bindings(std::string& error);
    void publish_inventory(WorkerEvent::Kind kind, bool ok, std::string text,
                           std::optional<std::size_t> focus_index = std::nullopt);
    void rebuild_inventory(bool check_custom, bool force_refresh = false,
                           std::string_view custom_target = {}, bool force_rehash = false,
                           bool report_loading = false);
    ManagedAppStatus plan_app(const LocalInventoryItem& local, bool check_custom, bool force_refresh,
                              std::unordered_map<std::string, ReleaseFetchResult>& fetches,
                              CaseFoldCache& case_cache,
                              InventoryLookupIndex& lookup_index);
    CustomResolution resolve_custom_release(const LocalInventoryItem& local, const SourceBinding* binding,
                                            bool check_custom, bool force_refresh, bool user_manual,
                                            const CatalogManualUpdate* manual_policy, bool invalid_local,
                                            bool fold, std::unordered_map<std::string, ReleaseFetchResult>& fetches,
                                            const ManagedAppStatus& base,
                                            const InventoryLookupIndex& lookup_index);
    const SourceBinding* reconcile_binding_identity(const LocalInventoryItem& local, const SourceBinding* binding,
                                                    bool invalid_local, bool fold,
                                                    const LocalIdentification& identified,
                                                    const CustomResolution& custom, std::string& binding_error,
                                                    CaseFoldCache& case_cache,
                                                    InventoryLookupIndex& lookup_index);
    void finalize_app_status(ManagedAppStatus& app, const LocalInventoryItem& local, const SourceBinding* binding,
                             bool fold, bool user_manual,
                             const CatalogManualUpdate* manual_policy, const LocalIdentification& identified,
                             CustomResolution& custom, const std::string& binding_error,
                             const InventoryLookupIndex& lookup_index);
    InstallResult install_app(const ManagedAppStatus& app, DownloadProgressFn progress);
    std::shared_ptr<const DecodedIcon> decode_icon_cached(const LocalInventoryItem& local);

    HttpClient& http_;
    std::filesystem::path sdmc_root_;
    IconDecoderFn icon_decoder_;
    std::string self_nro_rel_path_;
    std::function<std::uint64_t()> clock_fn_;
    std::atomic<bool>* cancel_requested_;
    EventSink sink_;

    CatalogClient catalog_;
    SourceBindingStore bindings_;
    CustomRepoStore custom_repos_;
    bool sources_loaded_ = false;
    AppConfig config_;
    InstallStateStore state_;
    ReleaseCacheStore cache_;
    bool recovery_required_ = false;
    std::vector<ManagedAppStatus> apps_;
    std::vector<std::shared_ptr<const DecodedIcon>> icons_;
    std::unordered_map<std::string, IconCacheEntry> icon_cache_;
    std::uint64_t icon_generation_ = 0;
    bool defer_binding_saves_ = false;
    bool bindings_dirty_ = false;
};

} // namespace kaiupdater
