#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <tuple>
#include <vector>

#include "kaiupdater/nro_parser.hpp"
#include "kaiupdater/sha256.hpp"
#include "kaiupdater/version.hpp"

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

std::vector<std::uint8_t> build_synthetic_nro(std::uint32_t platform,
                                              const char* title,
                                              const char* author,
                                              const char* version) {
    constexpr std::uint32_t kModOff = 0x80;
    constexpr std::uint32_t kNroSize = 0x200;
    constexpr std::uint32_t kIconSize = 16;
    constexpr std::uint32_t kNacpSize = 0x4000;
    constexpr std::uint32_t kAsetHdr = 0x38;

    std::vector<std::uint8_t> buf(kNroSize + kAsetHdr + kIconSize + kNacpSize, 0);
    // NRO start
    write_le32(buf, 4, kModOff);
    // NRO0 header at 0x10
    write_le32(buf, 0x10, 0x304F524Eu); // NRO0
    write_le32(buf, 0x18, kNroSize);
    // MOD0 + LNY2 + OUN0
    write_le32(buf, kModOff, 0x30444F4Du); // MOD0
    write_le32(buf, kModOff + 0x1C, 0x32594E4Cu); // LNY2
    write_le32(buf, kModOff + 0x20, 0x12345678u);
    if (platform != 0) {
        write_le32(buf, kModOff + 0x28, 0x304E554Fu); // OUN0
        write_le32(buf, kModOff + 0x2C, platform);
        write_le32(buf, kModOff + 0x30, 1);
    }
    // ASET at kNroSize
    write_le32(buf, kNroSize, 0x54455341u); // ASET
    write_le32(buf, kNroSize + 4, 0);
    write_le64(buf, kNroSize + 8, kAsetHdr);
    write_le64(buf, kNroSize + 16, kIconSize);
    write_le64(buf, kNroSize + 24, kAsetHdr + kIconSize);
    write_le64(buf, kNroSize + 32, kNacpSize);
    // Fake JPEG marker
    buf[kNroSize + kAsetHdr] = 0xFF;
    buf[kNroSize + kAsetHdr + 1] = 0xD8;
    // NACP
    const std::size_t nacp_base = kNroSize + kAsetHdr + kIconSize;
    std::memcpy(buf.data() + nacp_base, title, std::strlen(title));
    std::memcpy(buf.data() + nacp_base + 0x200, author, std::strlen(author));
    std::memcpy(buf.data() + nacp_base + 0x3060, version, std::strlen(version));
    return buf;
}

void test_sha256() {
    assert(kaiupdater::sha256_hex("") ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    assert(kaiupdater::sha256_hex("abc") ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // NIST 448-bit & 2-block vectors
    assert(kaiupdater::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
           "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    assert(kaiupdater::sha256_hex(
               "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
               "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") ==
           "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");

    // Block-boundary (55, 56, 63, 64, 65 bytes) and incremental chunked update parity
    for (std::size_t len : {55u, 56u, 63u, 64u, 65u, 131073u}) {
        std::string buf(len, '\0');
        for (std::size_t i = 0; i < len; ++i) {
            buf[i] = static_cast<char>('A' + (i % 26));
        }
        const std::string one_shot = kaiupdater::sha256_hex(buf);
        kaiupdater::Sha256 inc;
        for (std::size_t off = 0; off < len; off += 17) {
            const std::size_t n = std::min<std::size_t>(17, len - off);
            inc.update(std::string_view(buf.data() + off, n));
        }
        assert(inc.finalize_hex() == one_shot);
    }

    const auto gh = kaiupdater::parse_github_sha256_digest(
        "SHA256:BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD");
    assert(gh.has_value());
    assert(*gh == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(!kaiupdater::parse_github_sha256_digest("md5:1234").has_value());

    const std::string sums =
        "# comment\n"
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  switch/App/App.nro\n"
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 *Other.nro\n";
    assert(kaiupdater::parse_checksum_manifest(sums, "App.nro") ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(kaiupdater::parse_checksum_manifest(sums, "Other.nro") ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    assert(!kaiupdater::parse_checksum_manifest(sums, "Missing.nro").has_value());
}

auto metadata_fields(const kaiupdater::NroMetadata& meta) {
    return std::tie(meta.valid_nro, meta.valid_aset, meta.valid_nacp, meta.platform,
                    meta.abi_revision, meta.nro_size, meta.file_size, meta.icon_offset,
                    meta.icon_size, meta.title, meta.author, meta.display_version,
                    meta.error, meta.error_code, meta.oun0_version, meta.nacp_lang_slot,
                    meta.normalized_title, meta.normalized_author);
}

void test_nro_parser() {
    using enum kaiupdater::NroParseErrorCode;
    using kaiupdater::NroPlatformTarget;

    const auto fixture_dir = std::filesystem::temp_directory_path() / "kaiupdater_nro_parser";
    std::filesystem::create_directories(fixture_dir);
    const auto path = fixture_dir / "fixture.nro";
    const auto check = [&path](const std::vector<std::uint8_t>& bytes,
                              kaiupdater::NroParseErrorCode expected) {
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        file.close();
        assert(file);

        const auto memory = kaiupdater::parse_nro_memory(bytes);
        const auto disk = kaiupdater::parse_nro_file(path);
        assert(memory.error_code == expected);
        assert(metadata_fields(disk) == metadata_fields(memory));
        return memory;
    };

    auto ns2 = build_synthetic_nro(2, "", "", "0.2.6");
    constexpr std::size_t extension = 0x80 + 0x1C;
    constexpr std::size_t slot2 = 0x200 + 0x38 + 16 + 2 * 0x300;
    constexpr char title[] = "  テスト  App \n";
    constexpr char author[] = " Author  Name ";
    std::memcpy(ns2.data() + slot2, title, sizeof(title));
    std::memcpy(ns2.data() + slot2 + 0x200, author, sizeof(author));
    // LNY2, EXT0, OUN0
    std::memmove(ns2.data() + extension + 24, ns2.data() + extension + 12, 12);
    write_le32(ns2, extension + 12, 0x30545845u); // EXT0
    const auto m2 = check(ns2, None);
    assert(m2.valid_nro && m2.valid_aset && m2.valid_nacp);
    assert(m2.platform == NroPlatformTarget::Switch2);
    assert(m2.oun0_version == 1 && m2.abi_revision == 0x12345678u);
    assert(m2.nacp_lang_slot == 2);
    assert(m2.normalized_title == "テスト app");
    assert(m2.normalized_author == "author name");
    assert(m2.display_version == "0.2.6");
    assert(m2.icon_size == 16);
    assert(kaiupdater::normalize_nacp_identity("\x01\x7f \tA\t\r\nB \x7f") == "a b");

    auto whitespace_slot = ns2;
    constexpr std::size_t slot0 = 0x200 + 0x38 + 16;
    std::memcpy(whitespace_slot.data() + slot0, " \t\r\n", 4);
    std::memcpy(whitespace_slot.data() + slot0 + 0x200, "  ", 2);
    assert(check(whitespace_slot, None).nacp_lang_slot == 2);

    auto reordered = ns2; // OUN0, EXT0, LNY2
    std::memcpy(reordered.data() + extension, ns2.data() + extension + 24, 12);
    std::memcpy(reordered.data() + extension + 24, ns2.data() + extension, 12);
    const auto after_oun0 = check(reordered, None);
    assert(after_oun0.platform == NroPlatformTarget::Switch2);
    assert(after_oun0.oun0_version == 1 && after_oun0.abi_revision == 0x12345678u);

    for (const auto version : {0u, 17u}) {
        write_le32(reordered, extension + 8, version);
        const auto invalid_oun0 = check(reordered, None);
        assert(invalid_oun0.platform == NroPlatformTarget::Unknown);
        assert(invalid_oun0.oun0_version == 0 && invalid_oun0.abi_revision == 0x12345678u);
    }
    write_le32(reordered, extension, 0x30545865u); // eXT0 terminates the extension scan
    const auto no_extensions = check(reordered, None);
    assert(no_extensions.platform == NroPlatformTarget::Unknown && no_extensions.abi_revision == 0);

    const auto m1 = check(build_synthetic_nro(1, "LegacyApp", "dev", "1.0.0"), None);
    assert(m1.valid_nro && m1.valid_nacp);
    assert(m1.platform == NroPlatformTarget::Switch1 && m1.oun0_version == 1);
    assert(m1.nacp_lang_slot == 0 && m1.title == "LegacyApp" && m1.author == "dev");
    const auto unknown = check(build_synthetic_nro(0, "", "", "1.0.0"), None);
    assert(unknown.valid_nro && unknown.valid_nacp && unknown.nacp_lang_slot == -1);
    assert(unknown.platform == NroPlatformTarget::Unknown && unknown.oun0_version == 0);

    auto truncated = ns2;
    truncated.resize(0x1FF);
    assert(!check(truncated, InvalidNroSize).valid_nro);
    truncated.resize(64);
    assert(!check(truncated, TooSmall).valid_nro);
    auto no_aset = ns2;
    no_aset.resize(0x200);
    const auto bare = check(no_aset, None);
    assert(bare.valid_nro && !bare.valid_aset && !bare.valid_nacp);
    no_aset.push_back('A');
    assert(check(no_aset, InvalidAsetHeader).valid_nro);

    auto bad_mod = ns2;
    write_le32(bad_mod, 4, 0x1F0);
    assert(!check(bad_mod, InvalidMod0Offset).valid_nro);
    bad_mod = ns2;
    write_le32(bad_mod, 0x80, 0);
    assert(!check(bad_mod, InvalidMod0Header).valid_nro);

    auto bad_seg = ns2;
    write_le32(bad_seg, 0x20, 0x100);
    write_le32(bad_seg, 0x24, 0x180);
    assert(!check(bad_seg, InvalidSegmentBounds).valid_nro);

    auto bad_aset = ns2;
    write_le32(bad_aset, 0x200, 0);
    assert(!check(bad_aset, InvalidAsetHeader).valid_aset);
    bad_aset = ns2;
    write_le64(bad_aset, 0x200 + 24, 0x38 + 4);
    assert(!check(bad_aset, InvalidAsetRanges).valid_aset);

    auto bad_nacp = ns2;
    write_le64(bad_nacp, 0x200 + 32, 0x1000);
    assert(!check(bad_nacp, InvalidAsetRanges).valid_aset);

    std::filesystem::remove(path);
    // A missing path has no memory equivalent. An empty byte span is truncated.
    assert(kaiupdater::parse_nro_file(path).error_code == StatFailed);
    assert(kaiupdater::parse_nro_memory({}).error_code == TooSmall);

    constexpr std::uint32_t large_mod_offset = 0x80000000u;
    constexpr std::uint32_t large_nro_size = large_mod_offset + 0x180;
    write_le32(ns2, 4, large_mod_offset);
    write_le32(ns2, 0x18, large_nro_size);
    std::ofstream sparse(path, std::ios::binary);
    sparse.write(reinterpret_cast<const char*>(ns2.data()), 0x80);
    sparse.seekp(large_mod_offset);
    sparse.write(reinterpret_cast<const char*>(ns2.data() + 0x80), 0x180);
    sparse.write(reinterpret_cast<const char*>(ns2.data() + 0x200), ns2.size() - 0x200);
    sparse.close();
    assert(sparse);

    const auto large = kaiupdater::parse_nro_file(path);
    assert(large.error_code == None && large.platform == NroPlatformTarget::Switch2);
    assert(large.valid_nro && large.valid_aset && large.valid_nacp && large.nacp_lang_slot == 2);
    assert(large.icon_offset == static_cast<std::uint64_t>(large_nro_size) + 0x38);
    std::vector<std::uint8_t> icon;
    assert(kaiupdater::read_nro_icon_bytes(path, large, icon));
    assert(icon.size() == 16 && icon[0] == 0xFF && icon[1] == 0xD8);
    std::filesystem::remove(path);
    std::filesystem::remove(fixture_dir);
}

void test_version() {
    using kaiupdater::CatalogAppStatus;
    using kaiupdater::VersionComparison;
    assert(kaiupdater::compare_versions("0.2.5", "v0.2.6") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.6.2", "v1.6.2-ns2") == VersionComparison::Equal);
    assert(kaiupdater::compare_versions("2.0.0", "v1.9.9") == VersionComparison::LocalNewer);
    assert(kaiupdater::compare_versions("1.0.0-rc.1", "v1.0.0") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.0.0-alpha.1", "1.0.0-beta") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.0.0-beta.2-ns2", "v1.0.0-beta.10") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("v1.12.3-rc.1-switch2+build42", "1.12.3-rc.2") == VersionComparison::RemoteNewer);
    const auto long_prerelease = kaiupdater::parse_semver("1.0.0-alpha.1.2.3.4.5.6.7.8");
    assert(long_prerelease.has_value() && long_prerelease->prerelease.size() == 9);
    assert(kaiupdater::compare_versions("1.0.0-alpha.1.2.3.4.5.6.7.8",
                                        "1.0.0-alpha.1.2.3.4.5.6.7.9") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("nightly", "v1.0.0") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("1.0.0", "20261127") == VersionComparison::Unknown);

    // Strict SemVer prerelease order, then the matching stable release.
    assert(kaiupdater::compare_versions("1.0.0-alpha", "1.0.0-alpha.1") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.0.0-alpha.1", "1.0.0-beta.2") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.0.0-beta.2", "1.0.0-rc.1") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.0.0-rc.1", "1.0.0") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.2", "1.2.1") == VersionComparison::RemoteNewer);
    assert(kaiupdater::parse_semver("1.0.0-alpha.1").has_value());
    assert(kaiupdater::parse_semver("1.2.3.4") == std::nullopt);
    assert(kaiupdater::parse_semver("20261128").has_value() == false);

    // Pure numeric dotted versions: numeric (not lexical) order, trailing .0 equal.
    assert(kaiupdater::compare_versions("1.9", "1.10") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.9.0", "1.10.0") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.2", "1.2.0") == VersionComparison::Equal);
    assert(kaiupdater::compare_versions("1.2.3.4", "1.2.3.10") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.2.3.4", "1.2.3") == VersionComparison::LocalNewer);
    assert(kaiupdater::compare_versions("0.10.2", "0.9.9") == VersionComparison::LocalNewer);
    assert(kaiupdater::compare_versions("1.2.0-beta.1", "1.2.0") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("1.2.0.1", "1.2.0") == VersionComparison::LocalNewer);

    // Validated calendar dates. A missing revision is 0, so the day's first
    // release is older than hotfix .1. Invalid dates stay unparsed.
    assert(kaiupdater::compare_versions("20261117", "20261117.1") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("20261117.1", "20261128") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("20261128", "20261128.1") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("20261128.1", "20261128.2") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("20261128", "20261128.0") == VersionComparison::Equal);
    assert(kaiupdater::compare_versions("20240229", "20240229.1") == VersionComparison::RemoteNewer);
    assert(kaiupdater::compare_versions("20260229", "20260301") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("20261301", "20261128") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("12345678", "20261128") == VersionComparison::Unknown);

    assert(kaiupdater::normalize_version_string("  v1.0.5-Ounce ") == "1.0.5");
    assert(kaiupdater::normalize_version_string("v20261128.1+switch2") == "20261128.1");
    assert(kaiupdater::compare_versions("v1.0.5-Ounce", "1.0.5") == VersionComparison::Equal);
    assert(kaiupdater::compare_versions("v20261128.1+switch2", "20261128.1") == VersionComparison::Equal);
    assert(kaiupdater::normalize_version_string("v5.3.0-switch2-1") == "5.3.0-switch2-1");
    assert(kaiupdater::normalize_version_string("v1.6.2-ns2") == "1.6.2");
    assert(kaiupdater::normalize_version_string("1.2.0_switch2") == "1.2.0");

    // Incompatible families and free-form tags are never ordered.
    assert(kaiupdater::compare_versions("1.2.0", "20261128") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("20261128", "nightly") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("bad_apple_ounce", "latest") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("a1b2c3d", "1.0.0") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("", "1.0.0") == VersionComparison::Unknown);
    assert(kaiupdater::compare_versions("1.3.0", "1.2.0") == VersionComparison::LocalNewer);

    constexpr const char* kLocalHash =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    constexpr const char* kRemoteHash =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

    kaiupdater::VersionBuildInput same;
    same.local_nacp_version = "1.2.0";
    same.remote_nacp_version = "1.2.0";
    same.local_nro_sha256 = kLocalHash;
    same.remote_nro_sha256 = "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD";
    const auto up_to_date = kaiupdater::evaluate_version_and_build(same);
    assert(up_to_date.version_cmp == VersionComparison::Equal);
    assert(up_to_date.status == CatalogAppStatus::UpToDate);
    assert(up_to_date.reinstall_latest_available);
    assert(!up_to_date.auto_batch_eligible);
    assert(!up_to_date.used_unreliable_tag_hint);

    same.remote_nro_sha256 = kRemoteHash;
    const auto replaced = kaiupdater::evaluate_version_and_build(same);
    assert(replaced.status == CatalogAppStatus::DifferentBuildReplacedAsset);
    assert(replaced.reinstall_latest_available);
    assert(!replaced.auto_batch_eligible);

    kaiupdater::VersionBuildInput nightly_roll;
    nightly_roll.local_nacp_version = "0.1.0";
    nightly_roll.remote_nacp_version = "0.1.0";
    nightly_roll.local_nro_sha256 = kLocalHash;
    nightly_roll.remote_nro_sha256 = kRemoteHash;
    const auto rolling = kaiupdater::evaluate_version_and_build(nightly_roll);
    assert(rolling.status == CatalogAppStatus::DifferentBuildReplacedAsset);
    assert(rolling.reinstall_latest_available);
    assert(!rolling.auto_batch_eligible);

    kaiupdater::VersionBuildInput newer;
    newer.local_nacp_version = "1.1.0";
    newer.remote_nacp_version = "1.2.0";
    const auto update = kaiupdater::evaluate_version_and_build(newer);
    assert(update.version_cmp == VersionComparison::RemoteNewer);
    assert(update.status == CatalogAppStatus::UpdateAvailable);
    assert(update.auto_batch_eligible);
    assert(!update.reinstall_latest_available);

    newer.local_nacp_version = "20261127.1";
    newer.remote_nacp_version = "20261128.1";
    const auto calendar_update = kaiupdater::evaluate_version_and_build(newer);
    assert(calendar_update.status == CatalogAppStatus::UpdateAvailable);
    assert(calendar_update.auto_batch_eligible);

    kaiupdater::VersionBuildInput local_ahead;
    local_ahead.local_nacp_version = "1.3.0";
    local_ahead.remote_nacp_version = "1.2.0";
    const auto installed_newer = kaiupdater::evaluate_version_and_build(local_ahead);
    assert(installed_newer.status == CatalogAppStatus::InstalledNewer);
    assert(!installed_newer.auto_batch_eligible);
    assert(!installed_newer.reinstall_latest_available);

    kaiupdater::VersionBuildInput tag_only;
    tag_only.local_nacp_version = "1.0.0";
    tag_only.fallback_remote_tag = "v1.1.0-ns2";
    tag_only.allow_tag_fallback = true;
    const auto hint = kaiupdater::evaluate_version_and_build(tag_only);
    assert(hint.used_unreliable_tag_hint);
    assert(hint.status == CatalogAppStatus::UpdateAvailable);
    assert(!hint.auto_batch_eligible);

    tag_only.allow_tag_fallback = false;
    const auto no_hint = kaiupdater::evaluate_version_and_build(tag_only);
    assert(!no_hint.used_unreliable_tag_hint);
    assert(no_hint.status == CatalogAppStatus::VersionOrderUnknown);
    assert(!no_hint.reinstall_latest_available);

    kaiupdater::VersionBuildInput crossed;
    crossed.local_nacp_version = "1.2.0";
    crossed.remote_nacp_version = "20261128";
    const auto unknown_order = kaiupdater::evaluate_version_and_build(crossed);
    assert(unknown_order.version_cmp == VersionComparison::Unknown);
    assert(unknown_order.status == CatalogAppStatus::VersionOrderUnknown);
    assert(unknown_order.reinstall_latest_available);
    assert(!unknown_order.auto_batch_eligible);

    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::UpdateAvailable),
                       "Update available") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::UpToDate),
                       "Up to date") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::InstalledNewer),
                       "Installed newer") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::DifferentBuildReplacedAsset),
                       "Different build / replaced asset") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::VersionOrderUnknown),
                       "Version order unknown") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::SourceConfirmationRequired),
                       "Source confirmation required") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::UnsupportedPackageOrAsset),
                       "Unsupported package/asset") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::StaleMetadata),
                       "Stale metadata") == 0);
    assert(std::strcmp(kaiupdater::catalog_app_status_label(CatalogAppStatus::UpdateCheckFailed),
                       "Update check failed") == 0);
}

} // namespace

int main() {
    test_sha256();
    test_nro_parser();
    test_version();
    return 0;
}
