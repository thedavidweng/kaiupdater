"""Parsing helpers for untrusted community discovery feeds."""

from __future__ import annotations

import re
from dataclasses import dataclass
from urllib.parse import unquote, urlsplit

from tools.catalog.schema_validator import PACKAGE_ID

_SLUG_CHARS = re.compile(r"[^a-z0-9._-]+")
_GITHUB_HOSTS = frozenset({"github.com", "www.github.com"})

_HEADER_ALIASES = {
    "name": "name",
    "open source": "url",
    "url": "url",
    "repository": "url",
    "repo": "url",
    "download": "download_type",
    "download type": "download_type",
    "category": "category",
    "author": "author",
    "type": "entry_type",
    "entry type": "entry_type",
}


@dataclass(frozen=True)
class GithubRef:
    owner: str
    repo: str

    @property
    def repo_slug(self) -> str:
        return f"{self.owner}/{self.repo}"

    @property
    def canonical_repo_url(self) -> str:
        return f"https://github.com/{self.owner}/{self.repo}"


@dataclass(frozen=True)
class FeedEntry:
    name: str
    url: str
    download_type: str
    category: str
    author: str
    entry_type: str
    ref: GithubRef | None
    skip_reason: str


def normalize_github_url(raw_url: str) -> GithubRef | None:
    """Reduce a GitHub repository URL to (owner, repo), or None when it is not one."""
    if not isinstance(raw_url, str):
        return None
    text = raw_url.strip()
    if not text:
        return None
    split = urlsplit(text)
    if split.scheme.lower() != "https" or split.username or split.password:
        return None
    host = split.hostname or ""
    if host.lower() not in _GITHUB_HOSTS:
        return None
    parts = [unquote(part) for part in split.path.split("/") if part]
    if len(parts) < 2:
        return None
    owner, repo = parts[0], parts[1]
    if repo.endswith(".git"):
        repo = repo[: -len(".git")]
    ref = GithubRef(owner, repo)
    if not _slug_ok(ref.repo_slug):
        return None
    return ref


def _slug_ok(slug: str) -> bool:
    from tools.catalog.schema_validator import REPO_SLUG

    return REPO_SLUG.fullmatch(slug) is not None


def parse_feed_markdown(markdown: str) -> list[FeedEntry]:
    """Extract hblist-style Markdown table rows."""
    entries: list[FeedEntry] = []
    headers: list[str] | None = None
    for raw_line in markdown.splitlines():
        line = raw_line.strip()
        if not line.startswith("|"):
            headers = None
            continue
        cells = _split_row(line)
        if not cells or _is_separator(cells):
            continue
        if headers is None:
            headers = [_header_key(cell) for cell in cells]
            continue
        if len(cells) < len(headers):
            cells = cells + [""] * (len(headers) - len(cells))
        fields = {headers[index]: cells[index].strip() for index in range(len(headers))}
        url = _first_link(fields.get("url", "")) or fields.get("url", "")
        ref = normalize_github_url(url)
        skip = ""
        if url and ref is None:
            skip = "non-github or malformed repository URL"
        entries.append(
            FeedEntry(
                name=_strip_markup(fields.get("name", "")),
                url=url,
                download_type=_strip_markup(fields.get("download_type", "")),
                category=_strip_markup(fields.get("category", "")),
                author=_strip_markup(fields.get("author", "")),
                entry_type=_strip_markup(fields.get("entry_type", "")),
                ref=ref,
                skip_reason=skip,
            )
        )
    return entries


def _split_row(line: str) -> list[str]:
    text = line.strip()
    if text.startswith("|"):
        text = text[1:]
    if text.endswith("|"):
        text = text[:-1]
    return [cell.strip() for cell in text.split("|")]


def _is_separator(cells: list[str]) -> bool:
    return all(re.fullmatch(r":?-{3,}:?", cell.replace(" ", "")) is not None for cell in cells if cell)


def _header_key(cell: str) -> str:
    label = re.sub(r"\s+", " ", _strip_markup(cell)).strip().lower()
    return _HEADER_ALIASES.get(label, label)


def _first_link(cell: str) -> str:
    match = re.search(r"\[[^\]]*\]\(([^)]+)\)", cell)
    if match is None:
        return ""
    return match.group(1).strip()


def _strip_markup(value: str) -> str:
    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", value)
    return re.sub(r"\s+", " ", text).strip()


def package_id_for(name: str, repo: str, taken: set[str]) -> str:
    """Deterministic lowercase package id, disambiguated on collision."""
    base = _SLUG_CHARS.sub("-", name.lower()).strip("-._")
    base = re.sub(r"-{2,}", "-", base)
    if not base or PACKAGE_ID.fullmatch(base[:64]) is None:
        base = _SLUG_CHARS.sub("-", repo.lower()).strip("-._")
        base = re.sub(r"-{2,}", "-", base)
    base = base[:64]
    if not base or PACKAGE_ID.fullmatch(base) is None:
        base = "package"
    candidate = base
    suffix = 2
    while candidate in taken or PACKAGE_ID.fullmatch(candidate) is None:
        tail = f"-{suffix}"
        candidate = base[: 64 - len(tail)] + tail
        suffix += 1
    return candidate


def _ref_from_full_name(full_name: str) -> GithubRef | None:
    owner, sep, repo = full_name.partition("/")
    if not sep:
        return None
    ref = GithubRef(owner, repo)
    if not _slug_ok(ref.repo_slug):
        return None
    return ref
