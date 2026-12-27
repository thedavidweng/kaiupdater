#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

#include "kaiupdater/async_worker.hpp"
#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/sha256.hpp"
#include "kaiupdater/updater_shell.hpp"

using namespace kaiupdater;

namespace {

using Bytes = std::vector<std::uint8_t>;
using Kind = WorkerEvent::Kind;
using Status = CatalogAppStatus;
using Level = IdentificationLevel;
namespace fs = std::filesystem;

struct Scratch {
    fs::path root = fs::path("build-host") / ("discovery-" + std::to_string(std::random_device{}()));
    Scratch() { fs::create_directories(root); }
    ~Scratch() { fs::remove_all(root); }
    fs::path config(std::string_view name) const { return root / "config/kaiupdater" / name; }
};

void put(const fs::path& path, std::string_view value) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(value.data(), static_cast<std::streamsize>(value.size()));
    assert(file);
}

void put(const fs::path& path, const Bytes& data) {
    put(path, std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
}

Bytes nro(std::string_view version, std::string_view title = "Starship", std::string_view author = "Port Team") {
    constexpr std::size_t aset = 0x200;
    constexpr std::size_t nacp = aset + 0x38;
    Bytes bytes(nacp + 0x4000);
    const auto write = [&](std::size_t offset, std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) bytes[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
    };
    write(4, 0x80);
    write(0x10, 0x304f524e);
    write(0x18, aset);
    write(0x80, 0x30444f4d);
    write(0x9c, 0x304e554f);
    write(0xa0, 2);
    write(0xa4, 1);
    write(aset, 0x54455341);
    write(aset + 24, 0x38);
    write(aset + 32, 0x4000);
    std::ranges::copy(title, bytes.begin() + nacp);
    std::ranges::copy(author, bytes.begin() + nacp + 0x200);
    std::ranges::copy(version, bytes.begin() + nacp + 0x3060);
    return bytes;
}

struct Package {
    std::string id;
    std::string repo;
    unsigned repo_id;
    std::string digest;
    std::size_t size;
    std::string version = "2.0";
    std::string verified = "2099-12-02T00:00:00Z";
    std::string filename() const { return id + ".nro"; }
    std::string url() const { return "https://github.com/" + repo + "/releases/download/release/" + filename(); }
};

std::string catalog(std::initializer_list<Package> packages) {
    std::string rows;
    for (const auto& pkg : packages) {
        if (!rows.empty()) rows += ',';
        rows += R"({"package_id":")" + pkg.id + R"(","github_repo_id":)" + std::to_string(pkg.repo_id) +
            R"(,"repo_slug":")" + pkg.repo + R"(","canonical_repo_url":"https://github.com/)" + pkg.repo +
            R"(","title":"Starship","author":"Port Team","normalized_title":"starship","normalized_author":"port team",)"
            R"("nacp_version":")" + pkg.version + R"(","nacp_lang_slot":0,"release_id":17,"release_tag":"release",)"
            R"("release_title":"New release","published_at":"2099-12-01T00:00:00Z","channel":"stable",)"
            R"("install_type":"nro","platform":"switch2","oun0_version":1,"abi_revision":0,"default_target_rel":"switch/)" +
            pkg.filename() + R"(","identity_aliases":[{"normalized_title":"former name","normalized_author":"port team"}],)"
            R"("asset":{"id":3,"name":")" + pkg.filename() + R"(","download_url":")" + pkg.url() +
            R"(","size":)" + std::to_string(pkg.size) + R"(,"sha256":")" + pkg.digest +
            R"(","updated_at":"2099-12-01T00:00:00Z","upstream_digest_verified":true},"last_verified_at":")" +
            pkg.verified + R"("})";
    }
    return R"({"schema_version":1,"generated_at":"2099-12-02T00:00:00Z","packages":[)" + rows +
        R"(],"kaihen":{"repo_slug":"ouncebrew/kaihen","github_repo_id":1,"canonical_repo_url":"https://github.com/ouncebrew/kaihen",)"
        R"("releases":[{"tag":"1","published_at":"2099-12-01T00:00:00Z","layout":"flat_legacy",)"
        R"("required_files":{"game/main":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",)"
        R"("hen/main":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",)"
        R"("ro/main":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"},)"
        R"("optional_files":{"hbmenu.nro":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"}}]}})";
}

class Http final : public HttpClient {
public:
    std::string snapshot;
    std::string date = "Thu, 03 Dec 2099 00:00:00 GMT";
    std::string release;
    std::function<HttpResponse(const HttpRequest&)> release_response;
    std::vector<std::string> requests;
    std::vector<std::string> downloads;
    Bytes download;

    HttpResponse get(const HttpRequest& request, const std::atomic<bool>*) override {
        requests.push_back(request.url);
        HttpResponse result;
        result.status_code = 200;
        if (request.url == kOfficialCatalogUrl) {
            if (snapshot.empty()) result.status_code = 503;
            result.body = snapshot;
            result.headers.push_back({"Date", date});
        } else {
            if (release_response) return release_response(request);
            result.body = release;
        }
        return result;
    }

    bool download_to_file(const HttpRequest& request, const fs::path& dest, DownloadProgressFn progress,
                          const std::atomic<bool>*, HttpResponse& result) override {
        downloads.push_back(request.url);
        put(dest, download);
        result.status_code = 200;
        return !progress || progress(download.size(), download.size());
    }
};

WorkerEvent await(AsyncWorker& worker, Kind kind) {
    for (int i = 0; i < 1000; ++i) {
        std::vector<WorkerEvent> events;
        worker.poll_events(events);
        for (auto& event : events) if (event.kind == kind) return std::move(event);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    assert(false && "worker event timed out");
    std::abort();
}

const ManagedAppStatus& app(const WorkerEvent& event, std::string_view target) {
    const auto found = std::ranges::find_if(event.apps, [&](const auto& item) {
        return item.local.entry.canonical_target_rel == target;
    });
    assert(found != event.apps.end());
    return *found;
}

std::size_t index_of(const WorkerEvent& event, std::string_view target) {
    return static_cast<std::size_t>(&app(event, target) - event.apps.data());
}


Bytes nro_with_icon(std::string_view version, std::string_view title = "Starship", std::string_view author = "Port Team") {
    auto bytes = nro(version, title, author);
    constexpr std::size_t aset = 0x200;
    const std::size_t icon_off = 0x38 + 0x4000;
    const std::size_t icon_sz = 2048;
    const auto write64 = [&](std::size_t offset, std::uint64_t value) {
        for (unsigned i = 0; i < 8; ++i) bytes[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
    };
    bytes.resize(aset + icon_off + icon_sz, 0);
    write64(aset + 8, icon_off);
    write64(aset + 16, icon_sz);
    for (std::size_t i = 0; i < icon_sz; ++i) bytes[aset + icon_off + i] = static_cast<std::uint8_t>(i * 7 + 3);
    return bytes;
}

void test_icon_cache_hit_and_invalidation() {
    Scratch sd;
    const auto target = std::string("switch/iconned/iconned.nro");
    auto bytes = nro_with_icon("1.0");
    put(sd.root / target, bytes);
    Http http;
    std::atomic<int> decodes{0};
    auto decoder = [&](const std::vector<std::uint8_t>& jpeg) {
        decodes.fetch_add(1);
        auto icon = std::make_shared<DecodedIcon>();
        icon->width = 256;
        icon->height = 256;
        icon->rgba.assign(jpeg.begin(), jpeg.end());
        return std::shared_ptr<const DecodedIcon>(icon);
    };
    AsyncWorker worker(http, sd.root, decoder);
    worker.start_load_inventory();
    auto event = await(worker, Kind::InventoryLoaded);
    const auto icons_index = index_of(event, target);
    assert(event.icons.size() == event.apps.size() && event.icons[icons_index] != nullptr);
    const int first = decodes.load();
    assert(first == 1);

    worker.start_load_inventory();
    event = await(worker, Kind::InventoryLoaded);
    assert(decodes.load() == first);
    assert(event.icons[index_of(event, target)] != nullptr);

    auto mutated = nro_with_icon("1.1");
    mutated.back() ^= 0xff;
    put(sd.root / target, mutated);
    fs::last_write_time(sd.root / target, fs::file_time_type::clock::now() + std::chrono::seconds(30));
    worker.start_load_inventory();
    event = await(worker, Kind::InventoryLoaded);
    assert(decodes.load() == first + 1);
    assert(event.icons[index_of(event, target)] != nullptr);
}

void test_clean_rebuild_skips_hash_and_binding_writes() {
    Scratch sd;
    const auto target = std::string("switch/exact-a.nro");
    const auto target_b = std::string("switch/exact-b.nro");
    const auto local_a = nro("1.0", "Alpha", "Dev");
    const auto local_b = nro("1.0", "Beta", "Dev");
    put(sd.root / target, local_a);
    put(sd.root / target_b, local_b);
    Package pkg_a{"alpha", "team/alpha", 41, sha256_hex(local_a), local_a.size(), "1.0"};
    Package pkg_b{"beta", "team/beta", 42, sha256_hex(local_b), local_b.size(), "1.0"};
    Http http;
    http.snapshot = catalog({pkg_a, pkg_b});
    AsyncWorker worker(http, sd.root);
    worker.start_load_inventory();
    assert(await(worker, Kind::InventoryLoaded).ok);
    worker.start_check_all(false);
    auto event = await(worker, Kind::CheckFinished);
    assert(app(event, target).binding && app(event, target_b).binding);

    std::string error;
    SourceBindingStore persisted;
    assert(persisted.load(sd.config("bindings.json"), error));
    assert(persisted.entries.contains(target) && persisted.entries.contains(target_b));
    assert(persisted.entries.at(target).package_id == "alpha" && persisted.entries.at(target_b).package_id == "beta");

    const auto hashes = sd.config("local_hashes.json");
    const auto bindings = sd.config("bindings.json");
    assert(fs::exists(hashes) && fs::exists(bindings));
    const auto sentinel = fs::file_time_type::clock::now() - std::chrono::hours(2);
    fs::last_write_time(hashes, sentinel);
    fs::last_write_time(bindings, sentinel);

    worker.start_load_inventory();
    event = await(worker, Kind::InventoryLoaded);
    assert(event.ok);
    assert(fs::last_write_time(hashes) == sentinel);
    assert(fs::last_write_time(bindings) == sentinel);

    put(sd.root / target, nro("1.1", "Alpha", "Dev"));
    fs::last_write_time(sd.root / target, fs::file_time_type::clock::now() + std::chrono::seconds(30));
    worker.start_load_inventory();
    event = await(worker, Kind::InventoryLoaded);
    assert(event.ok);
    assert(fs::last_write_time(hashes) != sentinel);
}

void test_discovery_and_hash_cache() {
    Scratch sd;
    const auto first = nro("1.0");
    const auto second = nro("2.0");
    put(sd.root / "switch/Standalone.NRO", first);
    put(sd.root / "switch/dir/Child.nro", first);
    put(sd.root / "switch/broken.nro", "bad");
    auto no_nacp = first;
    no_nacp.resize(0x200);
    put(sd.root / "switch/no-nacp.nro", no_nacp);
    for (const auto* excluded : {"switch/dir/nested/deep.nro", "switch/tmp/staged.nro", "switch/.hidden.nro",
                                 "switch/.hidden/child.nro", "switch/hbmenu.nro", "hbmenu.nro",
                                 "switch/KaiUpdater/KaiUpdater.nro", "config/kaiupdater/tmp/staged.nro"}) {
        put(sd.root / excluded, first);
    }
    fs::create_directory_symlink(fs::absolute(sd.root / "config/kaiupdater/tmp"), sd.root / "switch/linked");
    SourceBinding binding;
    binding.canonical_target_rel = "switch/Absent.nro";
    binding.repo_slug = "team/absent";
    binding.confirmed = true;
    SourceBindingStore bindings;
    bindings.entries.emplace(binding.canonical_target_rel, binding);
    CustomRepoStore custom;
    InstallStateStore state;
    const auto cache = sd.config("local_hashes.json");
    const auto scan = [&] {
        return discover_local_inventory(sd.root, cache, bindings, custom, state, "switch/KaiUpdater/KaiUpdater.nro");
    };
    const auto inventory = scan();
    assert(inventory.size() == 5 && !inventory.back().installed);
    const auto look = [](const auto& items, std::string_view target) -> const LocalInventoryItem& {
        const auto it = std::ranges::find_if(items, [&](const auto& item) { return item.entry.id == target; });
        assert(it != items.end());
        return *it;
    };
    assert(look(inventory, "switch/dir/Child.nro").nro.valid_nacp);
    assert(!look(inventory, "switch/broken.nro").nro.valid_nro);
    assert(!look(inventory, "switch/no-nacp.nro").nro.valid_nacp);
    const auto path = sd.root / "switch/Standalone.NRO";
    const auto time = fs::last_write_time(path);
    put(path, second);
    fs::last_write_time(path, time);
    const auto cached = scan();
    assert(look(cached, "switch/Standalone.NRO").disk_sha256 == sha256_hex(first));
    fs::last_write_time(path, time + std::chrono::seconds(10));
    const auto updated = scan();
    assert(look(updated, "switch/Standalone.NRO").disk_sha256 == sha256_hex(second));
    assert(look(updated, "switch/Standalone.NRO").effective_local_version == "2.0");
}

void test_catalog_identity_and_switching() {
    Scratch sd;
    constexpr std::string_view target = "switch/Starship/local.nro";
    const auto old = nro("1.0", " Former Name ", "Port Team");
    const auto current = nro("2.0");
    put(sd.root / target, old);
    put(sd.root / "switch/starship-fork.nro", nro("1.0", "Unrelated", "Other"));
    put(sd.root / "switch/unidentified.nro", nro("1.0", "Unknown", "Other"));

    Package upstream{"starship-main", "first/starship", 21, sha256_hex(current), current.size()};
    const auto fork_nro = nro("20261128.1");
    Package fork{"starship-fork", "second/starship", 22, sha256_hex(fork_nro), fork_nro.size(), "20261128.1"};
    Http http;
    http.snapshot = catalog({upstream, fork});
    http.download = current;
    AsyncWorker worker(http, sd.root);
    worker.start_load_inventory();
    assert(await(worker, Kind::InventoryLoaded).ok);
    worker.start_check_all(false);
    auto event = await(worker, Kind::CheckFinished);
    assert(http.requests == std::vector<std::string>{std::string(kOfficialCatalogUrl)});
    const auto& match = app(event, target);
    assert(match.identification_level == Level::NacpHeuristic);
    assert(match.catalog_status == Status::SourceConfirmationRequired && match.catalog_candidates.size() == 2);
    assert(app(event, "switch/starship-fork.nro").identification_level == Level::FilenameSuggestion);
    assert(app(event, "switch/unidentified.nro").identification_level == Level::Unidentified);
    assert(select_batch_update_indices(event.apps).empty());

    worker.start_confirm_source(index_of(event, target), upstream.id);
    event = await(worker, Kind::SourceChanged);
    assert(event.ok && app(event, target).binding->confirmed);
    assert(app(event, target).catalog_status == Status::UpdateAvailable);
    assert(select_batch_update_indices(event.apps) == std::vector{index_of(event, target)});

    worker.start_install_indices({index_of(event, target)});
    assert(await(worker, Kind::BatchFinished).succeeded == 1);
    InstallStateStore state;
    std::string error;
    assert(state.load(sd.config("state.json"), error));
    auto installed = state.find(std::string(target));
    assert(installed && installed->repo == upstream.repo && installed->package_id == upstream.id &&
           installed->github_repo_id == upstream.repo_id && installed->nacp_version == "2.0");

    worker.start_load_inventory();
    event = await(worker, Kind::InventoryLoaded);
    assert(app(event, target).identification_level == Level::PersistedBinding);
    assert(app(event, target).binding->repo_slug == upstream.repo);
    worker.start_bind_source(index_of(event, target), fork.repo);
    event = await(worker, Kind::SourceChanged);
    assert(event.ok && app(event, target).binding->can_restore_upstream());
    assert(app(event, target).catalog_status == Status::UpdateAvailable);
    assert(select_batch_update_indices(event.apps).empty());
    assert(state.load(sd.config("state.json"), error) && state.find(std::string(target))->repo == upstream.repo);

    http.download = fork_nro;
    worker.start_install_indices({index_of(event, target)});
    assert(await(worker, Kind::BatchFinished).succeeded == 1);
    worker.start_load_inventory();
    event = await(worker, Kind::InventoryLoaded);
    assert(!app(event, target).binding->source_switched_pending_install);
    assert(state.load(sd.config("state.json"), error) && state.size() == 1);
    assert(state.find(std::string(target))->repo == fork.repo);

    worker.start_restore_upstream(index_of(event, target));
    event = await(worker, Kind::SourceChanged);
    assert(event.ok && !app(event, target).binding->can_restore_upstream());
    assert(app(event, target).binding->source_switched_pending_install);
    assert(state.load(sd.config("state.json"), error) && state.size() == 1);

    put(sd.root / target, nro("1.0", "Conflicting", "Different"));
    fs::last_write_time(sd.root / target, fs::file_time_type::clock::now() + std::chrono::seconds(20));
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(app(event, target).identity_conflict && app(event, target).catalog_status == Status::SourceConfirmationRequired);
    assert(app(event, target).local.state_invalidated_externally && app(event, target).local.effective_local_version == "1.0");
    worker.start_confirm_source(index_of(event, target), upstream.id);
    event = await(worker, Kind::SourceChanged);
    assert(event.ok && !app(event, target).identity_conflict);

    upstream.repo_id = 77;
    http.snapshot = catalog({upstream});
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(app(event, target).identity_conflict && app(event, target).binding->github_repo_id == 21);
    worker.start_bind_source(index_of(event, "switch/unidentified.nro"), upstream.repo);
    event = await(worker, Kind::SourceChanged);
    assert(event.ok && app(event, "switch/unidentified.nro").binding->confirmed);
    assert(std::ranges::all_of(http.requests, [](const auto& url) { return url == kOfficialCatalogUrl; }));
}

void test_single_heuristic_survives_restart() {
    Scratch sd;
    const std::string target = "switch/personal-name.nro";
    put(sd.root / target, nro("1.0"));
    const auto remote = nro("2.0");
    const Package upstream{"starship", "team/starship", 33, sha256_hex(remote), remote.size()};
    Http http;
    http.snapshot = catalog({upstream});
    {
        AsyncWorker worker(http, sd.root);
        worker.start_load_inventory();
        assert(await(worker, Kind::InventoryLoaded).ok);
        worker.start_check_all(false);
        auto event = await(worker, Kind::CheckFinished);
        const auto& proposed = app(event, target);
        assert(proposed.identification_level == Level::NacpHeuristic);
        assert(proposed.catalog_status == Status::SourceConfirmationRequired && proposed.catalog_candidates.size() == 1);
        worker.start_confirm_source(index_of(event, target), upstream.id);
        assert(await(worker, Kind::SourceChanged).ok);
    }
    http.requests.clear();
    AsyncWorker restarted(http, sd.root);
    restarted.start_load_inventory();
    const auto event = await(restarted, Kind::InventoryLoaded);
    const auto& installed = app(event, target);
    assert(installed.identification_level == Level::PersistedBinding && installed.binding->confirmed);
    assert(installed.catalog_status == Status::StaleMetadata && http.requests.empty());
}

void test_exact_matches_and_freshness() {
    Scratch sd;
    const auto local = nro("1.0");
    const auto remote = nro("2.0");
    const std::string target = "switch/exact.nro";
    put(sd.root / target, local);
    Package first{"first", "team/first", 31, sha256_hex(local), local.size(), "1.0"};
    Package second{"second", "team/second", 32, sha256_hex(local), local.size(), "1.0"};
    Http http;
    http.snapshot = catalog({first, second});
    AsyncWorker worker(http, sd.root);
    worker.start_load_inventory();
    assert(await(worker, Kind::InventoryLoaded).ok);
    worker.start_check_all(false);
    auto event = await(worker, Kind::CheckFinished);
    assert(app(event, target).identification_level == Level::ExactSha256);
    assert(app(event, target).catalog_status == Status::SourceConfirmationRequired);
    assert(app(event, target).catalog_candidates.size() == 2 && !app(event, target).binding);
    http.snapshot = catalog({first});
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    const auto& exact = app(event, target);
    assert(exact.identification_level == Level::ExactSha256 && exact.catalog_status == Status::UpToDate);
    assert(exact.binding->confirmed && exact.binding->original_repo_slug == first.repo);

    first.digest = sha256_hex(remote);
    http.snapshot = catalog({first, second});
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(app(event, target).binding->repo_slug == first.repo);
    assert(app(event, target).catalog_status == Status::DifferentBuildReplacedAsset);
    assert(select_batch_update_indices(event.apps).empty());

    first.version = "2.0";
    first.verified = "2099-11-29T00:00:00Z";
    http.snapshot = catalog({first, second});
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(app(event, target).catalog_status == Status::StaleMetadata);
    assert(select_batch_update_indices(event.apps).empty());
    first.verified = "2099-12-02T00:00:00Z";
    http.snapshot = catalog({first, second});
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(select_batch_update_indices(event.apps).size() == 1);

    http.snapshot.clear();
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(app(event, target).catalog_status == Status::StaleMetadata);
    assert(select_batch_update_indices(event.apps).empty());

    http.snapshot = catalog({first, second});
    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(select_batch_update_indices(event.apps).size() == 1);

    // An external change with identical size and mtime retains cached hashes during ordinary
    // browsing, pre-commit local SHA-256 verification refuses promotion, and explicit refresh
    // forces authoritative SHA-256 revalidation on disk.
    const auto path = sd.root / target;
    const auto time = fs::last_write_time(path);
    put(path, nro("1.1"));
    fs::last_write_time(path, time);
    worker.start_load_inventory();
    const auto browsed = await(worker, Kind::InventoryLoaded);
    assert(app(browsed, target).local.disk_sha256 == sha256_hex(local));

    http.download = remote;
    worker.start_batch_install({index_of(event, target)});
    assert(await(worker, Kind::BatchFinished).failed == 1);
    assert(parse_nro_file(path).display_version == "1.1");

    worker.start_check_all(false);
    event = await(worker, Kind::CheckFinished);
    assert(app(event, target).local.disk_sha256 == sha256_hex(nro("1.1")));
    assert(app(event, target).local.effective_local_version == "1.1");
    assert(app(event, target).identity_conflict);
    assert(app(event, target).catalog_status == Status::SourceConfirmationRequired);
    assert(app(event, target).binding && app(event, target).binding->repo_slug == first.repo);
    assert(select_batch_update_indices(event.apps).empty());
}

void test_legacy_migration() {
    Scratch sd;
    put(sd.config("repos.json"), R"({"apps":[{"name":"Name","repo":"Owner/Legacy","asset":"Legacy*.nro","type":"nro","target":"sdmc:/switch//Legacy.nro","prerelease":true,"sha256_asset":"SHA256SUMS"}]})");
    put(sd.config("state.json"), R"({"schema_version":1,"records":{
        "older/fork|switch/Legacy.nro":{"release_id":1,"installed_at":10},
        "Owner/Legacy|switch/Legacy.nro":{"target_path":"sdmc:/switch//Legacy.nro","release_id":2,"release_tag":"old","asset_id":4,"asset_name":"Legacy.nro","installed_paths":["switch/Legacy.nro","switch/resource.dat"],"installed_at":20},
        "third/fork|switch/Legacy.nro":{"repo":"Owner/Legacy","release_id":3,"release_tag":"release","asset_id":7,"asset_name":"Legacy.nro","installed_paths":["switch/Legacy.nro","switch/resource.dat"],"installed_sha256":"retained","installed_at":20}
    }})");
    Http http;
    AsyncWorker worker(http, sd.root);
    worker.start_load_inventory();
    auto event = await(worker, Kind::InventoryLoaded);
    const auto& legacy = app(event, "switch/Legacy.nro");
    assert(event.ok && legacy.binding->confirmed && legacy.binding->source_kind == SourceKind::CustomRepo);
    CustomRepoStore custom;
    SourceBindingStore sources;
    InstallStateStore state;
    std::string error;
    assert(custom.load(sd.config("custom_repos.json"), error) && custom.entries.size() == 1);
    assert(sources.load(sd.config("bindings.json"), error) && sources.entries.size() == 1);
    const auto& entry = custom.entries.begin()->second;
    assert(entry.name == "Name" && entry.repo == "Owner/Legacy" && entry.asset == "Legacy*.nro" &&
           entry.target == "sdmc:/switch//Legacy.nro" && entry.prerelease && entry.sha256_asset == "SHA256SUMS");
    assert(state.load(sd.config("state.json"), error) && state.size() == 1);
    const auto record = state.find("switch/Legacy.nro");
    assert(record && record->repo == "Owner/Legacy" && record->target_path == record->canonical_target_rel &&
           record->release_id == 3 && record->release_tag == "release" && record->asset_id == 7 &&
           record->asset_name == "Legacy.nro" && record->installed_paths.size() == 2 &&
           record->installed_sha256 == "retained" && record->installed_at == 20);
    std::string migrated;
    assert(read_file_bounded(sd.config("state.json"), 8192, migrated, error));
    assert(migrated.find("\"schema_version\": 2") != std::string::npos);
    assert(migrated.find("|switch/") == std::string::npos);
    assert(fs::exists(sd.config("repos.json")));

    worker.start_unbind_source(index_of(event, "switch/Legacy.nro"));
    event = await(worker, Kind::SourceChanged);
    assert(event.ok && event.apps.empty());
    worker.shutdown();
    AsyncWorker restarted(http, sd.root);
    restarted.start_load_inventory();
    event = await(restarted, Kind::InventoryLoaded);
    assert(event.ok && event.apps.empty());
}

struct ControllerDriver {
    UpdaterController controller;
    bool exit_requested = false;

    explicit ControllerDriver(WorkerBackend& worker) : controller(worker) {}

    void press(InputSnapshot buttons) {
        controller.step({}, exit_requested);
        controller.step(buttons, exit_requested);
    }

    void idle() {
        for (int i = 0; controller.view().busy && i < 1000; ++i) {
            controller.step({}, exit_requested);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(!controller.view().busy);
    }

    void menu(std::string_view item) {
        press({.minus_held = true});
        const auto& view = controller.view();
        assert(view.modal == ModalKind::SourceMenu);
        const auto found = std::ranges::find(view.menu_items, item);
        assert(found != view.menu_items.end());
        for (auto it = view.menu_items.begin(); it != found; ++it) press({.down_held = true});
        press({.a_held = true});
    }
};

void test_diagnostics_modal_uses_worker_sd_reports() {
    Scratch sd;
    put(sd.root / "kaihen/bin/hen/main", "installed-core");
    const std::string libounce_bytes = "libounce-binary";
    put(sd.root / "kaihen/lib/libounce.so.1", libounce_bytes);
    put(sd.root / "kaihen/system.json",
        R"({"version":"20261128.1","components":[{"name":"libounce","version":"20261127-1","files":[{"path":"kaihen/lib/libounce.so.1","sha256":")" +
            sha256_hex(libounce_bytes) + R"(","size":)" + std::to_string(libounce_bytes.size()) + "}]}]}");
    put(sd.root / "kaihen/plugins/ftpd.nso", "plugin");

    Http http;
    AsyncWorker worker(http, sd.root);
    ControllerDriver ui(worker);
    KaihenRuntimeStatus runtime;
    runtime.queried = runtime.ro_session_available = runtime.hen_session_available = true;
    runtime.protocol_version = 13;
    runtime.compiled_protocol_version = 12;
    runtime.process_id = 42;
    runtime.published_plugins = {"ftpd"};
    ui.controller.set_kaihen_runtime(runtime);
    ui.idle();
    const auto& view = ui.controller.view();
    // Normal startup must NOT eagerly hash kaiHEN SD / shared libraries!
    assert(!view.kaihen_diagnostics.sd.inspected);
    assert(view.kaihen_diagnostics.sd.system_json_status == SystemJsonStatus::Unverified);

    ui.menu("kaiHEN System Diagnostics (Read-Only)");
    assert(view.modal == ModalKind::Diagnostics);
    ui.idle();
    assert(view.kaihen_diagnostics.sd.inspected);
    assert(view.kaihen_diagnostics.sd.system_json_status == SystemJsonStatus::Verified);
    for (const std::string_view expected : {"HEN PID 42", "protocol 13", "Active IPC plugins: ftpd",
             "system.json: verified (manifest version 20261128.1)", "libounce 20261127-1", "libounce.so.1", "ftpd.nso",
             "Read-only diagnostic: KaiUpdater never modifies kaiHEN, hbmenu, plugins, or bootstrap.bin."}) {
        assert(view.modal_body.find(expected) != std::string::npos);
    }
    assert(view.modal_body.find("Installed SD kaiHEN Release") == std::string::npos);
    ui.press({.down_held = true});
    assert(view.notes_scroll == 1);
    ui.press({.b_held = true});

    assert(fs::remove(sd.root / "kaihen/lib/libounce.so.1"));
    ui.menu("kaiHEN System Diagnostics (Read-Only)");
    ui.idle();
    assert(view.modal_body.find("system.json: checksum_mismatch") != std::string::npos);
}

void test_catalog_release_notes_revalidate_on_reopen() {
    Scratch sd;
    const auto latest = nro("2.0");
    const Package pkg{"starship", "team/starship", 33, sha256_hex(latest), latest.size()};
    put(sd.config("catalog_v1.json"), catalog({pkg}));
    put(sd.root / "switch/starship.nro", nro("1.0"));
    SourceBindingStore bindings;
    auto& binding = bindings.entries["switch/starship.nro"];
    binding.canonical_target_rel = "switch/starship.nro";
    binding.repo_slug = pkg.repo;
    binding.package_id = pkg.id;
    binding.github_repo_id = pkg.repo_id;
    binding.source_kind = SourceKind::CatalogPackage;
    binding.confirmed = true;
    std::string error;
    assert(bindings.save(sd.config("bindings.json"), error));

    Http http;
    http.snapshot = catalog({pkg});
    const std::string etag = "\"notes-version\"";
    http.release_response = [&](const HttpRequest& request) {
        assert(request.url == "https://api.github.com/repos/team/starship/releases/tags/release");
        const auto conditional = std::ranges::find(request.headers, "If-None-Match", &HttpHeader::name);
        HttpResponse result;
        if (http.requests.size() == 1) {
            assert(conditional == request.headers.end());
            result.status_code = 200;
            result.headers = {{"ETag", etag}};
            result.body = R"({"tag_name":"release","body":"# Changes\n- Fix a crash"})";
        } else {
            assert(conditional != request.headers.end() && conditional->value == etag);
            if (http.requests.size() == 2) result.status_code = 304;
            else result.error = "offline";
        }
        return result;
    };
    AsyncWorker worker(http, sd.root);
    ControllerDriver ui(worker);
    ui.idle();
    const auto& view = ui.controller.view();
    assert(view.rows.front().status == UpdateStatus::UpdateAvailable);
    constexpr std::string_view loading = "Loading release notes from GitHub...";
    const auto open_and_expect = [&](std::string_view expected) {
        ui.menu("View Release Notes");
        assert(view.modal == ModalKind::ReleaseNotes && view.modal_body == loading);
        for (int i = 0; view.modal_body == loading && i < 1000; ++i) {
            ui.controller.step({}, ui.exit_requested);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(view.modal == ModalKind::ReleaseNotes && view.modal_body == expected);
        assert(view.rows.front().status == UpdateStatus::UpdateAvailable);
        ui.press({.b_held = true});
    };
    open_and_expect("# Changes\n- Fix a crash");
    ReleaseCacheStore cache;
    assert(cache.load(sd.config("cache.json"), error));
    assert(cache.find("team/starship|tag|release")->etag == etag);
    open_and_expect("# Changes\n- Fix a crash");
    open_and_expect("Release notes unavailable (offline). Package metadata and updates remain available from catalog.");
    assert(http.requests.size() == 3);
}

void test_custom_source_management_with_local_hash_only() {
    Scratch sd;
    Http http;
    http.download = nro("2.0");
    const auto asset = [&](unsigned id, std::string_view name) {
        return R"({"id":)" + std::to_string(id) + R"(,"name":")" + std::string(name) +
            R"(","browser_download_url":"https://github.com/team/custom/releases/download/v2/)" +
            std::string(name) + R"(","size":)" + std::to_string(http.download.size()) + "}";
    };
    http.release = R"({"id":8,"tag_name":"v2.0","assets":[)" + asset(7, "Custom.zip") + "," +
        asset(9, "Custom-ja.NRO") + "," + asset(10, "hbmenu.nro") + "]}";
    const auto prerelease = R"([{"id":11,"tag_name":"v3.0-rc.1","prerelease":true,"assets":[)" +
        asset(12, "Custom-ja.NRO") + "]}]";
    http.release_response = [&](const HttpRequest& request) {
        HttpResponse result;
        result.status_code = 200;
        result.body = request.url.ends_with("/releases?per_page=10") ? prerelease : http.release;
        return result;
    };
    AsyncWorker worker(http, sd.root);
    ControllerDriver ui(worker);
    ui.idle();
    ui.menu("Add App from GitHub URL");
    assert(ui.controller.take_keyboard_request());
    ui.controller.on_keyboard_submitted({true, "team/custom"});
    ui.idle();

    const auto& view = ui.controller.view();
    assert(view.modal == ModalKind::AssetPicker);
    assert((view.menu_items == std::vector<std::string>{"Custom.zip", "Custom-ja.NRO"}));
    assert(http.downloads.empty());
    ui.press({.down_held = true});
    ui.press({.a_held = true});
    ui.idle();
    assert(view.modal == ModalKind::None && view.rows.size() == 1);

    const std::string target = "switch/custom/custom.nro";
    std::string error;
    CustomRepoStore definitions;
    assert(definitions.load(sd.config("custom_repos.json"), error));
    assert(definitions.entries.at({target, "team/custom"}).asset == "Custom-ja.NRO");
    assert(view.rows.front().local_hash_only && !view.rows.front().has_cryptographic_verification);
    assert(view.rows.front().status_detail.find("no publisher checksum") != std::string::npos);
    ui.press({.y_held = true});
    assert(view.modal_title == "No Eligible Batch Updates");
    assert(http.downloads.empty() && !fs::exists(sd.root / target));
    ui.press({.b_held = true});

    ui.press({.a_held = true});
    assert(view.modal == ModalKind::ConfirmAction && !view.modal_focus_confirm);
    assert(view.modal_body.find(kLocalHashOnlyLabel) != std::string::npos);
    assert(http.downloads.empty());
    ui.press({.right_held = true});
    ui.press({.a_held = true});
    ui.idle();
    assert(http.downloads.size() == 1);
    assert(parse_nro_file(sd.root / target).display_version == "2.0");

    ui.menu("Switch Channel: Stable -> Prerelease");
    ui.idle();
    assert(http.requests.back().ends_with("/releases?per_page=10"));
    assert(view.rows.front().remote_version == "v3.0-rc.1");
    assert(view.rows.front().status == UpdateStatus::UpdateAvailable);
    assert(definitions.load(sd.config("custom_repos.json"), error));
    assert(definitions.entries.at({target, "team/custom"}).prerelease);

    ui.menu("Switch Channel: Prerelease -> Stable");
    ui.idle();
    assert(http.requests.back().ends_with("/releases/latest"));
    assert(view.rows.front().remote_version == "v2.0");
    assert(definitions.load(sd.config("custom_repos.json"), error));
    assert(!definitions.entries.at({target, "team/custom"}).prerelease);

    ui.menu("Unbind / Remove Custom Source");
    ui.idle();
    assert(view.rows.size() == 1 && view.rows.front().installed && view.rows.front().repo.empty());
    assert(definitions.load(sd.config("custom_repos.json"), error) && definitions.entries.empty());
    SourceBindingStore bindings;
    assert(bindings.load(sd.config("bindings.json"), error) && bindings.entries.empty());
    std::string sha;
    assert(sha256_file(sd.root / target, sha, error) && sha == sha256_hex(http.download));
}

class KeyboardPlatform final : public PlatformServices {
public:
    std::string input;
    bool success = false;
    bool prompted = false;
    UpdaterView view;

    ServiceResult init_exit_lock() override { return {}; }
    void exit_exit_lock() override {}
    ServiceResult init_display() override { return {}; }
    ServiceResult resize_display() override { return {}; }
    void exit_display() override {}
    ServiceResult init_input() override { return {}; }
    void exit_input() override {}
    ServiceResult init_network() override { return {}; }
    void reset_network() override {}
    void exit_network() override {}
    ServiceResult init_shared_font() override { return {}; }
    void exit_shared_font() override {}
    bool read_dark_theme() override { return true; }
    bool is_network_connected() override { return true; }
    std::uint32_t viewport_width() const override { return 1280; }
    std::uint32_t viewport_height() const override { return 720; }

    InputSnapshot poll_frame() override {
        assert(++frames_ < 2000);
        if (!view.busy && !opened_) {
            opened_ = true;
            return {.minus_held = true};
        }
        if (view.modal == ModalKind::SourceMenu && !prompted) return {.a_held = true};
        if (prompted && !view.busy && released_) {
            success = view.modal != ModalKind::Error;
            return {.plus_held = true};
        }
        if (prompted) released_ = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return {};
    }

    SwkbdResult prompt_software_keyboard(const SwkbdRequest& request) override {
        assert(request.header_text == "Add App from GitHub URL" && request.max_len == 256);
        assert(request.initial_text == "https://github.com/");
        prompted = true;
        return {true, input};
    }

    void render(const UpdaterView& current) override { view = current; }

private:
    bool opened_ = false;
    bool released_ = false;
    int frames_ = 0;
};

void test_keyboard_add_app() {
    const auto contents = nro("2.0");
    const Package pkg{"starship", "team/starship", 33, sha256_hex(contents), contents.size()};
    const auto exercise = [&](std::string input, bool setup_catalog, bool expected_ok, std::string_view api = {}) {
        Scratch sd;
        Http http;
        http.download = contents;
        http.release = R"({"id":8,"tag_name":"release/2","assets":[{"id":9,"name":"Custom.NRO",)"
            R"("browser_download_url":"https://github.com/team/custom/releases/asset","size":)" +
            std::to_string(contents.size()) + R"(,"digest":"sha256:)" + sha256_hex(contents) + R"("}]})";
        if (setup_catalog) put(sd.config("catalog_v1.json"), catalog({pkg}));
        AsyncWorker worker(http, sd.root);
        KeyboardPlatform platform;
        platform.input = std::move(input);
        AppShell shell(platform, worker);
        assert(shell.run().reason == ShellExitReason::UserPlus && platform.prompted);
        assert(platform.success == expected_ok);
        assert(http.downloads.size() == static_cast<std::size_t>(expected_ok));
        if (!expected_ok) {
            assert(http.requests.empty());
            return;
        }
        const auto rel = setup_catalog ? "switch/starship.nro" : "switch/custom/Custom.NRO";
        assert(parse_nro_file(sd.root / rel).display_version == "2.0");
        SourceBindingStore bindings;
        std::string error;
        assert(bindings.load(sd.config("bindings.json"), error));
        const auto& binding = bindings.entries.at(rel);
        assert(binding.confirmed && binding.confirmed_local_sha256 == sha256_hex(contents));
        assert(binding.source_kind == (setup_catalog ? SourceKind::CatalogPackage : SourceKind::CustomRepo));
        if (api.empty()) assert(http.requests.empty());
        else {
            assert(http.requests == std::vector<std::string>{std::string(api)});
            CustomRepoStore custom;
            assert(custom.load(sd.config("custom_repos.json"), error) && custom.entries.size() == 1);
            assert(custom.entries.begin()->second.asset == "Custom.NRO");
            assert(custom.entries.begin()->second.pinned_tag == (api.ends_with("release%2F2") ? "release/2" : ""));
        }
    };
    exercise("https://github.com/Team/Starship", true, true);
    exercise("https://github.com/team/custom", false, true, "https://api.github.com/repos/team/custom/releases/latest");
    exercise("https://github.com/team/custom/releases/tag/release/2", false, true,
             "https://api.github.com/repos/team/custom/releases/tags/release%2F2");
    exercise("https://github.com/", false, false);
    exercise("ouncebrew/kaihen", false, false);
    exercise("https://github.com/NerdsMcGee/kaihen-ftpd-plugin", false, false);
}

} // namespace

void test_competing_forks_identical_nacp_external_replacement() {
    Scratch sd;
    constexpr std::string_view target = "switch/mgba/mgba.nro";
    // Both forks share identical NACP title ("Starship") and author ("Port Team") via catalog() helper.
    const auto sideloaded_unverified = nro("0.9.0");
    const auto fork_a_v1 = nro("1.0.0");
    const auto fork_a_v2 = nro("2.0.0");
    const auto fork_b_older_unverified = nro("1.5.0-forkb");
    const auto fork_b_v2 = nro("2.5.0-forkb");

    put(sd.root / target, sideloaded_unverified);
    Package fork_a{"gba-kaihen", "jackspence7/GBA-kaiHEN", 101, sha256_hex(fork_a_v1), fork_a_v1.size(), "1.0.0"};
    Package fork_b{"mgba-switch2", "wowilookgood/mgba", 102, sha256_hex(fork_b_v2), fork_b_v2.size(), "2.5.0-forkb"};

    Http http;
    http.snapshot = catalog({fork_a, fork_b});
    http.download = fork_a_v1;

    AsyncWorker worker(http, sd.root);
    ControllerDriver ui(worker);
    ui.idle();
    ui.press({.x_held = true});
    ui.idle();

    const auto& view = ui.controller.view();
    assert(view.rows.size() == 1);
    assert(view.rows[0].catalog_status == Status::SourceConfirmationRequired);

    // Confirm Fork A initially from heuristic match (default focus is Confirm when no conflict).
    ui.press({.a_held = true});
    assert(view.modal == ModalKind::ConfirmAction && view.modal_focus_confirm);
    assert(view.modal_body.find("jackspence7/GBA-kaiHEN") != std::string::npos);
    assert(view.modal_body.find("wowilookgood/mgba") != std::string::npos);
    ui.press({.a_held = true});
    ui.idle();
    assert(view.rows[0].repo == fork_a.repo);
    assert(view.rows[0].catalog_status == Status::UpdateAvailable);

    // Externally replace the bound sideloaded binary with Fork B's unverified build (identical NACP title & author!).
    const auto preserved_mtime = fs::last_write_time(sd.root / target);
    put(sd.root / target, fork_b_older_unverified);
    fs::last_write_time(sd.root / target, preserved_mtime);

    // Explicit refresh (X) forces authoritative SHA-256 revalidation and triggers source reconfirmation.
    ui.press({.x_held = true});
    ui.idle();
    assert(view.rows[0].catalog_status == Status::SourceConfirmationRequired);
    assert(view.rows[0].local_version == "1.5.0-forkb");
    assert(view.rows[0].repo == fork_a.repo);

    SourceBindingStore persisted;
    std::string error;
    assert(persisted.load(sd.config("bindings.json"), error));
    assert(persisted.entries.at(std::string(target)).package_id == fork_a.id);
    assert(persisted.entries.at(std::string(target)).reconfirmation_required);

    // Excluded from automatic batch updates.
    ui.press({.y_held = true});
    assert(view.modal_title == "No Eligible Batch Updates");
    ui.press({.b_held = true});

    // Putting back the unverified sideloaded binary must NOT auto-clear the conflict.
    put(sd.root / target, sideloaded_unverified);
    ui.press({.x_held = true});
    ui.idle();
    assert(view.rows[0].catalog_status == Status::SourceConfirmationRequired);

    // Replacing with an exact verified artifact from the already bound Fork A MUST automatically clear the conflict.
    put(sd.root / target, fork_a_v1);
    ui.press({.x_held = true});
    ui.idle();
    assert(view.rows[0].catalog_status == Status::UpToDate);
    assert(persisted.load(sd.config("bindings.json"), error));
    assert(!persisted.entries.at(std::string(target)).reconfirmation_required);

    // Publish Fork A v2.0.0 and externally replace local binary with Fork B older build again.
    fork_a.digest = sha256_hex(fork_a_v2);
    fork_a.size = fork_a_v2.size();
    fork_a.version = "2.0.0";
    http.snapshot = catalog({fork_a, fork_b});
    put(sd.root / target, fork_b_older_unverified);
    ui.press({.x_held = true});
    ui.idle();
    assert(view.rows[0].catalog_status == Status::SourceConfirmationRequired);

    // Confirmation modal surfaces BOTH existing binding and competing Fork B, with Cancel focused by default.
    ui.press({.a_held = true});
    assert(view.modal == ModalKind::ConfirmAction && !view.modal_focus_confirm);
    assert(view.modal_body.find("Current binding: jackspence7/GBA-kaiHEN") != std::string::npos);
    assert(view.modal_body.find("jackspence7/GBA-kaiHEN (Stable, current binding)") != std::string::npos);
    assert(view.modal_body.find("wowilookgood/mgba (Stable)") != std::string::npos);

    // Select competing Fork B and confirm source (must NOT overwrite yet, and must stay excluded from batch).
    ui.press({.down_held = true});
    assert(view.modal_body.find("https://github.com/wowilookgood/mgba") != std::string::npos);
    ui.press({.right_held = true});
    ui.press({.a_held = true});
    ui.idle();
    assert(http.downloads.empty());
    assert(parse_nro_file(sd.root / target).display_version == "1.5.0-forkb");
    assert(view.rows[0].repo == fork_b.repo);

    ui.press({.y_held = true});
    assert(view.modal_title == "No Eligible Batch Updates");
    ui.press({.b_held = true});

    // Overwriting requires explicit user confirmation ("Replace App", Cancel focused by default).
    http.download = fork_b_v2;
    ui.press({.a_held = true});
    assert(view.modal == ModalKind::ConfirmAction && !view.modal_focus_confirm);
    assert(view.modal_confirm_label == "Replace App");
    ui.press({.right_held = true});
    ui.press({.a_held = true});
    ui.idle();
    assert(http.downloads.size() == 1);
    assert(parse_nro_file(sd.root / target).display_version == "2.5.0-forkb");
    assert(view.rows[0].catalog_status == Status::UpToDate);
}

void test_manual_updates() {
    Scratch sd;
    constexpr auto target = "switch/starship.nro";
    constexpr auto companion = "switch/starship/loader.nro";
    const auto initial = nro("1.0");
    const auto update = nro("2.0");
    put(sd.root / target, initial);
    put(sd.root / companion, nro("1.0", "Loader"));
    Http http;
    const Package original{"starship", "team/starship", 78, sha256_hex(initial), initial.size(), "1.0"};
    put(sd.config("catalog_v1.json"), catalog({original}));
    {
        AsyncWorker worker(http, sd.root);
        worker.start_load_inventory();
        auto loaded = await(worker, Kind::InventoryLoaded);
        assert(app(loaded, target).binding && app(loaded, target).binding->confirmed);
        worker.start_toggle_manual_update(index_of(loaded, target));
        auto changed = await(worker, Kind::SourceChanged);
        assert(changed.ok && app(changed, target).catalog_status == Status::ManualUpdate);
        assert(app(changed, target).binding->repo_slug == original.repo);
        assert(app(changed, companion).catalog_status != Status::ManualUpdate);
    }
    {
        AsyncWorker worker(http, sd.root);
        worker.start_load_inventory();
        auto event = await(worker, Kind::InventoryLoaded);
        assert(app(event, target).manual_update_by_user);
        const Package newer{"starship", "team/starship", 78, sha256_hex(update), update.size()};
        http.snapshot = catalog({newer});
        worker.start_check_all(true);
        event = await(worker, Kind::CheckFinished);
        assert(app(event, target).catalog_status == Status::ManualUpdate);
        assert(!can_install_app(app(event, target)));
        assert(select_batch_update_indices(event.apps).empty());
        worker.start_install_indices({index_of(event, target)});
        assert(await(worker, Kind::BatchFinished).failed == 1);
        assert(http.downloads.empty());
        worker.start_toggle_manual_update(index_of(event, target));
        event = await(worker, Kind::SourceChanged);
        assert(event.ok && app(event, target).catalog_status == Status::UpdateAvailable);
        assert(app(event, target).binding->repo_slug == original.repo);
        assert(can_install_app(app(event, target)));

        http.snapshot = catalog({});
        http.snapshot.insert(http.snapshot.size() - 1,
            R"(,"manual_updates":[{"repo_slug":"team/starship","github_repo_id":78,"reason":"Install both files together.","targets":["switch/starship/loader.nro"]}])");
        worker.start_check_all(true);
        event = await(worker, Kind::CheckFinished);
        assert(app(event, target).manual_update_by_catalog);
        assert(app(event, companion).manual_update_by_catalog);
        assert(app(event, companion).local.entry.repo == original.repo);
        assert(!can_install_app(app(event, target)) && !can_install_app(app(event, companion)));
        worker.start_toggle_manual_update(index_of(event, companion));
        assert(!await(worker, Kind::SourceChanged).ok);
        worker.start_add_app("https://github.com/Team/Starship/releases/tag/v2.0");
        event = await(worker, Kind::SourceChanged);
        assert(!event.ok && event.text == "Install both files together.");
        assert(http.downloads.empty());
        assert(parse_nro_file(sd.root / target).display_version == "1.0");
    }
}

Bytes nro_platform(std::string_view version, std::uint32_t platform_code,
                   std::string_view title = "wiliwili", std::string_view author = "xfangfang") {
    Bytes bytes = nro(version, title, author);
    for (unsigned i = 0; i < 4; ++i) {
        bytes[0xa0 + i] = static_cast<std::uint8_t>(platform_code >> (i * 8));
    }
    return bytes;
}

void test_case_variant_rekey_during_rebuild() {
    Scratch sd;
    constexpr auto old_rel = "switch/ReKey/ReKey.nro";
    constexpr auto new_rel = "switch/rekey/rekey.nro";
    const auto contents = nro("1.0", "ReKey", "Dev");
    const auto digest = sha256_hex(contents);
    put(sd.root / new_rel, contents);
    Package pkg{"rekey", "team/rekey", 55, digest, contents.size(), "1.0"};
    const auto catalog_json = catalog({pkg});
    put(sd.config("catalog_v1.json"), catalog_json);
    Http http;
    http.snapshot = catalog_json;

    SourceBindingStore bindings;
    SourceBinding binding;
    binding.canonical_target_rel = old_rel;
    binding.source_kind = SourceKind::CatalogPackage;
    binding.package_id = pkg.id;
    binding.github_repo_id = pkg.repo_id;
    binding.repo_slug = pkg.repo;
    binding.confirmed = true;
    bindings.entries.emplace(old_rel, binding);
    bindings.manual_update_targets.insert(old_rel);
    std::string error;
    assert(bindings.save(sd.config("bindings.json"), error));

    CustomRepoStore custom;
    CustomRepoEntry entry;
    entry.id = old_rel;
    entry.name = "ReKey";
    entry.repo = "team/rekey-custom";
    entry.asset = "ReKey.nro";
    entry.type = PackageType::Nro;
    entry.target = old_rel;
    entry.canonical_target_rel = old_rel;
    custom.entries.emplace(std::make_pair(std::string(old_rel), entry.repo), entry);
    assert(custom.save(sd.config("custom_repos.json"), error));

    AsyncWorker worker(http, sd.root);
    worker.start_load_inventory();
    const auto loaded = await(worker, Kind::InventoryLoaded);
    assert(loaded.apps.size() == 1);
    const auto& row = loaded.apps[0];
    assert(row.binding && row.binding->canonical_target_rel == new_rel);
    assert(row.binding->confirmed_local_sha256 == digest);
    assert(row.manual_update_by_user);
    assert(row.has_custom_source);

    SourceBindingStore persisted_bindings;
    assert(persisted_bindings.load(sd.config("bindings.json"), error));
    assert(!persisted_bindings.entries.contains(old_rel));
    assert(persisted_bindings.entries.contains(new_rel));
    assert(persisted_bindings.entries.at(new_rel).confirmed_local_sha256 == digest);
    assert(!persisted_bindings.manual_update_targets.contains(old_rel));
    assert(persisted_bindings.manual_update_targets.contains(new_rel));

    CustomRepoStore persisted_custom;
    assert(persisted_custom.load(sd.config("custom_repos.json"), error));
    assert(persisted_custom.entries.size() == 1);
    assert(persisted_custom.entries.begin()->first.first == new_rel);
    assert(persisted_custom.entries.begin()->second.canonical_target_rel == new_rel);
}

void test_case_equivalent_kai_app_identity() {
    Scratch sd;
    constexpr auto old_rel = "switch/KaiLocale/KaiLocale.nro";
    constexpr auto new_rel = "switch/kailocale/kailocale.nro";
    const auto v1 = nro("0.1.0", "KaiLocale", "thedavidweng");
    const auto v2 = nro("0.2.0", "KaiLocale", "thedavidweng");
    const auto v1_sha = sha256_hex(v1);
    const auto v2_sha = sha256_hex(v2);

    // Disk uses lowercase App ID layout while persisted metadata retains legacy PascalCase.
    put(sd.root / new_rel, v1);
    // Also place self NRO under both spellings (or legacy spelling) to prove self-exclusion across case.
    put(sd.root / "switch/KaiUpdater/KaiUpdater.nro", nro("0.1.0", "KaiUpdater", "thedavidweng"));

    SourceBindingStore bindings;
    SourceBinding b;
    b.canonical_target_rel = old_rel;
    b.source_kind = SourceKind::CustomRepo;
    b.repo_slug = "thedavidweng/kailocale";
    b.original_package_id = "kailocale";
    b.original_github_repo_id = 1471176328;
    b.original_repo_slug = "thedavidweng/KaiLocale";
    b.confirmed = true;
    b.confirmed_local_sha256 = v1_sha;
    bindings.entries.emplace(old_rel, b);
    bindings.manual_update_targets.insert(old_rel);
    std::string err;
    assert(bindings.save(sd.config("bindings.json"), err));

    CustomRepoStore custom;
    CustomRepoEntry ce;
    ce.id = old_rel;
    ce.name = "KaiLocale";
    ce.repo = "thedavidweng/kailocale";
    ce.asset = "KaiLocale.nro";
    ce.target = old_rel;
    ce.canonical_target_rel = old_rel;
    ce.prerelease = true;
    custom.entries.emplace(std::make_pair(std::string(old_rel), ce.repo), ce);
    assert(custom.save(sd.config("custom_repos.json"), err));

    InstallStateStore state;
    InstallationRecord rec;
    rec.canonical_target_rel = old_rel;
    rec.target_path = old_rel;
    rec.repo = "thedavidweng/kailocale";
    rec.nacp_version = "0.1.0";
    rec.installed_sha256 = v1_sha;
    rec.installed_paths = {old_rel};
    rec.installed_at = 100;
    state.upsert(rec);
    assert(state.save(sd.config("state.json"), err));

    // Repo case change alone must not look like a fork switch.
    SourceBinding case_only_repo;
    case_only_repo.package_id = "kailocale";
    case_only_repo.github_repo_id = 1471176328;
    case_only_repo.repo_slug = "thedavidweng/KaiLocale";
    case_only_repo.original_package_id = "kailocale";
    case_only_repo.original_github_repo_id = 1471176328;
    case_only_repo.original_repo_slug = "thedavidweng/kailocale";
    assert(!case_only_repo.can_restore_upstream());

    Http http;
    http.download = v2;
    const std::string cat_json =
        R"({"schema_version":1,"generated_at":"2099-12-02T00:00:00Z","packages":[)"
        R"({"package_id":"kailocale","github_repo_id":1471176328,"repo_slug":"thedavidweng/KaiLocale",)"
        R"("canonical_repo_url":"https://github.com/thedavidweng/KaiLocale","title":"KaiLocale","author":"thedavidweng",)"
        R"("normalized_title":"kailocale","normalized_author":"thedavidweng","nacp_version":"0.2.0","nacp_lang_slot":0,)"
        R"("release_id":22,"release_tag":"v0.2.0","release_title":"v0.2.0","published_at":"2099-12-01T00:00:00Z",)"
        R"("channel":"stable","install_type":"nro","platform":"switch2","oun0_version":1,"abi_revision":0,)"
        R"("default_target_rel":"switch/kailocale/kailocale.nro","identity_aliases":[],)"
        R"("asset":{"id":9,"name":"KaiLocale.nro","download_url":"https://github.com/thedavidweng/KaiLocale/releases/download/v0.2.0/KaiLocale.nro",)"
        R"("size":)" + std::to_string(v2.size()) + R"(,"sha256":")" + v2_sha +
        R"(","updated_at":"2099-12-01T00:00:00Z","upstream_digest_verified":true},"last_verified_at":"2099-12-02T00:00:00Z"}],)"
        R"("kaihen":{"repo_slug":"ouncebrew/kaihen","github_repo_id":1,"canonical_repo_url":"https://github.com/ouncebrew/kaihen","releases":[]}})";
    put(sd.config("catalog_v1.json"), cat_json);
    http.snapshot = cat_json;

    {
        AsyncWorker worker(http, sd.root, nullptr, "switch/kaiupdater/kaiupdater.nro");
        worker.start_load_inventory();
        auto loaded = await(worker, Kind::InventoryLoaded);
        // Exactly one logical entry (KaiUpdater skipped, no duplicate KaiLocale row).
        assert(loaded.apps.size() == 1);
        const auto& row = loaded.apps[0];
        assert(equal_ignore_ascii_case(row.local.entry.canonical_target_rel, new_rel));
        assert(row.local.state_valid && row.local.record && row.local.record->installed_sha256 == v1_sha);
        assert(row.binding && row.binding->confirmed && row.binding->source_kind == SourceKind::CustomRepo);
        assert(row.manual_update_by_user);
        assert(row.has_custom_source);

        // Add App must refuse installing a duplicate second NRO at a case-equivalent destination.
        worker.start_add_app("https://github.com/thedavidweng/KaiLocale");
        auto added = await(worker, Kind::SourceChanged);
        assert(!added.ok);
        assert(http.downloads.empty());

        // Resume managed updates -> custom channel (prerelease=true) still preserved!
        worker.start_toggle_manual_update(0);
        auto resumed = await(worker, Kind::SourceChanged);
        assert(resumed.ok && resumed.apps.size() == 1 && !resumed.apps[0].manual_update_by_user);
        assert(resumed.apps[0].local.entry.prerelease);
    }

    // On case-sensitive filesystems (e.g. Linux ext4), distinct physical case-variant files must NOT be conflated.
    {
        Scratch cs;
        put(cs.root / "probe_Case", "A");
        put(cs.root / "probe_case", "B");
        std::ifstream f_upper(cs.root / "probe_Case");
        std::string upper_content;
        f_upper >> upper_content;
        const bool is_case_sensitive = (upper_content == "A");
        if (is_case_sensitive) {
            const auto app_a = nro("1.0", "AppUpper", "AuthorA");
            const auto app_b = nro("2.0", "AppLower", "AuthorB");
            put(cs.root / "switch/CaseApp/CaseApp.nro", app_a);
            put(cs.root / "switch/caseapp/caseapp.nro", app_b);
            assert(count_physical_case_matches(cs.root, "switch/CaseApp/CaseApp.nro") == 2);

            SourceBindingStore cs_bindings;
            SourceBinding b_upper;
            b_upper.canonical_target_rel = "switch/CaseApp/CaseApp.nro";
            b_upper.source_kind = SourceKind::CustomRepo;
            b_upper.repo_slug = "owner/upper";
            b_upper.confirmed = true;
            b_upper.confirmed_local_sha256 = sha256_hex(app_a);
            cs_bindings.entries.emplace(b_upper.canonical_target_rel, b_upper);
            assert(cs_bindings.save(cs.config("bindings.json"), err));

            InstallStateStore cs_state;
            InstallationRecord r_upper;
            r_upper.canonical_target_rel = "switch/CaseApp/CaseApp.nro";
            r_upper.target_path = r_upper.canonical_target_rel;
            r_upper.repo = "owner/upper";
            r_upper.installed_sha256 = sha256_hex(app_a);
            cs_state.upsert(r_upper);
            assert(cs_state.save(cs.config("state.json"), err));

            AsyncWorker worker(http, cs.root);
            worker.start_load_inventory();
            auto loaded = await(worker, Kind::InventoryLoaded);
            assert(loaded.apps.size() == 2);
            const auto& upper_row = app(loaded, "switch/CaseApp/CaseApp.nro");
            const auto& lower_row = app(loaded, "switch/caseapp/caseapp.nro");
            assert(upper_row.binding && upper_row.binding->repo_slug == "owner/upper" && upper_row.local.state_valid);
            assert(!lower_row.binding && !lower_row.local.state_valid);
        }
    }
}

void test_wiliwili_real_path_change_and_platform_guard() {
    Scratch sd;
    constexpr auto legacy_nested = "switch/wiliwili-ns2/wiliwili-NS2.nro";
    constexpr auto legacy_flat = "switch/wiliwili-NS2.nro";
    constexpr auto canonical_new = "switch/wiliwili/wiliwili.nro";

    const auto ns2_old = nro_platform("1.6.3", 2, "wiliwili", "xfangfang");
    const auto ns2_new = nro_platform("1.7.0", 2, "wiliwili", "xfangfang");
    const auto ns1_bin = nro_platform("1.6.3", 1, "wiliwili", "xfangfang");
    const auto ns1_sha = sha256_hex(ns1_bin);

    put(sd.root / legacy_nested, ns2_old);
    put(sd.root / legacy_flat, ns2_old);
    put(sd.root / canonical_new, ns1_bin);

    SourceBindingStore bindings;
    for (const char* path : {legacy_nested, legacy_flat}) {
        SourceBinding b;
        b.canonical_target_rel = path;
        b.source_kind = SourceKind::CatalogPackage;
        b.package_id = "wiliwili-plus";
        b.github_repo_id = 1469714884;
        b.repo_slug = "thedavidweng/wiliwili-plus";
        b.confirmed = true;
        b.confirmed_local_sha256 = sha256_hex(ns2_old);
        bindings.entries.emplace(path, b);
    }
    std::string err;
    assert(bindings.save(sd.config("bindings.json"), err));

    const std::string cat_json =
        R"({"schema_version":1,"generated_at":"2099-12-02T00:00:00Z","packages":[)"
        R"({"package_id":"wiliwili-plus","github_repo_id":1469714884,"repo_slug":"thedavidweng/wiliwili-plus",)"
        R"("canonical_repo_url":"https://github.com/thedavidweng/wiliwili-plus","title":"wiliwili","author":"xfangfang",)"
        R"("normalized_title":"wiliwili","normalized_author":"xfangfang","nacp_version":"1.7.0","nacp_lang_slot":0,)"
        R"("release_id":30,"release_tag":"v1.7.0","release_title":"v1.7.0","published_at":"2099-12-01T00:00:00Z",)"
        R"("channel":"stable","install_type":"nro","platform":"switch2","oun0_version":1,"abi_revision":0,)"
        R"("default_target_rel":"switch/wiliwili/wiliwili.nro","identity_aliases":[],)"
        R"("asset":{"id":12,"name":"wiliwili.nro","download_url":"https://github.com/thedavidweng/wiliwili-plus/releases/download/v1.7.0/wiliwili.nro",)"
        R"("size":)" + std::to_string(ns2_new.size()) + R"(,"sha256":")" + sha256_hex(ns2_new) +
        R"(","updated_at":"2099-12-01T00:00:00Z","upstream_digest_verified":true},"last_verified_at":"2099-12-02T00:00:00Z"}],)"
        R"("kaihen":{"repo_slug":"ouncebrew/kaihen","github_repo_id":1,"canonical_repo_url":"https://github.com/ouncebrew/kaihen","releases":[]}})";
    put(sd.config("catalog_v1.json"), cat_json);

    Http http;
    http.snapshot = cat_json;
    http.download = ns2_new;
    AsyncWorker worker(http, sd.root);
    worker.start_load_inventory();
    auto loaded = await(worker, Kind::InventoryLoaded);
    assert(loaded.apps.size() == 3);

    // Legacy Switch 2 targets preserve bindings and see the update cleanly without duplicating.
    const auto& nested_row = app(loaded, legacy_nested);
    const auto& flat_row = app(loaded, legacy_flat);
    assert(nested_row.binding && nested_row.binding->package_id == "wiliwili-plus");
    assert(flat_row.binding && flat_row.binding->package_id == "wiliwili-plus");

    // NS1 binary at canonical new path is NEVER mistaken for native Switch 2 or overwritten.
    const auto& ns1_row = app(loaded, canonical_new);
    assert(ns1_row.catalog_status == Status::UnsupportedPackageOrAsset);
    assert(ns1_row.status_detail.find("Switch 2") != std::string::npos);
    assert(!can_install_app(ns1_row));

    worker.start_check_all(true);
    auto checked = await(worker, Kind::CheckFinished);
    assert(app(checked, legacy_nested).catalog_status == Status::UpdateAvailable);
    assert(app(checked, legacy_flat).catalog_status == Status::UpdateAvailable);
    assert(app(checked, canonical_new).catalog_status == Status::UnsupportedPackageOrAsset);

    // Update legacy nested install in place; verify NS1 binary remains untouched!
    worker.start_install_indices({index_of(checked, legacy_nested)});
    auto done = await(worker, Kind::BatchFinished);
    assert(done.succeeded == 1 && done.failed == 0);
    assert(parse_nro_file(sd.root / legacy_nested).display_version == "1.7.0");
    std::string actual_ns1;
    assert(sha256_file(sd.root / canonical_new, actual_ns1, err) && actual_ns1 == ns1_sha);
}

int main() {
    test_discovery_and_hash_cache();
    test_manual_updates();
    test_case_variant_rekey_during_rebuild();
    test_case_equivalent_kai_app_identity();
    test_wiliwili_real_path_change_and_platform_guard();
    test_legacy_migration();
    test_catalog_identity_and_switching();
    test_single_heuristic_survives_restart();
    test_exact_matches_and_freshness();
    test_keyboard_add_app();
    test_diagnostics_modal_uses_worker_sd_reports();
    test_custom_source_management_with_local_hash_only();
    test_catalog_release_notes_revalidate_on_reopen();
    test_competing_forks_identical_nacp_external_replacement();
    test_icon_cache_hit_and_invalidation();
    test_clean_rebuild_skips_hash_and_binding_writes();
}
