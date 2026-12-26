"""Shared catalog validation primitives, eligibility rules, and path rules.

Path normalization mirrors `normalize_sdmc_relative_path` in
`src/core/repo_config.cpp`. Protected destinations mirror `is_protected_path`.
Authorized NRO targets follow the official hbmenu convention: `switch/<file>.nro`
or one subdirectory, `switch/<appdir>/<file>.nro`.
"""

from __future__ import annotations

from datetime import datetime, timezone
from functools import lru_cache
import re
from urllib.parse import unquote, urlsplit

PROTECTED_REPO_SLUGS = frozenset({
    "ouncebrew/kaihen", "ouncebrew/ounce-hbmenu", "ouncebrew/ounce-hbloader", "thedavidweng/kaiupdater",
})

RFC3339_RE = re.compile(r"^([0-9]{4})-([0-9]{2})-([0-9]{2})T([0-9]{2}):([0-9]{2}):([0-9]{2})Z$")
SHA256_HEX_RE = re.compile(r"^[0-9a-fA-F]{64}$")
REPO_SLUG_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
REPO_URL_RE = re.compile(r"^https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")

_PROTECTED_PATH_RE = re.compile(
    r"^(?:kaihen|atmosphere|bootloader|hbmenu\.nro|switch/hbmenu\.nro|switch/kaihen|"
    r"switch/kaiupdater/kaiupdater\.nro|switch/tmp|config/kaiupdater)(?:/|$)"
)
_PROTECTED_NAME_TOKENS = ("hbmenu.nro", "hbloader", "bootstrap.bin", "payload.bin", "ftpd-plugin")
_PLUGIN_OR_MODULE_SUFFIXES = (".nso", ".kip", ".ovl", ".so", ".a")
_PROTECTED_COMPONENT_SCREEN_RE = re.compile(
    r"hbmenu\.nro|hbloader|bootstrap\.bin|payload\.bin|ftpd-plugin|-plugin$|"
    r"\.(?:nso|kip|ovl|so|a)$|kaihen/(?:lib|plugins)/|atmosphere/contents/"
)
_ASCII_SPACE = " \t\n\v\f\r"
_UNSAFE_SD_CHARS_RE = re.compile(r"[\\\x00-\x1f\x7f|]")
_CONTROL_CHARS_RE = re.compile(r"[\x00-\x20\x7f]")
_MEMBER_CONTROL_CHARS_RE = re.compile(r"[\x00-\x1f\x7f]")
_GITHUB_HOSTS = frozenset({"github.com", "www.github.com"})
_DEFAULT_SELF_NRO_REL = "switch/kaiupdater/kaiupdater.nro"
_ASCII_LOWER_MAP = str.maketrans("ABCDEFGHIJKLMNOPQRSTUVWXYZ", "abcdefghijklmnopqrstuvwxyz")


def lower_ascii(value: str) -> str:
    return value.translate(_ASCII_LOWER_MAP)


def parse_rfc3339_utc(value: object) -> datetime | None:
    """Parse the catalog's fixed RFC3339 UTC shape without `strptime`."""
    if not isinstance(value, str):
        return None
    match = RFC3339_RE.fullmatch(value)
    if match is None:
        return None
    year, month, day, hour, minute, second = match.groups()
    try:
        return datetime(int(year), int(month), int(day), int(hour), int(minute), int(second), tzinfo=timezone.utc)
    except ValueError:
        return None


def is_sha256_hex(value: object, *, lowercase_only: bool = False) -> bool:
    """True for a 64-character hexadecimal SHA-256 string."""
    if not isinstance(value, str) or len(value) != 64:
        return False
    if lowercase_only and value != value.lower():
        return False
    return SHA256_HEX_RE.fullmatch(value) is not None


def is_repo_slug(value: object) -> bool:
    return isinstance(value, str) and REPO_SLUG_RE.fullmatch(value) is not None


def repo_slug_key(value: str) -> str:
    return value.lower()


def same_repo_slug(left: object, right: object) -> bool:
    return isinstance(left, str) and isinstance(right, str) and repo_slug_key(left) == repo_slug_key(right)


def split_repo_slug(value: object) -> tuple[str, str] | None:
    if not is_repo_slug(value):
        return None
    owner, _, repo = value.partition("/")
    return owner, repo


def canonical_repo_url(repo_slug: str) -> str:
    return "https://github.com/" + repo_slug


def repo_url_matches_slug(repo_slug: object, canonical_url: object) -> bool:
    if not is_repo_slug(repo_slug) or not isinstance(canonical_url, str) or REPO_URL_RE.fullmatch(canonical_url) is None:
        return False
    return canonical_url.lower() == canonical_repo_url(repo_slug).lower()


def parse_https_url(value: object, *, case_insensitive_scheme: bool = False,
                    reject_control_chars: bool = False):
    if not isinstance(value, str) or not value:
        return None
    if reject_control_chars and _CONTROL_CHARS_RE.search(value):
        return None
    try:
        parts = urlsplit(value)
    except ValueError:
        return None
    scheme = parts.scheme.lower() if case_insensitive_scheme else parts.scheme
    if scheme != "https":
        return None
    return parts


def url_host_allowed(parts, hosts: frozenset[str], *, use_netloc: bool = False) -> bool:
    if use_netloc:
        return parts.netloc.lower() in hosts
    return (parts.hostname or "").lower() in hosts


def github_repo_parts_from_url(raw_url: object) -> tuple[str, str] | None:
    """Reduce a GitHub repository URL to `(owner, repo)`."""
    if not isinstance(raw_url, str):
        return None
    text = raw_url.strip()
    if not text:
        return None
    split = parse_https_url(text, case_insensitive_scheme=True)
    if split is None or split.username or split.password:
        return None
    if not url_host_allowed(split, _GITHUB_HOSTS):
        return None
    parts = [unquote(part) for part in split.path.split("/") if part]
    if len(parts) < 2:
        return None
    owner, repo = parts[0], parts[1]
    if repo.endswith(".git"):
        repo = repo[:-len(".git")]
    return (owner, repo) if is_repo_slug(f"{owner}/{repo}") else None


def normalize_sd_rel_path(raw_path: str) -> str | None:
    """SD-relative path, or None for unsafe input; `sdmc:/` normalizes to an empty string."""
    if not isinstance(raw_path, str):
        return None
    raw = raw_path.strip(_ASCII_SPACE)
    if not raw or _UNSAFE_SD_CHARS_RE.search(raw):
        return None

    colon = raw.find(":")
    if colon != -1:
        if lower_ascii(raw[:colon]) != "sdmc":
            return None
        raw = raw[colon + 1:]

    raw = raw.lstrip("/")
    if not raw:
        return ""

    segments: list[str] = []
    for segment in raw.split("/"):
        if segment == "..":
            return None
        if segment and segment != ".":
            segments.append(segment)
    return "/".join(segments)


@lru_cache(maxsize=16)
def _self_path_lower(self_nro_rel: str) -> str:
    normalized = normalize_sd_rel_path(self_nro_rel)
    return lower_ascii(normalized if normalized is not None else self_nro_rel)


def _is_protected_normalized(rel: str, self_lower: str) -> bool:
    lower = lower_ascii(rel)
    if not lower or _PROTECTED_PATH_RE.search(lower):
        return True
    return bool(self_lower) and lower == self_lower


def is_protected_sd_path(raw_or_rel_path: str, self_nro_rel: str = _DEFAULT_SELF_NRO_REL) -> bool:
    """True for Protected Paths and for inputs that fail SD normalization."""
    rel = normalize_sd_rel_path(raw_or_rel_path)
    if rel is None:
        return True
    return _is_protected_normalized(rel, _self_path_lower(self_nro_rel))


@lru_cache(maxsize=1024)
def _nro_target_status(raw_or_rel_path: str, self_nro_rel: str) -> tuple[str, str | None]:
    rel = normalize_sd_rel_path(raw_or_rel_path)
    if rel is None or not rel:
        return "protected", rel
    if _is_protected_normalized(rel, _self_path_lower(self_nro_rel)):
        return "protected", rel
    parts = rel.split("/")
    filename = parts[-1]
    if (len(parts) not in (2, 3) or parts[0] != "switch" or not filename.endswith(".nro")
            or (len(parts) == 3 and lower_ascii(parts[1]) == "hbmenu.nro")):
        return "unauthorized", rel
    return "authorized", rel


def normalized_authorized_nro_target(raw_or_rel_path: str, self_nro_rel: str = _DEFAULT_SELF_NRO_REL) -> str | None:
    """Normalized target path when authorized, otherwise None."""
    status, rel = _nro_target_status(raw_or_rel_path, self_nro_rel)
    return rel if status == "authorized" else None


def is_authorized_nro_target(raw_or_rel_path: str) -> bool:
    """True only for a non-protected `switch/*.nro` or `switch/<dir>/*.nro` path."""
    return normalized_authorized_nro_target(raw_or_rel_path) is not None


def _is_protected_component_name(name: str) -> str | None:
    lower = name.lower()
    if not lower or _PROTECTED_COMPONENT_SCREEN_RE.search(lower) is None:
        return None
    filename = lower.replace("\\", "/").rsplit("/", 1)[-1]
    for token in _PROTECTED_NAME_TOKENS:
        if token in filename:
            return token
    if filename.endswith("-plugin"):
        return filename
    if filename.endswith(_PLUGIN_OR_MODULE_SUFFIXES):
        return next(suffix for suffix in _PLUGIN_OR_MODULE_SUFFIXES if filename.endswith(suffix))
    slash_lower = "/" + lower
    if filename.endswith(".nro") and "/kaihen/lib/" in slash_lower:
        return "kaihen/lib"
    for fragment in ("kaihen/plugins", "atmosphere/contents"):
        if f"/{fragment}/" in slash_lower or lower.startswith(fragment + "/"):
            return fragment
    return None


def _unsafe_member_path(member_path: str) -> str | None:
    if not isinstance(member_path, str) or not member_path:
        return "member_path is empty"
    if "\\" in member_path or member_path.startswith("/") or ":" in member_path:
        return "member_path is absolute or uses a separator or scheme"
    if _MEMBER_CONTROL_CHARS_RE.search(member_path):
        return "member_path contains a control character"
    parts = member_path.split("/")
    if any(part in ("", ".", "..") for part in parts):
        return "member_path contains an empty, '.' or '..' segment"
    if not parts[-1].endswith(".nro"):
        return "member_path must end with .nro"
    reason = _is_protected_component_name(member_path)
    if reason is not None:
        return f"member_path names a protected component ({reason})"
    return None


def check_repo_and_asset_eligibility(
    repo_slug: str,
    asset_name: str = "",
    target_rel: str = "",
    member_path: str = "",
    platform: str = "switch2",
) -> tuple[bool, str]:
    """Reject protected repos, components, platforms, and destinations."""
    if not isinstance(repo_slug, str) or "/" not in repo_slug:
        return False, "repo_slug is not owner/repo"
    slug = repo_slug.strip()
    if slug.lower() in PROTECTED_REPO_SLUGS:
        return False, f"protected repository {slug}"
    repo_reason = _is_protected_component_name(slug)
    if repo_reason is not None:
        return False, f"repository names a protected component ({repo_reason})"

    if platform != "switch2":
        return False, f"platform {platform!r} is not switch2"

    if asset_name:
        asset_reason = _is_protected_component_name(asset_name)
        if asset_reason is not None:
            return False, f"asset names a protected component ({asset_reason})"

    if target_rel:
        status, _rel = _nro_target_status(target_rel, _DEFAULT_SELF_NRO_REL)
        if status == "protected":
            return False, f"target_rel is protected: {target_rel}"
        if status != "authorized":
            return False, f"target_rel is not an authorized switch NRO path: {target_rel}"
        target_reason = _is_protected_component_name(target_rel)
        if target_reason is not None:
            return False, f"target_rel names a protected component ({target_reason})"

    if member_path:
        member_error = _unsafe_member_path(member_path)
        if member_error is not None:
            return False, member_error

    return True, ""
