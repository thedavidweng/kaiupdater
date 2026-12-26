"""Validate catalog schema, source registry, overrides, and v1/catalog.json.

Python standard library only. Semantic checks cover structural rules the JSON
Schema cannot express: slug/URL agreement, ordering, uniqueness, ZIP rules, hosts, and eligibility.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

from tools.catalog.eligibility import (
    RFC3339_RE, REPO_SLUG_RE, REPO_URL_RE, check_repo_and_asset_eligibility,
    is_repo_slug, is_sha256_hex, normalized_authorized_nro_target, parse_https_url,
    parse_rfc3339_utc, repo_url_matches_slug, url_host_allowed,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
SCHEMA_PATH = REPO_ROOT / "catalog" / "schema" / "v1.schema.json"
SOURCES_PATH = REPO_ROOT / "catalog" / "sources.json"
OVERRIDES_PATH = REPO_ROOT / "catalog" / "overrides.json"

RFC3339_UTC = RFC3339_RE
PACKAGE_ID = re.compile(r"^[a-z0-9][a-z0-9._-]{0,63}$")
REPO_SLUG = REPO_SLUG_RE
REPO_URL = REPO_URL_RE
ASSET_HOSTS = frozenset({"github.com", "objects.githubusercontent.com", "release-assets.githubusercontent.com"})
CHANNELS = frozenset({"stable", "prerelease", "rolling"})
OVERRIDE_INSTALL_TYPES = frozenset({"nro", "single_nro_zip", "managed_resource_zip"})
MAX_ASSET_BYTES = 536_870_912
MIN_ZIP_NRO_BYTES = 128

CATALOG_REQUIRED_KEYS = frozenset({"schema_version", "generated_at", "packages", "kaihen"})
CATALOG_TOP_KEYS = CATALOG_REQUIRED_KEYS | {"manual_updates"}
PACKAGE_KEYS = frozenset({
    "package_id", "github_repo_id", "repo_slug", "canonical_repo_url", "title", "author",
    "normalized_title", "normalized_author", "nacp_version", "nacp_lang_slot", "release_id",
    "release_tag", "release_title", "published_at", "channel", "install_type", "platform",
    "oun0_version", "abi_revision", "default_target_rel", "identity_aliases", "asset", "zip_nro",
    "last_verified_at",
})
PACKAGE_REQUIRED = PACKAGE_KEYS - {"identity_aliases", "zip_nro"}
ASSET_KEYS = frozenset({"id", "name", "download_url", "size", "sha256", "updated_at", "upstream_digest_verified"})
ZIP_KEYS = frozenset({"member_path", "size", "sha256"})
ALIAS_KEYS = frozenset({"normalized_title", "normalized_author"})
KAIHEN_KEYS = frozenset({"repo_slug", "github_repo_id", "canonical_repo_url", "releases"})
SOURCE_KEYS = frozenset({"package_id", "github_repo_id", "repo_slug", "canonical_repo_url", "added_at", "notes"})
SOURCE_REQUIRED = SOURCE_KEYS - {"notes"}
SOURCES_TOP_KEYS = frozenset({"schema_version", "sources"})
OVERRIDES_TOP_KEYS = frozenset({"schema_version", "overrides", "excluded_repos"})
EXCLUDED_REPO_KEYS = frozenset({"reason"})
OVERRIDE_KEYS = frozenset({
    "asset_glob", "channel", "install_type", "zip_nro_member", "default_target_rel", "identity_aliases",
    "excluded", "exclusion_reason", "managed_resource_layout", "manual_update",
})
FORBIDDEN_OVERRIDE_KEYS = frozenset({
    "sha256", "download_url", "version", "description", "body", "release_notes", "historical_assets",
    "nacp_version", "asset", "size",
})
SD_SEGMENT = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$")
MANUAL_UPDATE_KEYS = frozenset({"repo_slug", "github_repo_id", "reason", "targets"})
MANUAL_UPDATE_RULE_KEYS = frozenset({"reason", "targets"})
DOWNLOAD_URL_FAST = re.compile(
    r"^https://(?:github\.com|objects\.githubusercontent\.com|release-assets\.githubusercontent\.com)/"
    r"[A-Za-z0-9._~!$&'()*+,;=:@/-]+$"
)


class ValidationError(Exception):
    """One or more catalog documents failed validation."""

    def __init__(self, errors: list[str]) -> None:
        self.errors = errors
        super().__init__("\n".join(errors))


def _err(errors: list[str], path: str, message: str) -> None:
    errors.append(f"{path}: {message}")


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _load_json(path: Path) -> Any:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ValidationError([f"{path}: cannot read file ({exc.strerror})"]) from exc
    try:
        return json.loads(text)
    except json.JSONDecodeError as exc:
        raise ValidationError([f"{path}: invalid JSON ({exc.msg})"]) from exc


def _require_object(value: Any, label: str, errors: list[str]) -> dict[str, Any] | None:
    if not isinstance(value, dict):
        _err(errors, label, "must be an object")
        return None
    return value


def _key_errors(obj: dict[str, Any], allowed: frozenset[str],
                required: frozenset[str] | None = None) -> tuple[list[str], list[str]]:
    keys = obj.keys()
    wanted = allowed if required is None else required
    extra = [] if keys <= allowed else sorted(keys - allowed)
    missing = [] if wanted <= keys else sorted(wanted - keys)
    return extra, missing


def _check_keys(obj: dict[str, Any], allowed: frozenset[str], required: frozenset[str],
                path: str, errors: list[str]) -> None:
    extra, missing = _key_errors(obj, allowed, required)
    if extra:
        _err(errors, path, f"unknown fields {extra}")
    if missing:
        _err(errors, path, f"missing fields {missing}")


def _duplicate_and_order(values: list[str]) -> tuple[bool, bool]:
    in_order = True
    adjacent_duplicate = False
    for index in range(1, len(values)):
        if values[index] < values[index - 1]:
            in_order = False
            break
        if values[index] == values[index - 1]:
            adjacent_duplicate = True
    if in_order:
        return adjacent_duplicate, True
    return len(values) != len(set(values)), False


def _check_rfc3339(value: Any, path: str, errors: list[str]) -> None:
    if parse_rfc3339_utc(value) is not None:
        return
    if not isinstance(value, str) or RFC3339_UTC.fullmatch(value) is None:
        _err(errors, path, "must be an RFC3339 UTC timestamp YYYY-MM-DDTHH:MM:SSZ")
    else:
        _err(errors, path, "is not a real UTC timestamp")


def _check_sha256(value: Any, path: str, errors: list[str]) -> None:
    if not is_sha256_hex(value, lowercase_only=True):
        _err(errors, path, "must be 64 lowercase hex characters")


def _archive_nro_member(value: str) -> bool:
    if not isinstance(value, str) or not value.endswith(".nro"):
        return False
    if value.startswith("/") or "\\" in value or ":" in value:
        return False
    parts = value.split("/")
    if any(part in ("", ".", "..") for part in parts):
        return False
    return all(SD_SEGMENT.fullmatch(part) is not None for part in parts)


def _check_download_url(value: Any, path: str, errors: list[str]) -> None:
    if not isinstance(value, str) or not value.startswith("https://"):
        _err(errors, path, "must be an https URL")
        return
    if DOWNLOAD_URL_FAST.fullmatch(value) is not None:
        return
    parts = parse_https_url(value)
    if parts is None or not url_host_allowed(parts, ASSET_HOSTS) or not parts.path or parts.path == "/":
        _err(errors, path, "host is not an approved GitHub release host")
        return
    if parts.username or parts.password or parts.fragment:
        _err(errors, path, "must not include userinfo or a fragment")


def validate_schema_document(document: Any) -> list[str]:
    """Check that the committed schema document is the v1 catalog contract."""
    errors: list[str] = []
    obj = _require_object(document, "schema", errors)
    if obj is None:
        return errors
    if obj.get("$schema") != "https://json-schema.org/draft/2020-12/schema":
        _err(errors, "schema.$schema", "must be JSON Schema draft 2020-12")
    if obj.get("additionalProperties") is not False:
        _err(errors, "schema", "top-level additionalProperties must be false")
    required = obj.get("required")
    if required != ["schema_version", "generated_at", "packages", "kaihen"]:
        _err(errors, "schema.required", "must require schema_version, generated_at, packages, kaihen")
    defs = obj.get("$defs")
    if not isinstance(defs, dict):
        _err(errors, "schema.$defs", "must define catalog types")
        return errors
    for name in ("CatalogPackageRecord", "CatalogManualUpdate", "CatalogAsset", "ZipNro", "KaihenMetadata"):
        entry = defs.get(name)
        if not isinstance(entry, dict) or entry.get("additionalProperties") is not False:
            _err(errors, f"schema.$defs.{name}", "must be a closed object")
    package = defs.get("CatalogPackageRecord")
    if isinstance(package, dict):
        install = package.get("properties", {}).get("install_type", {})
        if install.get("enum") != ["nro", "single_nro_zip"]:
            _err(errors, "schema.install_type", "v1 permits only nro and single_nro_zip")
        platform = package.get("properties", {}).get("platform", {})
        if platform.get("const") != "switch2":
            _err(errors, "schema.platform", "must be const switch2")
    kaihen = defs.get("KaihenMetadata")
    if isinstance(kaihen, dict):
        props = kaihen.get("properties", {})
        if props.get("repo_slug", {}).get("const") != "ouncebrew/kaihen":
            _err(errors, "schema.kaihen.repo_slug", "must be const ouncebrew/kaihen")
        if props.get("canonical_repo_url", {}).get("const") != "https://github.com/ouncebrew/kaihen":
            _err(errors, "schema.kaihen.canonical_repo_url", "must be the ouncebrew/kaihen URL")
        releases = props.get("releases", {})
        if releases.get("const") != []:
            _err(errors, "schema.kaihen.releases", "must be an empty array")
    return errors


def _check_asset(asset: Any, path: str, errors: list[str]) -> str:
    name = ""
    obj = _require_object(asset, path, errors)
    if obj is None:
        return name
    _check_keys(obj, ASSET_KEYS, ASSET_KEYS, path, errors)
    if "id" in obj and (not _is_int(obj["id"]) or obj["id"] < 1):
        _err(errors, f"{path}.id", "must be an integer >= 1")
    raw_name = obj.get("name")
    if not isinstance(raw_name, str) or not raw_name or "/" in raw_name or "\\" in raw_name:
        _err(errors, f"{path}.name", "must be a non-empty filename without separators")
    else:
        name = raw_name
    _check_download_url(obj.get("download_url"), f"{path}.download_url", errors)
    size = obj.get("size")
    if not _is_int(size) or size < 1 or size > MAX_ASSET_BYTES:
        _err(errors, f"{path}.size", "must be an integer from 1 to 536870912")
    _check_sha256(obj.get("sha256"), f"{path}.sha256", errors)
    _check_rfc3339(obj.get("updated_at"), f"{path}.updated_at", errors)
    if "upstream_digest_verified" in obj and not isinstance(obj["upstream_digest_verified"], bool):
        _err(errors, f"{path}.upstream_digest_verified", "must be a boolean")
    return name


def _check_zip_nro(value: Any, path: str, errors: list[str]) -> str:
    member = ""
    obj = _require_object(value, path, errors)
    if obj is None:
        return member
    _check_keys(obj, ZIP_KEYS, ZIP_KEYS, path, errors)
    raw_member = obj.get("member_path")
    if not isinstance(raw_member, str) or not _archive_nro_member(raw_member):
        _err(errors, f"{path}.member_path", "must be a normalized archive-relative .nro path")
    else:
        member = raw_member
    size = obj.get("size")
    if not _is_int(size) or size < MIN_ZIP_NRO_BYTES or size > MAX_ASSET_BYTES:
        _err(errors, f"{path}.size", "must be an integer from 128 to 536870912")
    _check_sha256(obj.get("sha256"), f"{path}.sha256", errors)
    return member


def _check_aliases(value: Any, path: str, errors: list[str]) -> None:
    if not isinstance(value, list):
        _err(errors, path, "must be an array")
        return
    for index, alias in enumerate(value):
        where = f"{path}[{index}]"
        obj = _require_object(alias, where, errors)
        if obj is None:
            continue
        _check_keys(obj, ALIAS_KEYS, frozenset(), where, errors)
        for key in ("normalized_title", "normalized_author"):
            if key not in obj or not isinstance(obj[key], str):
                _err(errors, f"{where}.{key}", "must be a string")


def _check_package_id(value: Any, path: str, errors: list[str]) -> str | None:
    if not isinstance(value, str) or PACKAGE_ID.fullmatch(value) is None:
        _err(errors, f"{path}.package_id", "must match ^[a-z0-9][a-z0-9._-]{0,63}$")
        return None
    return value


def _check_repo_identity(obj: dict[str, Any], path: str, errors: list[str]) -> str:
    slug = obj.get("repo_slug")
    if not is_repo_slug(slug):
        _err(errors, f"{path}.repo_slug", "must be owner/repo")
        slug = ""
    url = obj.get("canonical_repo_url")
    if not isinstance(url, str) or REPO_URL.fullmatch(url) is None:
        _err(errors, f"{path}.canonical_repo_url", "must be https://github.com/owner/repo")
    elif slug and not repo_url_matches_slug(slug, url):
        _err(errors, f"{path}.canonical_repo_url", "must match repo_slug case-insensitively")
    return slug if isinstance(slug, str) else ""


def _check_package(package: Any, index: int, errors: list[str]) -> str | None:
    path = f"packages[{index}]"
    obj = _require_object(package, path, errors)
    if obj is None:
        return None
    _check_keys(obj, PACKAGE_KEYS, PACKAGE_REQUIRED, path, errors)

    package_id = _check_package_id(obj.get("package_id"), path, errors)

    if "github_repo_id" in obj and (not _is_int(obj["github_repo_id"]) or obj["github_repo_id"] < 1):
        _err(errors, f"{path}.github_repo_id", "must be an integer >= 1")
    repo_slug = _check_repo_identity(obj, path, errors)

    title = obj.get("title")
    if not isinstance(title, str) or not title or len(title) > 512:
        _err(errors, f"{path}.title", "must be a non-empty string of at most 512 characters")
    author = obj.get("author")
    if not isinstance(author, str) or len(author) > 256:
        _err(errors, f"{path}.author", "must be a string of at most 256 characters")
    for key in ("normalized_title", "normalized_author"):
        if key in obj and not isinstance(obj[key], str):
            _err(errors, f"{path}.{key}", "must be a string")
    nacp = obj.get("nacp_version")
    if not isinstance(nacp, str) or not nacp or len(nacp) > 64:
        _err(errors, f"{path}.nacp_version", "must be a non-empty NACP display_version of at most 64 characters")
    slot = obj.get("nacp_lang_slot")
    if "nacp_lang_slot" in obj and (not _is_int(slot) or slot < 0 or slot > 15):
        _err(errors, f"{path}.nacp_lang_slot", "must be an integer from 0 to 15")
    if "release_id" in obj and (not _is_int(obj["release_id"]) or obj["release_id"] < 1):
        _err(errors, f"{path}.release_id", "must be an integer >= 1")
    tag = obj.get("release_tag")
    if not isinstance(tag, str) or not tag or len(tag) > 128:
        _err(errors, f"{path}.release_tag", "must be a non-empty string of at most 128 characters")
    release_title = obj.get("release_title")
    if not isinstance(release_title, str) or len(release_title) > 256:
        _err(errors, f"{path}.release_title", "must be a string of at most 256 characters")
    _check_rfc3339(obj.get("published_at"), f"{path}.published_at", errors)
    if obj.get("channel") not in CHANNELS:
        _err(errors, f"{path}.channel", "must be stable, prerelease, or rolling")
    install_type = obj.get("install_type")
    if install_type not in ("nro", "single_nro_zip"):
        _err(errors, f"{path}.install_type", "must be nro or single_nro_zip")
    if obj.get("platform") != "switch2":
        _err(errors, f"{path}.platform", "must be switch2")
    if "oun0_version" in obj and (not _is_int(obj["oun0_version"]) or obj["oun0_version"] < 1):
        _err(errors, f"{path}.oun0_version", "must be an integer >= 1")
    if "abi_revision" in obj and (not _is_int(obj["abi_revision"]) or obj["abi_revision"] < 0):
        _err(errors, f"{path}.abi_revision", "must be an integer >= 0")

    target = obj.get("default_target_rel")
    normalized_target = normalized_authorized_nro_target(target) if isinstance(target, str) else None
    if normalized_target is None or normalized_target != target:
        _err(errors, f"{path}.default_target_rel", "must be a normalized switch/*.nro or switch/<app>/*.nro path")
        target = ""
    if "identity_aliases" in obj:
        _check_aliases(obj["identity_aliases"], f"{path}.identity_aliases", errors)

    asset_name = _check_asset(obj.get("asset"), f"{path}.asset", errors) if "asset" in obj else ""
    member = ""
    if install_type == "single_nro_zip":
        if "zip_nro" not in obj:
            _err(errors, f"{path}.zip_nro", "required when install_type is single_nro_zip")
        else:
            member = _check_zip_nro(obj["zip_nro"], f"{path}.zip_nro", errors)
    elif install_type == "nro" and "zip_nro" in obj:
        _err(errors, f"{path}.zip_nro", "forbidden when install_type is nro")
    elif "zip_nro" in obj:
        _check_zip_nro(obj["zip_nro"], f"{path}.zip_nro", errors)

    _check_rfc3339(obj.get("last_verified_at"), f"{path}.last_verified_at", errors)

    if repo_slug:
        ok, reason = check_repo_and_asset_eligibility(
            repo_slug,
            asset_name=asset_name,
            target_rel=target,
            member_path=member,
            platform=obj.get("platform") if isinstance(obj.get("platform"), str) else "",
        )
        if not ok:
            _err(errors, path, f"ineligible ({reason})")
    return package_id


def _check_kaihen(value: Any, errors: list[str]) -> None:
    obj = _require_object(value, "kaihen", errors)
    if obj is None:
        return
    _check_keys(obj, KAIHEN_KEYS, KAIHEN_KEYS, "kaihen", errors)
    if obj.get("repo_slug") != "ouncebrew/kaihen":
        _err(errors, "kaihen.repo_slug", "must be ouncebrew/kaihen")
    if "github_repo_id" in obj and (not _is_int(obj["github_repo_id"]) or obj["github_repo_id"] < 1):
        _err(errors, "kaihen.github_repo_id", "must be an integer >= 1")
    if obj.get("canonical_repo_url") != "https://github.com/ouncebrew/kaihen":
        _err(errors, "kaihen.canonical_repo_url", "must be https://github.com/ouncebrew/kaihen")
    releases = obj.get("releases")
    if releases != []:
        _err(errors, "kaihen.releases", "must be an empty array")


def _check_manual_update(obj: dict, path: str, errors: list[str]) -> list[str]:
    reason = obj.get("reason")
    if not isinstance(reason, str) or not 1 <= len(reason) <= 256 or any(ord(ch) < 32 or ord(ch) == 127 for ch in reason):
        _err(errors, f"{path}.reason", "must be a single line of 1 to 256 characters")
    targets = obj.get("targets")
    if not isinstance(targets, list) or not 1 <= len(targets) <= 16:
        _err(errors, f"{path}.targets", "must contain 1 to 16 NRO paths")
        return []
    keys = []
    for target in targets:
        normalized = normalized_authorized_nro_target(target) if isinstance(target, str) else None
        if (normalized is None or normalized != target
                or not all(SD_SEGMENT.fullmatch(segment) for segment in target.split("/"))
                or not check_repo_and_asset_eligibility("example/example", target_rel=target)[0]):
            _err(errors, f"{path}.targets", "must contain only normalized authorized NRO paths")
        else:
            keys.append(target.lower())
    if len(keys) != len(set(keys)):
        _err(errors, f"{path}.targets", "must contain unique NRO paths")
    return keys


def validate_catalog(document: Any) -> list[str]:
    """Validate a parsed v1/catalog.json document. Returns a list of errors."""
    errors: list[str] = []
    obj = _require_object(document, "catalog", errors)
    if obj is None:
        return errors
    _check_keys(obj, CATALOG_TOP_KEYS, CATALOG_REQUIRED_KEYS, "catalog", errors)
    version = obj.get("schema_version")
    if version != 1:
        _err(errors, "catalog.schema_version", "must be integer 1")
    _check_rfc3339(obj.get("generated_at"), "catalog.generated_at", errors)

    packages = obj.get("packages")
    ids: list[str] = []
    if not isinstance(packages, list):
        _err(errors, "catalog.packages", "must be an array")
    else:
        for index, package in enumerate(packages):
            package_id = _check_package(package, index, errors)
            if package_id is not None:
                ids.append(package_id)
        duplicate, in_order = _duplicate_and_order(ids)
        if duplicate:
            _err(errors, "catalog.packages", "package_id values must be unique")
        if not in_order:
            _err(errors, "catalog.packages", "packages must be sorted by package_id")
    if "kaihen" in obj:
        _check_kaihen(obj["kaihen"], errors)
    if "manual_updates" in obj:
        rows = obj["manual_updates"]
        if not isinstance(rows, list):
            _err(errors, "catalog.manual_updates", "must be an array")
        else:
            repos = set()
            repo_ids = set()
            targets = set()
            for index, row in enumerate(rows):
                path = f"catalog.manual_updates[{index}]"
                row = _require_object(row, path, errors)
                if row is None:
                    continue
                if row.keys() != MANUAL_UPDATE_KEYS:
                    _err(errors, path, "expected repo_slug, github_repo_id, reason, and targets")
                slug, repo_id = row.get("repo_slug"), row.get("github_repo_id")
                if (not is_repo_slug(slug) or slug.lower() in repos or
                    not check_repo_and_asset_eligibility(slug)[0]):
                    _err(errors, f"{path}.repo_slug", "must be a unique eligible repository")
                else:
                    repos.add(slug.lower())
                if not _is_int(repo_id) or repo_id < 1 or repo_id in repo_ids:
                    _err(errors, f"{path}.github_repo_id", "must be a unique positive repository ID")
                else:
                    repo_ids.add(repo_id)
                paths = _check_manual_update(row, path, errors)
                if targets.intersection(paths):
                    _err(errors, f"{path}.targets", "must be unique across manual update records")
                targets.update(paths)
    return errors


def validate_sources(document: Any) -> list[str]:
    errors: list[str] = []
    obj = _require_object(document, "sources", errors)
    if obj is None:
        return errors
    _check_keys(obj, SOURCES_TOP_KEYS, frozenset(), "sources", errors)
    if obj.get("schema_version") != 1:
        _err(errors, "sources.schema_version", "must be integer 1")
    entries = obj.get("sources")
    if not isinstance(entries, list):
        _err(errors, "sources.sources", "must be an array")
        return errors
    ids: list[str] = []
    pairs: list[tuple[int, str]] = []
    for index, entry in enumerate(entries):
        path = f"sources[{index}]"
        item = _require_object(entry, path, errors)
        if item is None:
            continue
        _check_keys(item, SOURCE_KEYS, SOURCE_REQUIRED, path, errors)
        package_id = _check_package_id(item.get("package_id"), path, errors)
        if package_id is not None:
            ids.append(package_id)
        repo_id = item.get("github_repo_id")
        if not _is_int(repo_id) or repo_id < 1:
            _err(errors, f"{path}.github_repo_id", "must be an integer >= 1")
            repo_id = None
        slug = _check_repo_identity(item, path, errors)
        _check_rfc3339(item.get("added_at"), f"{path}.added_at", errors)
        if "notes" in item and not isinstance(item["notes"], str):
            _err(errors, f"{path}.notes", "must be a string")
        if slug:
            ok, reason = check_repo_and_asset_eligibility(slug)
            if not ok:
                _err(errors, path, f"ineligible ({reason})")
        if package_id is not None and repo_id is not None:
            pairs.append((repo_id, package_id))
    duplicate, in_order = _duplicate_and_order(ids)
    if duplicate:
        _err(errors, "sources", "package_id values must be unique")
    if not in_order:
        _err(errors, "sources", "sources must be sorted by package_id")
    if len(pairs) != len(set(pairs)):
        _err(errors, "sources", "(github_repo_id, package_id) pairs must be unique")
    return errors


def _override_package(obj: dict[str, Any], path: str, errors: list[str]) -> None:
    keys = obj.keys()
    forbidden = [] if keys.isdisjoint(FORBIDDEN_OVERRIDE_KEYS) else sorted(keys & FORBIDDEN_OVERRIDE_KEYS)
    if forbidden:
        _err(errors, path, f"must not duplicate upstream fields {forbidden}")
    unknown = [] if keys <= OVERRIDE_KEYS else sorted(keys - OVERRIDE_KEYS - FORBIDDEN_OVERRIDE_KEYS)
    if unknown:
        _err(errors, path, f"unknown fields {unknown}")
    if "manual_update" in obj:
        rule = _require_object(obj["manual_update"], f"{path}.manual_update", errors)
        if rule is not None:
            if rule.keys() != MANUAL_UPDATE_RULE_KEYS:
                _err(errors, f"{path}.manual_update", "expected reason and targets")
            _check_manual_update(rule, f"{path}.manual_update", errors)
    if "asset_glob" in obj and (not isinstance(obj["asset_glob"], str) or not obj["asset_glob"]):
        _err(errors, f"{path}.asset_glob", "must be a non-empty string")
    if "channel" in obj and obj["channel"] not in CHANNELS:
        _err(errors, f"{path}.channel", "must be stable, prerelease, or rolling")
    install_type = obj.get("install_type")
    if "install_type" in obj and install_type not in OVERRIDE_INSTALL_TYPES:
        _err(errors, f"{path}.install_type", "must be nro, single_nro_zip, or managed_resource_zip")
    member = ""
    if "zip_nro_member" in obj:
        raw = obj["zip_nro_member"]
        if not isinstance(raw, str) or not _archive_nro_member(raw):
            _err(errors, f"{path}.zip_nro_member", "must be a clean archive-relative .nro path")
        else:
            member = raw
    target = ""
    if "default_target_rel" in obj:
        raw_target = obj["default_target_rel"]
        normalized = normalized_authorized_nro_target(raw_target) if isinstance(raw_target, str) else None
        if normalized is None or normalized != raw_target:
            _err(errors, f"{path}.default_target_rel", "must be an authorized normalized switch NRO path")
        else:
            target = raw_target
    if "identity_aliases" in obj:
        _check_aliases(obj["identity_aliases"], f"{path}.identity_aliases", errors)
    if "excluded" in obj and not isinstance(obj["excluded"], bool):
        _err(errors, f"{path}.excluded", "must be a boolean")
    if obj.get("excluded") is True:
        reason = obj.get("exclusion_reason")
        if not isinstance(reason, str) or not reason:
            _err(errors, f"{path}.exclusion_reason", "required non-empty string when excluded is true")
    elif "exclusion_reason" in obj and (not isinstance(obj["exclusion_reason"], str) or not obj["exclusion_reason"]):
        _err(errors, f"{path}.exclusion_reason", "must be a non-empty string")
    if "managed_resource_layout" in obj and not isinstance(obj["managed_resource_layout"], dict):
        _err(errors, f"{path}.managed_resource_layout", "must be an object")
    if member or target:
        ok, reason = check_repo_and_asset_eligibility("example/example", target_rel=target, member_path=member)
        if not ok:
            _err(errors, path, f"ineligible ({reason})")


def validate_overrides(document: Any, known_package_ids: set[str] | None = None) -> list[str]:
    """Validate overrides.json, including source package cross-references when provided."""
    errors: list[str] = []
    obj = _require_object(document, "overrides", errors)
    if obj is None:
        return errors
    _check_keys(obj, OVERRIDES_TOP_KEYS, frozenset(), "overrides", errors)
    if obj.get("schema_version") != 1:
        _err(errors, "overrides.schema_version", "must be integer 1")

    overrides = obj.get("overrides")
    if not isinstance(overrides, dict):
        _err(errors, "overrides.overrides", "must be an object")
    else:
        for key in overrides:
            path = f"overrides.{key}"
            if PACKAGE_ID.fullmatch(key) is None and (not is_repo_slug(key) or key != key.lower()):
                _err(errors, path, "key must be a package_id or a lowercase repo_slug")
            elif known_package_ids is not None and PACKAGE_ID.fullmatch(key) and key not in known_package_ids:
                _err(errors, path, "package_id is not in sources.json")
            item = _require_object(overrides[key], path, errors)
            if item is not None:
                _override_package(item, path, errors)

    excluded = obj.get("excluded_repos", {})
    if "excluded_repos" in obj and not isinstance(excluded, dict):
        _err(errors, "overrides.excluded_repos", "must be an object")
        return errors
    if isinstance(excluded, dict):
        for key, value in excluded.items():
            path = f"excluded_repos.{key}"
            if not is_repo_slug(key) or key != key.lower():
                _err(errors, path, "key must be a lowercase owner/repo")
            item = _require_object(value, path, errors)
            if item is None:
                continue
            _check_keys(item, EXCLUDED_REPO_KEYS, frozenset(), path, errors)
            reason = item.get("reason")
            if not isinstance(reason, str) or not reason:
                _err(errors, f"{path}.reason", "must be a non-empty string")
    return errors


def _source_package_ids(document: Any) -> set[str] | None:
    if not isinstance(document, dict):
        return None
    entries = document.get("sources")
    if not isinstance(entries, list):
        return None
    ids: set[str] = set()
    for entry in entries:
        if isinstance(entry, dict) and isinstance(entry.get("package_id"), str):
            ids.add(entry["package_id"])
    return ids


def check_repo_files(schema_path: Path = SCHEMA_PATH, sources_path: Path = SOURCES_PATH,
                     overrides_path: Path = OVERRIDES_PATH) -> list[str]:
    errors: list[str] = []
    schema = _load_json(schema_path)
    errors.extend(f"schema: {item}" if not item.startswith("schema") else item for item in validate_schema_document(schema))
    sources = _load_json(sources_path)
    errors.extend(validate_sources(sources))
    overrides = _load_json(overrides_path)
    known = _source_package_ids(sources)
    errors.extend(validate_overrides(overrides, known_package_ids=known if known else None))
    return errors


def validate_catalog_file(path: Path) -> list[str]:
    return validate_catalog(_load_json(path))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Validate KaiUpdater catalog documents")
    parser.add_argument("--check-repo-files", action="store_true",
                        help="validate catalog/schema/v1.schema.json, catalog/sources.json, and catalog/overrides.json")
    parser.add_argument("--catalog", type=Path, help="validate a v1/catalog.json file")
    args = parser.parse_args(argv)
    if not args.check_repo_files and args.catalog is None:
        parser.error("pass --check-repo-files and/or --catalog")

    errors: list[str] = []
    try:
        if args.check_repo_files:
            errors.extend(check_repo_files())
        if args.catalog is not None:
            errors.extend(validate_catalog_file(args.catalog))
    except ValidationError as exc:
        errors.extend(exc.errors)
    if errors:
        for item in errors:
            print(item, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
