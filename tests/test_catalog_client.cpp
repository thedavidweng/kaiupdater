#include "kaiupdater/catalog_client.hpp"

#include <cassert>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>
#include <random>
#include <utility>

using namespace kaiupdater;

namespace {

constexpr std::string_view kTestUrl = "https://example.test/v1/catalog.json";
constexpr std::string_view kDate = "Thu, 03 Dec 2099 00:00:00 GMT";
constexpr std::uint64_t kDateEpoch = 4099939200;
constexpr std::string_view kOneHourOld = "2099-12-02T23:00:00Z";
constexpr std::string_view k71HoursOld = "2099-11-30T01:00:00Z";
constexpr std::string_view k73HoursOld = "2099-11-29T23:00:00Z";

class MockHttpClient final : public HttpClient {
public:
    std::deque<HttpResponse> responses;
    std::vector<HttpRequest> requests;

    HttpResponse get(const HttpRequest& request, const std::atomic<bool>*) override {
        assert(!responses.empty());
        requests.push_back(request);
        auto response = std::move(responses.front());
        responses.pop_front();
        return response;
    }

    bool download_to_file(const HttpRequest&, const std::filesystem::path&, DownloadProgressFn,
                          const std::atomic<bool>*, HttpResponse&) override {
        assert(false);
        return false;
    }
};

struct ScratchDirectory {
    std::filesystem::path path;

    explicit ScratchDirectory(const std::filesystem::path& build_dir)
        : path(build_dir / ("catalog-client-" + std::to_string(std::random_device{}()))) {
        assert(std::filesystem::create_directory(path));
    }

    ~ScratchDirectory() { std::filesystem::remove_all(path); }
};

void write_text(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream file(path, std::ios::binary);
    file << bytes;
    file.close();
    assert(file);
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void replace_once(std::string& text, std::string_view from, std::string_view to) {
    const auto index = text.find(from);
    assert(index != std::string::npos);
    text.replace(index, from.size(), to);
}

std::string package_json(std::string_view id, std::string_view verified_at) {
    std::string package = R"json({
        "package_id":"PACKAGE_ID",
        "github_repo_id":42,
        "repo_slug":"example/fixture",
        "canonical_repo_url":"https://github.com/Example/Fixture",
        "title":"Fixture", "author":"Author", "normalized_title":"fixture", "normalized_author":"author",
        "nacp_version":"1.2.3", "nacp_lang_slot":0,
        "release_id":100, "release_tag":"v1.2.3", "release_title":"",
        "published_at":"2026-11-12T18:00:00Z",
        "channel":"stable", "install_type":"nro", "platform":"switch2",
        "oun0_version":1, "abi_revision":0, "default_target_rel":"switch/fixture.nro",
        "identity_aliases":[{"normalized_title":"former name", "normalized_author":"author"}],
        "asset":{
            "id":101,"name":"fixture.nro","download_url":"https://github.com/example/fixture/releases/asset",
            "size":1024,"sha256":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "updated_at":"2026-11-12T17:59:59Z","upstream_digest_verified":true
        },
        "last_verified_at":"VERIFIED_AT"
    })json";
    replace_once(package, "PACKAGE_ID", id);
    replace_once(package, "VERIFIED_AT", verified_at);
    return package;
}

std::string catalog_json(std::string_view generated_at, std::string_view verified_a,
                         std::string_view verified_b = kOneHourOld) {
    std::string json = R"json({
        "schema_version":1,"generated_at":"GENERATED_AT","packages":[PACKAGES],
        "kaihen":{
            "repo_slug":"ouncebrew/kaihen", "github_repo_id":1,
            "canonical_repo_url":"https://github.com/ouncebrew/kaihen",
            "releases":[{
                "tag":"1","published_at":"2026-11-12T18:00:00Z","layout":"flat_legacy",
                "required_files":{
                    "game/main":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                    "hen/main":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                    "ro/main":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
                },
                "optional_files":{"hbmenu.nro":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"}
            }]
        }
    })json";
    replace_once(json, "GENERATED_AT", generated_at);
    replace_once(json, "PACKAGES", package_json("fixture-a", verified_a) + "," + package_json("fixture-b", verified_b));
    return json;
}

HttpResponse response(long code, std::string body = {}, std::string_view date = kDate,
                      std::string_view etag = {}) {
    HttpResponse result;
    result.status_code = code;
    result.body = std::move(body);
    if (!date.empty()) result.headers.push_back({"Date", std::string(date)});
    if (!etag.empty()) result.headers.push_back({"ETag", std::string(etag)});
    return result;
}

void assert_condition(const MockHttpClient& http, std::string_view etag) {
    const auto& headers = http.requests.back().headers;
    if (etag.empty()) {
        assert(headers.empty());
    } else {
        assert(headers.size() == 1);
        assert(headers.front().name == "If-None-Match" && headers.front().value == etag);
    }
}

void test_redirect_headers_and_dates() {
    HttpResponse resp;
    for (const auto* line : {"HTTP/1.1 302 Found\r\n", "Date: Sat, 28 Nov 2026 23:45:12 GMT\r\n",
                             "ETag: \"redirect\"\r\n", "X-Hop: redirect\r\n", "\r\n",
                             "http/2 200\r\n", "dAtE: Thu, 03 Dec 2099 00:00:00 GMT \t\r\n",
                             "etag:\t \"final\" \r\n", "\r\n"}) {
        append_http_response_header_line(resp.headers, line);
    }
    assert(resp.headers.size() == 2);
    assert(resp.header_value("Date") == kDate);
    assert(resp.header_value("ETag") == "\"final\"");
    assert(parse_http_date_epoch(resp.header_value("Date")) == kDateEpoch);

    append_http_response_header_line(resp.headers, "HTTP/2 304\r\n");
    append_http_response_header_line(resp.headers, "Date: Fri, 04 Dec 2099 00:00:00 GMT\r\n");
    assert(resp.headers.size() == 1 && resp.header_value("ETag").empty());
    assert(parse_http_date_epoch(resp.header_value("Date")) == kDateEpoch + 86400);

    std::uint64_t epoch = 0;
    assert(parse_rfc3339_utc_epoch("2000-02-29T00:00:00Z", epoch) && epoch == 951782400);
    assert(!parse_rfc3339_utc_epoch("2100-02-29T00:00:00Z", epoch));
    assert(!parse_rfc3339_utc_epoch("2026-12-03T00:00:00+00:00", epoch));
    assert(!parse_http_date_epoch("Mon, 29 Feb 2100 00:00:00 GMT"));
    assert(!parse_http_date_epoch("Fri, 03 Dec 2099 00:00:00 GMT"));
    assert(!parse_http_date_epoch("Thu, 03 Dec 2099 00:00:00 UTC"));
    assert(parse_http_date_epoch("Thu, 01 Jan 1970 00:00:00 GMT") == 0);
}

void test_snapshot_precedence(const std::filesystem::path& build_dir) {
    ScratchDirectory temp(build_dir);
    MockHttpClient http;
    const auto cache = temp.path / "catalog_v1.json";
    CatalogClient client(http, temp.path);
    assert(client.load_best_available_snapshot());
    assert(client.snapshot_source() == CatalogSnapshotSource::Embedded);
    assert(!embedded_catalog_json_bytes().empty());
    assert(!client.snapshot()->packages.empty());
    const auto baseline_epoch = client.snapshot()->generated_at_epoch;
    assert(!client.is_catalog_fresh_for_batch() && client.should_auto_refresh(0));
    assert(http.requests.empty() && std::filesystem::is_empty(temp.path));

    auto unsupported = catalog_json(kOneHourOld, kOneHourOld);
    replace_once(unsupported, "\"schema_version\":1", "\"schema_version\":2");
    const std::string candidates[] = {"{", unsupported,
                                      catalog_json("2000-01-01T00:00:00Z", "2000-01-01T00:00:00Z")};
    for (const auto& candidate : candidates) {
        write_text(cache, candidate);
        assert(client.load_best_available_snapshot());
        assert(client.snapshot_source() == CatalogSnapshotSource::Embedded);
        assert(client.snapshot()->generated_at_epoch == baseline_epoch);
    }
    write_text(cache, embedded_catalog_json_bytes());
    assert(client.load_best_available_snapshot());
    assert(client.snapshot_source() == CatalogSnapshotSource::Cached);
    assert(client.snapshot()->generated_at_epoch == baseline_epoch);

    std::filesystem::remove(cache);
    write_text(temp.path / "catalog_v1.json.prev", catalog_json(k71HoursOld, k71HoursOld));
    write_text(temp.path / "catalog_v1.json.tmp", "{");
    assert(client.load_best_available_snapshot());
    assert(client.snapshot_source() == CatalogSnapshotSource::Cached);
    assert(client.snapshot()->packages.front().package_id == "fixture-a");
    assert(std::filesystem::exists(cache) && !std::filesystem::exists(temp.path / "catalog_v1.json.tmp"));
    assert(http.requests.empty());

    const auto newest_bytes = catalog_json(kOneHourOld, kOneHourOld, k73HoursOld);
    http.responses.push_back(response(200, newest_bytes, kDate, "\"newest\""));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::Updated);
    assert(client.load_best_available_snapshot());
    assert(client.snapshot_source() == CatalogSnapshotSource::Online);
    assert(client.is_catalog_fresh_for_batch());
    assert(http.requests.size() == 1 && http.requests[0].url == kOfficialCatalogUrl);

    const auto newest_meta = read_text(temp.path / "catalog_meta.json");
    http.responses.push_back(response(200, catalog_json(k71HoursOld, k71HoursOld), kDate, "\"older\""));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::ValidationFailed);
    std::uint64_t newest = 0;
    assert(parse_rfc3339_utc_epoch(kOneHourOld, newest));
    assert(client.snapshot()->generated_at_epoch == newest);
    assert(client.is_catalog_fresh_for_batch());
    assert(client.is_package_fresh_for_batch(client.snapshot()->packages.front()));
    assert(!client.is_package_fresh_for_batch(client.snapshot()->packages.back()));
    assert(read_text(cache) == newest_bytes);
    assert(read_text(temp.path / "catalog_meta.json") == newest_meta);
}

void test_conditional_refresh(const std::filesystem::path& build_dir) {
    ScratchDirectory temp(build_dir);
    MockHttpClient http;
    std::uint64_t mono = 10;
    CatalogClient client(http, temp.path, kTestUrl, [&] { return mono; });
    const auto bytes = catalog_json(k71HoursOld, k71HoursOld, k71HoursOld);

    http.responses.push_back(response(304));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::HttpError);
    assert_condition(http, "");
    assert(!client.server_now_epoch() && std::filesystem::is_empty(temp.path));

    http.responses.push_back(response(200, bytes, kDate, "\"v1\""));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::Updated);
    assert_condition(http, "");
    assert(http.requests.back().url == kTestUrl && http.requests.back().max_bytes == 8u * 1024u * 1024u);
    assert(read_text(temp.path / "catalog_v1.json") == bytes);
    const auto generated = client.snapshot()->generated_at_epoch;
    assert(client.server_now_epoch() == kDateEpoch);
    assert(client.is_package_fresh_for_batch(client.snapshot()->packages.front()));

    CatalogClient restarted(http, temp.path, kTestUrl, [&] { return mono; });
    assert(restarted.load_best_available_snapshot());
    assert(restarted.snapshot_source() == CatalogSnapshotSource::Cached);
    assert(!restarted.server_now_epoch() && restarted.should_auto_refresh(mono));

    http.responses.push_back(response(304, {}, "Thu, 03 Dec 2099 00:10:00 GMT"));
    mono += 600;
    assert(restarted.refresh_catalog().status == CatalogRefreshStatus::NotModified);
    assert_condition(http, "\"v1\"");
    assert(restarted.server_now_epoch() == kDateEpoch + 600);
    assert(restarted.snapshot()->generated_at_epoch == generated);
    assert(read_text(temp.path / "catalog_v1.json") == bytes);
    const auto meta = read_text(temp.path / "catalog_meta.json");
    assert(meta.find("\"last_server_now_epoch\":4099939800") != std::string::npos);
    assert(meta.find("\"last_refresh_succeeded\":true") != std::string::npos);

    // Simulate a crash after the new catalog was committed, before its metadata was committed.
    write_text(temp.path / "catalog_v1.json", catalog_json(kOneHourOld, kOneHourOld));
    CatalogClient interrupted(http, temp.path, "http://example.test/");
    http.responses.push_back(response(304));
    assert(interrupted.refresh_catalog().status == CatalogRefreshStatus::HttpError);
    assert_condition(http, "");
    assert(http.requests.back().url == kOfficialCatalogUrl);
    assert(!interrupted.server_now_epoch());
}

void test_candidate_rejections(const std::filesystem::path& build_dir) {
    ScratchDirectory temp(build_dir);
    MockHttpClient http;
    CatalogClient client(http, temp.path, kTestUrl);
    const auto bytes = catalog_json(kOneHourOld, kOneHourOld);
    http.responses.push_back(response(200, bytes, kDate, "\"good\""));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::Updated);
    const auto generated = client.snapshot()->generated_at_epoch;
    const auto meta = read_text(temp.path / "catalog_meta.json");

    const std::pair<std::string_view, std::string_view> invalid_fields[] = {
        {"\"schema_version\":1", "\"schema_version\":2"},
        {"\"schema_version\":1", "\"schema_version\":1.0"},
        {"\"schema_version\":1", "\"schema_version\":1,\"schema_version\":1"},
        {"fixture-b", "fixture-a"},
        {"0123456789abcdef", "INVALID-DIGEST"},
        {"https://github.com/example/fixture/releases/asset", "http://github.com/example/fixture/releases/asset"},
        {"https://github.com/example/fixture/releases/asset", "https://github.com@example.test/asset"},
        {"\"release_title\":\"\"", "\"release_title\":\"\",\"release_notes\":\"large\""},
        {"\"identity_aliases\":[", "\"historical_assets\":[],\"identity_aliases\":["},
        {"example/fixture", "ouncebrew/kaihen"},
        {"example/fixture", "example/ftpd-plugin"},
        {"\"name\":\"fixture.nro\"", "\"name\":\"fixture.nso\""},
        {"switch/fixture.nro", "switch/a/../../fixture.nro"},
        {"switch/fixture.nro", "switch/KaiUpdater/KaiUpdater.nro"},
        {"\"install_type\":\"nro\"", "\"install_type\":\"single_nro_zip\""},
        {"\"install_type\":\"nro\"", "\"install_type\":\"nro\",\"zip_nro\":null"},
        {"\"nacp_lang_slot\":0", "\"nacp_lang_slot\":16"},
        {"2026-11-12T17:59:59Z", "2026-11-31T17:59:59Z"},
    };
    for (const auto& [from, to] : invalid_fields) {
        auto candidate = bytes;
        replace_once(candidate, from, to);
        http.responses.push_back(response(200, candidate, "Fri, 04 Dec 2099 00:00:00 GMT", "\"bad\""));
        const auto result = client.refresh_catalog();
        assert(result.status == CatalogRefreshStatus::ValidationFailed && !result.error.empty());
        assert_condition(http, "\"good\"");
        assert(client.snapshot()->generated_at_epoch == generated);
        assert(!client.server_now_epoch() && !client.is_catalog_fresh_for_batch());
        assert(read_text(temp.path / "catalog_v1.json") == bytes);
        assert(read_text(temp.path / "catalog_meta.json") == meta);
    }
}

void test_nested_error_paths() {
    std::uint64_t epoch = 0;
    assert(parse_rfc3339_utc_epoch("2024-02-29T23:59:59Z", epoch) && epoch == 1709251199);
    assert(parse_rfc3339_utc_epoch("2000-02-29T00:00:00Z", epoch) && epoch == 951782400);
    assert(!parse_rfc3339_utc_epoch("2023-02-29T00:00:00Z", epoch));
    assert(!parse_rfc3339_utc_epoch("2100-02-29T00:00:00Z", epoch));

    const auto parse_error = [](std::string json) {
        CatalogSnapshot snapshot;
        std::string error;
        assert(!parse_and_validate_catalog_json(json, snapshot, error));
        return error;
    };

    std::string unicode_title;
    for (int i = 0; i < 512; ++i) unicode_title += "é";
    auto unicode_valid = catalog_json(kOneHourOld, kOneHourOld);
    replace_once(unicode_valid, "\"title\":\"Fixture\"", "\"title\":\"" + unicode_title + "\"");
    {
        CatalogSnapshot unicode_snapshot;
        std::string unicode_error;
        assert(parse_and_validate_catalog_json(unicode_valid, unicode_snapshot, unicode_error));
    }

    auto unicode_invalid = unicode_valid;
    replace_once(unicode_invalid, unicode_title, unicode_title + "é");
    assert(parse_error(unicode_invalid) == "packages[0].title: invalid string");

    auto embedded_nul = catalog_json(kOneHourOld, kOneHourOld);
    replace_once(embedded_nul, "\"title\":\"Fixture\"", "\"title\":\"\\u0000\"");
    assert(parse_error(embedded_nul) == "packages[0].title: invalid string");

    auto invalid_alias = catalog_json(kOneHourOld, kOneHourOld);
    replace_once(invalid_alias, "\"normalized_title\":\"former name\"", "\"normalized_title\":7");
    assert(parse_error(invalid_alias) == "packages[0].identity_aliases[0].normalized_title: invalid string");

    auto duplicate_package_key = catalog_json(kOneHourOld, kOneHourOld);
    replace_once(duplicate_package_key, "\"release_title\":\"\"", "\"release_title\":\"\",\"release_title\":\"\"");
    assert(parse_error(duplicate_package_key) == "packages[0].: expected an object with unique catalog v1 fields");

    auto duplicate_root_key = catalog_json(kOneHourOld, kOneHourOld);
    replace_once(duplicate_root_key, "\"schema_version\":1", "\"schema_version\":1,\"schema_version\":1");
    assert(parse_error(duplicate_root_key) == "catalog.: expected an object with unique catalog v1 fields");

    auto invalid_manual_target = catalog_json(kOneHourOld, kOneHourOld);
    invalid_manual_target.insert(invalid_manual_target.size() - 1,
        R"(,"manual_updates":[{"repo_slug":"team/example","github_repo_id":77,"reason":"Requires manual install.","targets":["switch/../example.nro"]}])");
    assert(parse_error(invalid_manual_target) == "catalog.manual_updates[0].targets: expected unique normalized SD NRO paths");

    const std::string shuffled_root = R"({"manual_updates":[],"kaihen":{},"packages":[)" +
        package_json("fixture-a", kOneHourOld) + R"(],"generated_at":")" + std::string(kOneHourOld) +
        R"(","schema_version":1})";
    CatalogSnapshot snapshot;
    std::string error;
    assert(parse_and_validate_catalog_json(shuffled_root, snapshot, error));
    assert(snapshot.packages.size() == 1 && snapshot.packages.front().package_id == "fixture-a");
}

void test_freshness(const std::filesystem::path& build_dir) {
    ScratchDirectory temp(build_dir);
    MockHttpClient http;
    std::uint64_t mono = 400;
    CatalogClient client(http, temp.path, kTestUrl, [&] { return mono; });
    assert(client.should_auto_refresh(mono));

    // A simulated 2099 server clock keeps the age checks far from the host wall clock.
    http.responses.push_back(response(200, catalog_json(k71HoursOld, k71HoursOld), kDate, "\"v1\""));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::Updated);
    assert(client.is_catalog_fresh_for_batch() && !client.should_auto_refresh(mono));
    assert(client.is_package_fresh_for_batch(client.snapshot()->packages[0]));
    mono += 3600;
    assert(client.is_catalog_fresh_for_batch() && client.is_package_fresh_for_batch(client.snapshot()->packages[0]));
    ++mono;
    assert(!client.is_catalog_fresh_for_batch() && !client.is_package_fresh_for_batch(client.snapshot()->packages[0]));
    mono = 400 + kCatalogRefreshCadenceSec - 1;
    assert(!client.should_auto_refresh(mono));
    assert(client.should_auto_refresh(mono + 1));

    http.responses.push_back(response(304, {}, "Thu, 03 Dec 2099 02:00:00 GMT"));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::NotModified);
    assert(!client.is_catalog_fresh_for_batch());
    assert(!client.is_package_fresh_for_batch(client.snapshot()->packages[1]));

    http.responses.push_back(response(200, catalog_json(kOneHourOld, k73HoursOld), kDate, "\"v2\""));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::Updated);
    assert(client.is_catalog_fresh_for_batch());
    assert(!client.is_package_fresh_for_batch(client.snapshot()->packages[0]));
    assert(client.is_package_fresh_for_batch(client.snapshot()->packages[1]));

    for (const auto date : {"", "invalid", "Tue, 30 Nov 1999 00:00:00 GMT", "Wed, 02 Dec 2099 22:54:59 GMT"}) {
        http.responses.push_back(response(304, {}, date));
        assert(client.refresh_catalog().status == CatalogRefreshStatus::NotModified);
        assert(!client.server_now_epoch() && client.should_auto_refresh(mono));
        assert(!client.is_package_fresh_for_batch(client.snapshot()->packages[1]));
    }

    http.responses.push_back(response(304, {}, "Wed, 02 Dec 2099 22:55:00 GMT"));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::NotModified);
    assert(client.is_catalog_fresh_for_batch());

    const auto meta = read_text(temp.path / "catalog_meta.json");
    http.responses.push_back(response(503, {}, "Sat, 05 Dec 2099 00:00:00 GMT"));
    HttpResponse offline;
    offline.error = "Offline";
    http.responses.push_back(offline);
    assert(client.refresh_catalog().status == CatalogRefreshStatus::HttpError);
    assert(client.refresh_catalog().status == CatalogRefreshStatus::NetworkError);
    assert(!client.server_now_epoch() && !client.is_catalog_fresh_for_batch());
    assert(read_text(temp.path / "catalog_meta.json") == meta);

    http.responses.push_back(response(200, catalog_json(kOneHourOld, kOneHourOld), "", "\"v3\""));
    assert(client.refresh_catalog().status == CatalogRefreshStatus::Updated);
    assert(!client.server_now_epoch() && !client.is_catalog_fresh_for_batch());
    assert(read_text(temp.path / "catalog_meta.json").find("\"last_server_now_epoch\":null") != std::string::npos);
}

} // namespace

int main(int argc, char** argv) {
    assert(argc > 0);
    const auto build_dir = std::filesystem::absolute(argv[0]).parent_path();
    test_redirect_headers_and_dates();
    test_snapshot_precedence(build_dir);
    test_conditional_refresh(build_dir);
    test_candidate_rejections(build_dir);
    test_nested_error_paths();
    test_freshness(build_dir);
    std::puts("Catalog client tests passed.");
}
