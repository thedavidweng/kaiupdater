#include "kaiupdater/github_client.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>

#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/json_helpers.hpp"
#include "kaiupdater/sha256.hpp"
#include "yyjson.h"

namespace kaiupdater {

namespace {

constexpr std::size_t kMaxApiBodyBytes = 2u * 1024u * 1024u;
constexpr std::size_t kMaxNotesBytes = 32u * 1024u;
constexpr std::size_t kMaxAssetDownloadBytes = 256u * 1024u * 1024u;
constexpr std::uint64_t kDefaultSecondaryCooldownSec = 60;
constexpr const char* kUserAgent = "KaiUpdater/0.1.0";

constexpr std::pair<const char*, std::string ReleaseMetadata::*> release_strings[] = {
    {"tag_name", &ReleaseMetadata::tag_name}, {"name", &ReleaseMetadata::name},
    {"body", &ReleaseMetadata::body}, {"published_at", &ReleaseMetadata::published_at},
};
constexpr std::pair<const char*, bool ReleaseMetadata::*> release_flags[] = {
    {"prerelease", &ReleaseMetadata::prerelease}, {"draft", &ReleaseMetadata::draft},
};
constexpr std::pair<const char*, std::string ReleaseAsset::*> asset_strings[] = {
    {"name", &ReleaseAsset::name}, {"browser_download_url", &ReleaseAsset::download_url},
    {"content_type", &ReleaseAsset::content_type},
};

template <typename T, typename Member, std::size_t N>
void write_strings(yyjson_mut_doc* doc, yyjson_mut_val* obj, const T& value,
                   const std::pair<const char*, Member T::*> (&fields)[N]) {
    for (auto [key, field] : fields) yyjson_mut_obj_add_strcpy(doc, obj, key, (value.*field).c_str());
}

HttpRequest make_api_request(const std::string& url, const AppConfig& config,
                             std::uint64_t timeout_sec, std::size_t max_bytes, const char* accept) {
    HttpRequest req;
    req.url = url;
    if (GitHubClient::is_trusted_api_url(url) && !config.github_token.empty()) { req.bearer_token = config.github_token; }
    req.timeout_sec = timeout_sec;
    req.max_bytes = max_bytes;
    req.headers = {{"User-Agent", kUserAgent}, {"Accept", accept}};
    return req;
}

/// `cache.json` is reconstructable. Heal crashed replaces so the strict
/// writer, which refuses to clobber `.prev` / lone `.tmp`, cannot wedge it.
/// Installation records in `state.json` do not use this path.
void heal_reconstructable_metadata(const std::filesystem::path& path) {
    (void)reconcile_metadata_file(path);
    std::error_code ec;
    std::filesystem::path prev = path;
    prev += ".prev";
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    std::filesystem::remove(prev, ec);
    std::filesystem::remove(tmp, ec);
}

template <typename Int>
bool parse_int(std::string_view s, Int& out) {
    if (s.empty()) return false;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), out);
    return res.ec == std::errc{} && res.ptr == s.data() + s.size();
}

bool parse_release_obj(yyjson_val* obj, ReleaseMetadata& out, std::string& out_error) {
    if (!obj || !yyjson_is_obj(obj)) { out_error = "Release JSON entry is not an object"; return false; }
    out = ReleaseMetadata{};
    out.id = get_u64(obj, "id");
    for (auto [key, field] : release_strings) out.*field = get_str(obj, key);
    out.body = get_str(obj, "body", kMaxNotesBytes);
    for (auto [key, field] : release_flags) out.*field = get_bool(obj, key);
    if (out.tag_name.empty()) { out_error = "Release JSON missing tag_name"; return false; }

    yyjson_val* assets = yyjson_obj_get(obj, "assets");
    if (assets && yyjson_is_arr(assets)) {
        std::size_t idx = 0, max = 0;
        yyjson_val* a = nullptr;
        yyjson_arr_foreach(assets, idx, max, a) {
            if (!yyjson_is_obj(a)) continue;
            ReleaseAsset asset;
            asset.id = get_u64(a, "id");
            asset.name = get_str(a, "name");
            asset.download_url = get_str(a, "browser_download_url");
            asset.size = get_u64(a, "size");
            asset.content_type = get_str(a, "content_type");
            if (const auto d = parse_github_sha256_digest(get_str(a, "digest")); d.has_value()) { asset.sha256_digest = *d; }
            if (!asset.name.empty() && !asset.download_url.empty()) { out.assets.push_back(std::move(asset)); }
        }
    }
    return true;
}

bool parse_release_payload(std::string_view json,
                           const RepositoryEntry& entry,
                           ReleaseMetadata& out,
                           std::string& out_error) {
    const YyjsonDoc doc = read_json_document(json, out_error, "GitHub JSON");
    if (!doc) return false;

    yyjson_val* root = doc.root();
    bool ok = false;
    if (!entry.prerelease || !entry.pinned_tag.empty()) {
        ok = parse_release_obj(root, out, out_error);
        if (ok && (out.draft || (entry.pinned_tag.empty() && out.prerelease))) {
            ok = false;
            out_error = "Release endpoint returned a draft or a prerelease on the stable channel";
        }
    } else if (yyjson_is_arr(root)) {
        std::size_t idx = 0, max = 0;
        yyjson_val* item = nullptr;
        bool found = false;
        yyjson_arr_foreach(root, idx, max, item) {
            ReleaseMetadata candidate;
            std::string item_err;
            if (parse_release_obj(item, candidate, item_err) && !candidate.draft) { out = std::move(candidate); found = true; break; }
        }
        if (found) {
            ok = true;
        } else {
            out_error = "No published non-draft releases found";
        }
    } else {
        out_error = "Expected array from /releases endpoint";
    }

    return ok;
}

RateLimitInfo parse_rate_limit(const HttpResponse& resp,
                               const RateLimitInfo& prev,
                               std::uint64_t now_epoch) {
    RateLimitInfo info = prev;
    std::int64_t val_i = 0;
    std::uint64_t val_u = 0;
    if (parse_int(resp.header_value("x-ratelimit-limit"), val_i)) { info.limit = val_i; }
    if (parse_int(resp.header_value("x-ratelimit-remaining"), val_i)) { info.remaining = val_i; }
    if (parse_int(resp.header_value("x-ratelimit-reset"), val_u)) { info.reset_epoch = val_u; }
    if (parse_int(resp.header_value("retry-after"), val_u)) {
        info.retry_after_sec = val_u;
        if (now_epoch > 0) { info.cooldown_until_epoch = std::max(info.cooldown_until_epoch, now_epoch + val_u); }
    } else {
        info.retry_after_sec = 0;
    }
    if (resp.status_code == 429 || (resp.status_code == 403 && info.remaining == 0)) {
        if (info.remaining == 0 && info.reset_epoch > now_epoch) {
            info.cooldown_until_epoch = std::max(info.cooldown_until_epoch, info.reset_epoch);
        } else if (now_epoch > 0 && info.cooldown_until_epoch <= now_epoch) {
            info.cooldown_until_epoch = now_epoch + kDefaultSecondaryCooldownSec;
        }
    }
    return info;
}

} // namespace

std::string HttpResponse::header_value(std::string_view key) const {
    for (const auto& h : headers) {
        if (ascii_iequals(h.name, key)) { return h.value; }
    }
    return {};
}

bool ReleaseCacheStore::load(const std::filesystem::path& path, std::string& out_error) {
    entries_.clear();
    rate_limit_ = RateLimitInfo{};
    heal_reconstructable_metadata(path);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) { out_error.clear(); return true; }
    std::string text;
    if (!read_file_bounded(path, 8u * 1024u * 1024u, text, out_error)) { return false; }

    YyjsonDoc doc = read_json_document(text, out_error, "cache.json");
    if (!doc) { out_error = "Invalid cache.json"; return false; }
    yyjson_val* root = doc.root();
    if (yyjson_val* rl = yyjson_is_obj(root) ? yyjson_obj_get(root, "rate_limit") : nullptr;
        rl && yyjson_is_obj(rl)) {
        if (yyjson_val* v = yyjson_obj_get(rl, "limit"); v && yyjson_is_int(v)) { rate_limit_.limit = yyjson_get_sint(v); }
        if (yyjson_val* v = yyjson_obj_get(rl, "remaining"); v && yyjson_is_int(v)) { rate_limit_.remaining = yyjson_get_sint(v); }
        rate_limit_.reset_epoch = get_u64(rl, "reset_epoch");
        rate_limit_.cooldown_until_epoch = get_u64(rl, "cooldown_until_epoch");
    }

    yyjson_val* entries = yyjson_is_obj(root) ? yyjson_obj_get(root, "entries") : nullptr;
    if (entries && yyjson_is_obj(entries)) {
        yyjson_val* k = nullptr;
        yyjson_obj_iter iter = yyjson_obj_iter_with(entries);
        while ((k = yyjson_obj_iter_next(&iter))) {
            yyjson_val* v = yyjson_obj_iter_get_val(k);
            if (!yyjson_is_obj(v)) continue;
            CachedReleaseEntry ce;
            ce.cache_key = yyjson_get_str(k);
            ce.etag = get_str(v, "etag");
            ce.last_modified = get_str(v, "last_modified");
            ce.checked_at = get_u64(v, "checked_at");
            yyjson_val* rel_val = yyjson_obj_get(v, "release");
            std::string rel_err;
            if (rel_val && parse_release_obj(rel_val, ce.release, rel_err)) { entries_.insert_or_assign(ce.cache_key, std::move(ce)); }
        }
    }

    out_error.clear();
    return true;
}

bool ReleaseCacheStore::save(const std::filesystem::path& path, std::string& out_error) const {
    heal_reconstructable_metadata(path);
    YyjsonMutDoc doc = YyjsonMutDoc::create();
    if (!doc) { out_error = "OOM serializing cache.json"; return false; }
    auto* raw = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(raw);
    yyjson_mut_doc_set_root(raw, root);
    yyjson_mut_obj_add_int(raw, root, "schema_version", 1);

    yyjson_mut_val* rl = yyjson_mut_obj_add_obj(raw, root, "rate_limit");
    yyjson_mut_obj_add_sint(raw, rl, "limit", rate_limit_.limit);
    yyjson_mut_obj_add_sint(raw, rl, "remaining", rate_limit_.remaining);
    yyjson_mut_obj_add_uint(raw, rl, "reset_epoch", rate_limit_.reset_epoch);
    yyjson_mut_obj_add_uint(raw, rl, "cooldown_until_epoch", rate_limit_.cooldown_until_epoch);

    yyjson_mut_val* entries = yyjson_mut_obj_add_obj(raw, root, "entries");
    for (const auto& [key, ce] : entries_) {
        yyjson_mut_val* obj = yyjson_mut_obj(raw);
        yyjson_mut_obj_add(entries, yyjson_mut_strcpy(raw, key.c_str()), obj);
        yyjson_mut_obj_add_strcpy(raw, obj, "etag", ce.etag.c_str());
        yyjson_mut_obj_add_strcpy(raw, obj, "last_modified", ce.last_modified.c_str());
        yyjson_mut_obj_add_uint(raw, obj, "checked_at", ce.checked_at);

        yyjson_mut_val* rel = yyjson_mut_obj_add_obj(raw, obj, "release");
        yyjson_mut_obj_add_uint(raw, rel, "id", ce.release.id);
        write_strings(raw, rel, ce.release, release_strings);
        for (auto [key, field] : release_flags) yyjson_mut_obj_add_bool(raw, rel, key, ce.release.*field);

        yyjson_mut_val* arr = yyjson_mut_obj_add_arr(raw, rel, "assets");
        for (const auto& a : ce.release.assets) {
            yyjson_mut_val* ao = yyjson_mut_arr_add_obj(raw, arr);
            yyjson_mut_obj_add_uint(raw, ao, "id", a.id);
            write_strings(raw, ao, a, asset_strings);
            yyjson_mut_obj_add_uint(raw, ao, "size", a.size);
            if (!a.sha256_digest.empty()) { const std::string d = "sha256:" + a.sha256_digest; yyjson_mut_obj_add_strcpy(raw, ao, "digest", d.c_str()); }
        }
    }
    return write_json_doc_atomic(path, raw, out_error);
}

std::optional<CachedReleaseEntry> ReleaseCacheStore::find(const std::string& cache_key) const {
    const auto it = entries_.find(cache_key);
    if (it == entries_.end()) return std::nullopt;
    return it->second;
}

void ReleaseCacheStore::upsert(CachedReleaseEntry entry) {
    const std::string key = entry.cache_key;
    entries_.insert_or_assign(key, std::move(entry));
}

GitHubClient::GitHubClient(HttpClient& http) : http_(http) {}

std::string GitHubClient::make_cache_key(const RepositoryEntry& entry) {
    if (!entry.pinned_tag.empty()) return entry.repo + "|tag|" + entry.pinned_tag;
    return entry.repo + (entry.prerelease ? "|prerelease" : "|latest");
}

std::string GitHubClient::make_release_url(const RepositoryEntry& entry) {
    if (!entry.pinned_tag.empty()) {
        std::string encoded;
        constexpr std::string_view hex = "0123456789ABCDEF";
        for (const unsigned char ch : entry.pinned_tag) {
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.') {
                encoded += static_cast<char>(ch);
            } else {
                encoded += '%';
                encoded += hex[ch >> 4];
                encoded += hex[ch & 15];
            }
        }
        return "https://api.github.com/repos/" + entry.repo + "/releases/tags/" + encoded;
    }
    if (entry.prerelease) { return "https://api.github.com/repos/" + entry.repo + "/releases?per_page=10"; }
    return "https://api.github.com/repos/" + entry.repo + "/releases/latest";
}

bool GitHubClient::is_trusted_api_url(std::string_view url) {
    constexpr std::string_view kApiPrefix = "https://api.github.com/";
    return url.size() > kApiPrefix.size() &&
           ascii_iequals(url.substr(0, kApiPrefix.size()), kApiPrefix);
}

ReleaseFetchResult GitHubClient::fetch_release(const RepositoryEntry& entry,
                                               const AppConfig& config,
                                               ReleaseCacheStore& cache,
                                               std::uint64_t now_epoch,
                                               bool force_refresh,
                                               const std::atomic<bool>* cancel_flag) {
    ReleaseFetchResult result;
    const std::string cache_key = make_cache_key(entry);
    const auto cached = cache.find(cache_key);
    const RateLimitInfo current_rl = cache.rate_limit();

    const bool in_cooldown = now_epoch > 0 && current_rl.cooldown_until_epoch > now_epoch;
    const bool exhausted = current_rl.remaining == 0 && now_epoch > 0 && now_epoch < current_rl.reset_epoch;
    if (in_cooldown || (!force_refresh && exhausted)) {
        result.status = ReleaseFetchStatus::RateLimited;
        result.rate_limit = current_rl;
        if (cached.has_value()) { result.release = cached->release; result.from_cache = true; result.freshness = ReleaseFreshness::StaleOnRateLimit; }
        const std::uint64_t wait_until = std::max(current_rl.cooldown_until_epoch, current_rl.reset_epoch);
        const std::uint64_t wait_sec = wait_until > now_epoch ? (wait_until - now_epoch) : 0;
        result.error = "GitHub API cooldown active (" + std::to_string(wait_sec) + "s remaining)";
        return result;
    }

    HttpRequest req = make_api_request(make_release_url(entry), config, config.request_timeout_sec,
                                       kMaxApiBodyBytes, "application/vnd.github+json");
    req.headers.push_back({"X-GitHub-Api-Version", "2022-11-28"});

    if (cached.has_value() && !force_refresh) {
        if (!cached->etag.empty()) {
            req.headers.push_back({"If-None-Match", cached->etag});
        }
        if (!cached->last_modified.empty()) {
            req.headers.push_back({"If-Modified-Since", cached->last_modified});
        }
    }

    const HttpResponse resp = http_.get(req, cancel_flag);
    if (resp.cancelled) { result.status = ReleaseFetchStatus::Cancelled; result.error = "Request cancelled"; return result; }

    const RateLimitInfo updated_rl = parse_rate_limit(resp, current_rl, now_epoch);
    cache.set_rate_limit(updated_rl);
    result.rate_limit = updated_rl;

    if (resp.status_code == 0) { result.status = ReleaseFetchStatus::Error; result.error = resp.error.empty() ? "Network failure" : resp.error; return result; }

    if (resp.status_code == 304) {
        if (cached.has_value()) {
            CachedReleaseEntry updated = *cached;
            updated.checked_at = now_epoch;
            if (const std::string et = resp.header_value("etag"); !et.empty()) { updated.etag = et; }
            if (const std::string lm = resp.header_value("last-modified"); !lm.empty()) { updated.last_modified = lm; }
            cache.upsert(updated);
            result.status = ReleaseFetchStatus::NotModifiedFromCache;
            result.freshness = ReleaseFreshness::ValidatedNotModified;
            result.from_cache = true;
            result.release = updated.release;
            return result;
        }
        result.status = ReleaseFetchStatus::Error;
        result.error = "Received HTTP 304 without cached release";
        return result;
    }

    if (resp.status_code == 429 ||
        (resp.status_code == 403 &&
         (updated_rl.remaining == 0 || updated_rl.retry_after_sec > 0 ||
          resp.body.find("rate limit") != std::string::npos ||
          resp.body.find("secondary rate") != std::string::npos))) {
        result.status = ReleaseFetchStatus::RateLimited;
        if (cached.has_value()) { result.release = cached->release; result.from_cache = true; result.freshness = ReleaseFreshness::StaleOnRateLimit; }
        result.error = "GitHub API rate limit / cooldown (HTTP " + std::to_string(resp.status_code) + ")";
        return result;
    }

    if (resp.status_code < 200 || resp.status_code >= 300) {
        result.status = ReleaseFetchStatus::Error;
        result.error = "GitHub API returned HTTP " + std::to_string(resp.status_code);
        return result;
    }

    ReleaseMetadata parsed;
    std::string parse_err;
    if (!parse_release_payload(resp.body, entry, parsed, parse_err)) { result.status = ReleaseFetchStatus::Error; result.error = parse_err; return result; }

    if (!entry.pinned_tag.empty() && parsed.tag_name != entry.pinned_tag) {
        result.status = ReleaseFetchStatus::Error;
        result.error = "GitHub returned a different release tag";
        return result;
    }

    CachedReleaseEntry ce;
    ce.cache_key = cache_key;
    ce.etag = resp.header_value("etag");
    ce.last_modified = resp.header_value("last-modified");
    ce.checked_at = now_epoch;
    ce.release = parsed;
    cache.upsert(std::move(ce));

    result.status = ReleaseFetchStatus::Ok;
    result.freshness = ReleaseFreshness::Fresh;
    result.from_cache = false;
    result.release = std::move(parsed);
    return result;
}

bool GitHubClient::download_text(const std::string& url,
                                 const AppConfig& config,
                                 std::size_t max_bytes,
                                 const std::atomic<bool>* cancel_flag,
                                 std::string& out_text,
                                 std::string& out_error) {
    HttpRequest req = make_api_request(url, config, config.request_timeout_sec, max_bytes,
                                       "text/plain, application/octet-stream");

    const HttpResponse resp = http_.get(req, cancel_flag);
    if (resp.cancelled) { out_error = "Download cancelled"; return false; }
    if (resp.status_code < 200 || resp.status_code >= 300) {
        out_error = resp.error.empty()
            ? ("HTTP " + std::to_string(resp.status_code) + " fetching checksum manifest")
            : resp.error;
        return false;
    }
    out_text = resp.body;
    out_error.clear();
    return true;
}

bool GitHubClient::download_asset(const std::string& url,
                                  const AppConfig& config,
                                  const std::filesystem::path& dest_part_path,
                                  std::uint64_t expected_size,
                                  DownloadProgressFn progress_cb,
                                  const std::atomic<bool>* cancel_flag,
                                  std::string& out_error) {
    HttpRequest req = make_api_request(url, config, config.download_timeout_sec,
                                       kMaxAssetDownloadBytes, "application/octet-stream");

    HttpResponse resp;
    const bool ok = http_.download_to_file(req, dest_part_path, std::move(progress_cb), cancel_flag, resp);
    if (!ok || resp.cancelled) {
        out_error = resp.cancelled
            ? "Download cancelled"
            : (resp.error.empty() ? "Asset download failed" : resp.error);
        return false;
    }
    if (resp.status_code < 200 || resp.status_code >= 300) { out_error = "HTTP " + std::to_string(resp.status_code) + " downloading asset"; return false; }
    if (expected_size > 0) {
        std::error_code ec;
        const std::uint64_t actual = std::filesystem::file_size(dest_part_path, ec);
        if (ec || actual != expected_size) {
            out_error = "Downloaded size mismatch (expected " + std::to_string(expected_size) +
                        ", got " + std::to_string(actual) + ")";
            return false;
        }
    }
    out_error.clear();
    return true;
}

} // namespace kaiupdater
