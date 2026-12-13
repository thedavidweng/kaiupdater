"""GitHub metadata access and bounded release-asset downloads for discovery."""

from __future__ import annotations

import json
import shutil
import tempfile
import threading
import urllib.error
import urllib.request
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Protocol
from urllib.parse import urlsplit

GITHUB_API = "https://api.github.com"
MAX_DOWNLOAD_BYTES = 64 * 1024 * 1024
REQUEST_TIMEOUT_SECONDS = 30.0
USER_AGENT = "KaiUpdater-catalog-discovery"


class DiscoveryError(Exception):
    """A discovery run cannot produce a trustworthy report."""


@dataclass(frozen=True)
class RepoMetadata:
    github_repo_id: int
    full_name: str
    html_url: str
    archived: bool
    disabled: bool


@dataclass(frozen=True)
class ReleaseAsset:
    name: str
    download_url: str
    size: int
    content_type: str = ""


@dataclass(frozen=True)
class ReleaseSummary:
    release_id: int
    tag: str
    draft: bool
    prerelease: bool
    assets: tuple[ReleaseAsset, ...]


class RepoMetadataProvider(Protocol):
    """Injectable GitHub view used by the auditor."""

    def repo_by_slug(self, owner: str, repo: str) -> RepoMetadata | None:
        """Metadata for owner/repo, or None when the slug is missing or inaccessible."""

    def repo_by_id(self, github_repo_id: int) -> RepoMetadata | None:
        """Metadata for an immutable repository id, or None when inaccessible."""

    def releases(self, owner: str, repo: str) -> list[ReleaseSummary]:
        """Up to five newest releases, drafts included so the caller can skip them."""

    def download(self, url: str, dest: Path, limit: int) -> None:
        """Write at most `limit` bytes of a release asset to dest."""


def _json_int(value: Any, default: int = 0) -> int:
    return value if isinstance(value, int) and not isinstance(value, bool) else default


def _json_bool(value: Any) -> bool:
    return value if isinstance(value, bool) else False


class GitHubHttpProvider:
    """GitHub REST metadata with bounded downloads, caching, and rate-limit awareness.

    Repository metadata, release lists, and assets are memoized for the life of
    one provider. Assets are stored in one temporary per-run directory and are
    removed by close() or context-manager exit.
    """

    def __init__(self, token: str = "", timeout: float = REQUEST_TIMEOUT_SECONDS) -> None:
        self._token = token
        self._timeout = timeout
        self._tempdir = tempfile.TemporaryDirectory(prefix="kaiupdater-asset-cache-")
        self._asset_cache: dict[str, Path] = {}
        self._asset_inflight: dict[str, dict[str, Any]] = {}
        self._asset_lock = threading.Lock()
        self._next_asset_index = 0
        self._repo_slug_cache: dict[tuple[str, str], RepoMetadata | None] = {}
        self._repo_id_cache: dict[int, RepoMetadata | None] = {}
        self._releases_cache: dict[tuple[str, str], list[ReleaseSummary]] = {}
        self._memo_inflight: dict[tuple[str, Any], dict[str, Any]] = {}
        self._memo_lock = threading.Lock()
        self._closed = False

    def __enter__(self) -> "GitHubHttpProvider":
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        self._asset_cache.clear()
        self._tempdir.cleanup()

    def repo_by_slug(self, owner: str, repo: str) -> RepoMetadata | None:
        key = (owner.lower(), repo.lower())

        def load() -> RepoMetadata | None:
            payload = self._get_json(f"/repos/{owner}/{repo}", missing_ok=True)
            return _metadata_from_payload(payload)

        return self._memoized("repo_slug", key, self._repo_slug_cache, load)

    def repo_by_id(self, github_repo_id: int) -> RepoMetadata | None:
        def load() -> RepoMetadata | None:
            payload = self._get_json(f"/repositories/{github_repo_id}", missing_ok=True)
            return _metadata_from_payload(payload)

        return self._memoized("repo_id", github_repo_id, self._repo_id_cache, load)

    def releases(self, owner: str, repo: str) -> list[ReleaseSummary]:
        key = (owner.lower(), repo.lower())

        def load() -> list[ReleaseSummary]:
            payload = self._get_json(f"/repos/{owner}/{repo}/releases?per_page=5", missing_ok=True)
            if not isinstance(payload, list):
                return []
            summaries: list[ReleaseSummary] = []
            for item in payload:
                if not isinstance(item, dict):
                    continue
                assets: list[ReleaseAsset] = []
                raw_assets = item.get("assets")
                if isinstance(raw_assets, list):
                    for asset in raw_assets:
                        if not isinstance(asset, dict):
                            continue
                        name = asset.get("name")
                        url = asset.get("browser_download_url")
                        if not isinstance(name, str) or not isinstance(url, str):
                            continue
                        content_type = asset.get("content_type")
                        assets.append(
                            ReleaseAsset(
                                name=name,
                                download_url=url,
                                size=_json_int(asset.get("size")),
                                content_type=content_type if isinstance(content_type, str) else "",
                            )
                        )
                tag = item.get("tag_name")
                summaries.append(
                    ReleaseSummary(
                        release_id=_json_int(item.get("id")),
                        tag=tag if isinstance(tag, str) else "",
                        draft=_json_bool(item.get("draft")),
                        prerelease=_json_bool(item.get("prerelease")),
                        assets=tuple(assets),
                    )
                )
            return summaries

        return list(self._memoized("releases", key, self._releases_cache, load))

    def zip_members(self, asset: ReleaseAsset) -> list[str] | None:
        try:
            path = self._cached_asset(asset.download_url, MAX_DOWNLOAD_BYTES)
        except DiscoveryError:
            return None
        return _zip_member_names(path)

    def download(self, url: str, dest: Path, limit: int) -> None:
        cached = self._cached_asset(url, limit)
        if cached.stat().st_size > limit:
            raise DiscoveryError(f"asset exceeded {limit} bytes: {url}")
        dest.parent.mkdir(parents=True, exist_ok=True)
        if dest.absolute() != cached.absolute():
            shutil.copyfile(cached, dest)

    def _cached_asset(self, url: str, limit: int) -> Path:
        with self._asset_lock:
            cached = self._asset_cache.get(url)
            if cached is not None and cached.is_file():
                return cached
            state = self._asset_inflight.get(url)
            owner = state is None
            if owner:
                state = {"event": threading.Event(), "error": None}
                self._asset_inflight[url] = state
                asset_index = self._next_asset_index
                self._next_asset_index += 1
        assert state is not None
        if owner:
            path = Path(self._tempdir.name) / f"asset-{asset_index}.bin"
            error: BaseException | None = None
            try:
                self._download_uncached(url, path, limit)
            except BaseException as exc:
                error = exc
            if error is not None:
                try:
                    path.unlink(missing_ok=True)
                except OSError:
                    pass
            with self._asset_lock:
                if error is None:
                    self._asset_cache[url] = path
                state["error"] = error
                self._asset_inflight.pop(url, None)
                state["event"].set()
            if error is not None:
                raise error
            return path
        state["event"].wait()
        if state["error"] is not None:
            raise state["error"]
        with self._asset_lock:
            cached = self._asset_cache.get(url)
        if cached is None:
            raise DiscoveryError(f"asset download failed: {url}")
        return cached

    def _download_uncached(self, url: str, dest: Path, limit: int) -> None:
        split = urlsplit(url)
        if split.scheme.lower() != "https":
            raise DiscoveryError(f"refusing non-HTTPS asset URL: {url}")
        request = urllib.request.Request(url, headers=self._headers(accept="application/octet-stream"))
        try:
            with urllib.request.urlopen(request, timeout=self._timeout) as response:
                _note_rate_limit(response.headers)
                _write_bounded(response, dest, limit, url)
        except urllib.error.HTTPError as exc:
            _note_rate_limit(exc.headers)
            raise DiscoveryError(f"asset download failed ({exc.code}): {url}") from exc
        except urllib.error.URLError as exc:
            raise DiscoveryError(f"asset download failed: {url}") from exc

    def _memoized(
        self,
        namespace: str,
        key: Any,
        cache: dict[Any, Any],
        loader: Callable[[], Any],
    ) -> Any:
        memo_key = (namespace, key)
        with self._memo_lock:
            if key in cache:
                return cache[key]
            state = self._memo_inflight.get(memo_key)
            owner = state is None
            if owner:
                state = {"event": threading.Event(), "error": None}
                self._memo_inflight[memo_key] = state
        assert state is not None
        if owner:
            error: BaseException | None = None
            result: Any = None
            try:
                result = loader()
            except BaseException as exc:
                error = exc
            with self._memo_lock:
                if error is None:
                    cache[key] = result
                state["error"] = error
                self._memo_inflight.pop(memo_key, None)
                state["event"].set()
            if error is not None:
                raise error
            return result
        state["event"].wait()
        if state["error"] is not None:
            raise state["error"]
        with self._memo_lock:
            return cache[key]

    def _get_json(self, path: str, missing_ok: bool) -> Any:
        request = urllib.request.Request(GITHUB_API + path, headers=self._headers())
        try:
            with urllib.request.urlopen(request, timeout=self._timeout) as response:
                _note_rate_limit(response.headers)
                body = response.read()
        except urllib.error.HTTPError as exc:
            _note_rate_limit(exc.headers)
            if missing_ok and exc.code in (404, 451):
                return None
            if exc.code in (403, 429):
                raise DiscoveryError(f"GitHub API rate limited or forbidden for {path} ({exc.code})") from exc
            raise DiscoveryError(f"GitHub API request failed for {path} ({exc.code})") from exc
        except urllib.error.URLError as exc:
            raise DiscoveryError(f"GitHub API request failed for {path}") from exc
        try:
            return json.loads(body.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise DiscoveryError(f"GitHub API returned invalid JSON for {path}") from exc

    def _headers(self, accept: str = "application/vnd.github+json") -> dict[str, str]:
        headers = {
            "Accept": accept,
            "User-Agent": USER_AGENT,
            "X-GitHub-Api-Version": "2022-11-28",
        }
        if self._token:
            headers["Authorization"] = f"Bearer {self._token}"
        return headers


def _metadata_from_payload(payload: Any) -> RepoMetadata | None:
    if not isinstance(payload, dict):
        return None
    repo_id = _json_int(payload.get("id"))
    full_name = payload.get("full_name")
    html_url = payload.get("html_url")
    if repo_id < 1:
        return None
    if not isinstance(full_name, str) or not isinstance(html_url, str):
        return None
    return RepoMetadata(
        github_repo_id=repo_id,
        full_name=full_name,
        html_url=html_url,
        archived=_json_bool(payload.get("archived")),
        disabled=_json_bool(payload.get("disabled")),
    )


def _write_bounded(response: Any, dest: Path, limit: int, url: str) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    remaining = limit
    with dest.open("wb") as handle:
        while remaining > 0:
            chunk = response.read(min(64 * 1024, remaining))
            if not chunk:
                break
            handle.write(chunk)
            remaining -= len(chunk)
        extra = response.read(1)
    if extra:
        raise DiscoveryError(f"asset exceeded {limit} bytes: {url}")


def _zip_member_names(path: Path) -> list[str] | None:
    try:
        with zipfile.ZipFile(path) as handle:
            return [info.filename for info in handle.infolist() if not info.is_dir()]
    except (zipfile.BadZipFile, OSError):
        return None


def _note_rate_limit(headers: Any) -> None:
    if headers is None:
        return
    remaining = headers.get("X-RateLimit-Remaining") if hasattr(headers, "get") else None
    if remaining is None:
        return
    try:
        left = int(remaining)
    except (TypeError, ValueError):
        return
    if left <= 0:
        raise DiscoveryError("GitHub API rate limit exhausted")
