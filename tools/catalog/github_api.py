"""GitHub release metadata and bounded downloads for the catalog publisher."""

from __future__ import annotations

import base64
from dataclasses import dataclass
import hashlib
from http.client import HTTPException
import json
from pathlib import Path
import re
import threading
from urllib.error import HTTPError, URLError
from urllib.parse import quote, urlsplit
from urllib.request import HTTPRedirectHandler, Request, build_opener

from tools.catalog.eligibility import parse_https_url, url_host_allowed

API = "https://api.github.com"
API_HOSTS = frozenset({"api.github.com"})
ASSET_HOSTS = frozenset({
    "github.com", "objects.githubusercontent.com", "release-assets.githubusercontent.com",
    "codeload.github.com",
})
MAX_ARTIFACT_BYTES = 256 * 1024 * 1024
CHUNK_SIZE = 128 * 1024
TIMEOUT = 30
PAGE_INFO = "pageInfo { hasNextPage endCursor }"
ASSET_FIELDS = "id name size digest downloadUrl updatedAt url"
RELEASE_FIELDS = f"""
    id databaseId tagName name isDraft isPrerelease publishedAt
    releaseAssets(first: 50) {{ nodes {{ {ASSET_FIELDS} }} {PAGE_INFO} }}
"""
REPO_FIELDS = "databaseId nameWithOwner url isArchived isDisabled"
RELEASE_ARGS = "first: 10, orderBy: {field: CREATED_AT, direction: DESC}"


class GitHubError(Exception):
    def __init__(self, message: str, *, transient: bool = False):
        super().__init__(message)
        self.transient = transient


@dataclass(frozen=True)
class Asset:
    id: int
    name: str
    size: int
    digest: str | None
    download_url: str
    updated_at: str


@dataclass(frozen=True)
class Release:
    id: int
    tag: str
    title: str
    draft: bool
    prerelease: bool
    published_at: str | None
    assets: list[Asset]


@dataclass(frozen=True)
class Repository:
    database_id: int
    full_name: str
    url: str
    archived: bool
    disabled: bool
    releases: list[Release]


def decode_asset_id(node_id: str, repo_id: int) -> int:
    """Decode GitHub's ReleaseAsset tuple [0, repository ID, asset ID]."""
    prefix, separator, encoded = node_id.partition("_")
    if prefix != "RA" or not separator:
        raise ValueError("unsupported ReleaseAsset node ID")
    data = base64.b64decode(encoded + "=" * (-len(encoded) % 4), altchars=b"-_", validate=True)
    if data[:2] != b"\x93\x00":
        raise ValueError("unsupported ReleaseAsset tuple")
    values = []
    offset = 2
    for _ in range(2):
        if offset >= len(data):
            raise ValueError("truncated ReleaseAsset tuple")
        marker = data[offset]
        offset += 1
        if marker < 0x80:
            values.append(marker)
            continue
        width = {0xCC: 1, 0xCD: 2, 0xCE: 4, 0xCF: 8}.get(marker, 0)
        if not width or offset + width > len(data):
            raise ValueError("invalid unsigned ReleaseAsset identifier")
        values.append(int.from_bytes(data[offset:offset + width], "big"))
        offset += width
    if offset != len(data) or values[0] != repo_id or values[1] < 1:
        raise ValueError("ReleaseAsset tuple does not match repository")
    return values[1]


def require_https_host(url: str, hosts: frozenset[str]) -> None:
    try:
        urlsplit(url)
    except ValueError as exc:
        raise GitHubError("invalid HTTPS URL") from exc
    parts = parse_https_url(url, reject_control_chars=True)
    if parts is None or not url_host_allowed(parts, hosts, use_netloc=True):
        raise GitHubError("URL is outside the allowed HTTPS hosts")


def copy_bounded_and_hash(stream, output, max_bytes: int, chunk_size: int = CHUNK_SIZE) -> tuple[int, str, bool]:
    """Copy at most `max_bytes`, returning size, SHA-256, and whether the cap held. Output may be None."""
    digest = hashlib.sha256()
    size = 0
    buffer = bytearray(chunk_size)
    view = memoryview(buffer)
    while count := stream.readinto(buffer):
        size += count
        if size > max_bytes:
            return size, digest.hexdigest(), False
        chunk = view[:count]
        digest.update(chunk)
        if output is not None:
            output.write(chunk)
    return size, digest.hexdigest(), True


class AllowedRedirects(HTTPRedirectHandler):
    def __init__(self, hosts: frozenset[str]):
        self.hosts = hosts

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        require_https_host(newurl, self.hosts)
        redirected = super().redirect_request(req, fp, code, msg, headers, newurl)
        if redirected and urlsplit(req.full_url).hostname != urlsplit(newurl).hostname:
            redirected.remove_header("Authorization")
        return redirected


def _http_error(exc: HTTPError) -> GitHubError:
    with exc:
        rate_limit = (exc.code == 429 or
                      exc.headers.get("X-RateLimit-Remaining") == "0" or
                      exc.headers.get("Retry-After") is not None)
        if exc.code == 403 and not rate_limit:
            rate_limit = b"rate limit" in exc.read(8192).lower()
    return GitHubError(f"GitHub HTTP {exc.code}" + (" (rate limit)" if rate_limit else ""),
                       transient=rate_limit or exc.code == 408 or 500 <= exc.code < 600)


class GitHubClient:
    def __init__(self, token: str | None, rest_cache: dict):
        self.token = token
        self.rest_cache = rest_cache
        self.api_opener = build_opener(AllowedRedirects(API_HOSTS))
        self.asset_opener = build_opener(AllowedRedirects(ASSET_HOSTS))
        self._owner_thread = threading.current_thread()
        self._tls = threading.local()
        self._lock = threading.Lock()
        self.binary_downloads = 0
        self.manifest_downloads = 0

    def _thread_asset_opener(self):
        if threading.current_thread() is self._owner_thread:
            return self.asset_opener
        opener = getattr(self._tls, "asset_opener", None)
        if opener is None:
            opener = build_opener(AllowedRedirects(ASSET_HOSTS))
            self._tls.asset_opener = opener
        return opener

    def _request_json(self, url: str, data: bytes | None = None, cached: dict | None = None):
        require_https_host(url, API_HOSTS)
        request = Request(url, data=data, headers={"Accept": "application/vnd.github+json",
                                                   "User-Agent": "KaiUpdater-catalog"})
        if self.token:
            request.add_header("Authorization", f"Bearer {self.token}")
        if data is not None:
            request.add_header("Content-Type", "application/json")
        if cached is not None and cached.get("etag"):
            request.add_header("If-None-Match", cached["etag"])
        try:
            with self.api_opener.open(request, timeout=TIMEOUT) as response:
                return {
                    "data": json.load(response),
                    "etag": response.headers.get("ETag"),
                    "next": self._next_link(response.headers.get("Link", "")),
                }
        except HTTPError as exc:
            if exc.code == 304 and cached is not None:
                exc.close()
                return cached
            raise _http_error(exc) from exc
        except (URLError, HTTPException, OSError, ValueError) as exc:
            raise GitHubError(f"GitHub API request failed ({type(exc).__name__})",
                              transient=True) from exc

    @staticmethod
    def _next_link(link: str) -> str | None:
        match = re.search(r'<([^>]+)>;\s*rel="next"', link)
        return match[1] if match else None

    def _graphql(self, query: str, variables: dict | None = None) -> dict:
        body = json.dumps({"query": query, "variables": variables or {}}).encode()
        return self._request_json(f"{API}/graphql", body)["data"]

    def _graphql_page(self, query: str, **variables):
        result = self._graphql(query, variables)
        if result.get("errors"):
            raise GitHubError("GitHub GraphQL pagination failed")
        return result["data"]

    def _graphql_release(self, node: dict, repo_id: int) -> Release:
        connection = node["releaseAssets"]
        assets = list(connection["nodes"])
        while connection["pageInfo"]["hasNextPage"]:
            data = self._graphql_page(f"""
                query($id: ID!, $cursor: String!) {{
                    node(id: $id) {{ ... on Release {{
                        releaseAssets(first: 50, after: $cursor) {{
                            nodes {{ {ASSET_FIELDS} }} {PAGE_INFO}
                        }}
                    }} }}
                }}
            """, id=node["id"], cursor=connection["pageInfo"]["endCursor"])
            connection = data["node"]["releaseAssets"]
            assets.extend(connection["nodes"])
        return Release(node["databaseId"], node["tagName"], node["name"] or "",
                       node["isDraft"], node["isPrerelease"], node["publishedAt"], [
            Asset(decode_asset_id(asset["id"], repo_id), asset["name"], asset["size"],
                  asset["digest"], asset["downloadUrl"], asset["updatedAt"])
            for asset in assets
        ])

    def _graphql_repository(self, node: dict, slug: str) -> Repository:
        connection = node["releases"]
        releases = list(connection["nodes"])
        while connection["pageInfo"]["hasNextPage"]:
            owner, name = slug.split("/")
            data = self._graphql_page(f"""
                query($owner: String!, $name: String!, $cursor: String!) {{
                    repository(owner: $owner, name: $name) {{
                        releases({RELEASE_ARGS}, after: $cursor) {{
                            nodes {{ {RELEASE_FIELDS} }} {PAGE_INFO}
                        }}
                    }}
                }}
            """, owner=owner, name=name, cursor=connection["pageInfo"]["endCursor"])
            connection = data["repository"]["releases"]
            releases.extend(connection["nodes"])
        repo_id = node["databaseId"]
        return Repository(repo_id, node["nameWithOwner"], node["url"], node["isArchived"],
                          node["isDisabled"], [self._graphql_release(r, repo_id) for r in releases])

    def _graphql_batch(self, slugs: list[str]) -> dict[str, Repository]:
        fields = []
        for index, slug in enumerate(slugs):
            owner, name = map(json.dumps, slug.split("/"))
            fields.append(f"""
                repo{index}: repository(owner: {owner}, name: {name}) {{
                    {REPO_FIELDS}
                    releases({RELEASE_ARGS}) {{ nodes {{ {RELEASE_FIELDS} }} {PAGE_INFO} }}
                }}
            """)
        result = self._graphql("query {" + "".join(fields) + "}")
        errors = result.get("errors", [])
        if any(not error.get("path") for error in errors):
            return {}
        affected = {error["path"][0] for error in errors}
        repositories = {}
        for index, slug in enumerate(slugs):
            alias = f"repo{index}"
            node = (result.get("data") or {}).get(alias)
            if alias in affected or node is None:
                continue
            try:
                repositories[slug] = self._graphql_repository(node, slug)
            except (GitHubError, KeyError, ValueError, TypeError, IndexError):
                # Unsupported node IDs and partial connections are resolved by REST.
                continue
        return repositories

    def _rest_page(self, url: str) -> dict:
        with self._lock:
            cached = self.rest_cache.get(url)
        page = self._request_json(url, cached=cached)
        with self._lock:
            if page["etag"]:
                self.rest_cache[url] = page
            else:
                self.rest_cache.pop(url, None)
        return page

    def _rest_repository(self, slug: str) -> Repository:
        url = f"{API}/repos/{quote(slug)}"
        repo = self._rest_page(url)["data"]
        next_page = f"{url}/releases?per_page=20"
        nodes = []
        while next_page:
            page = self._rest_page(next_page)
            nodes.extend(page["data"])
            next_page = page["next"]
        releases = []
        for release in sorted(nodes, key=lambda node: node["created_at"], reverse=True):
            assets = [
                Asset(a["id"], a["name"], a["size"], a.get("digest"),
                      a["browser_download_url"], a["updated_at"])
                for a in release["assets"]
            ]
            releases.append(Release(release["id"], release["tag_name"], release["name"] or "",
                                    release["draft"], release["prerelease"],
                                    release["published_at"], assets))
        return Repository(repo["id"], repo["full_name"], repo["html_url"], repo["archived"],
                          repo["disabled"], releases)

    def repositories(self, slugs: list[str]) -> dict[str, Repository | GitHubError]:
        repositories = {}
        for offset in range(0, len(slugs), 15):
            batch = slugs[offset:offset + 15]
            if self.token:
                try:
                    repositories.update(self._graphql_batch(batch))
                except GitHubError:
                    pass
            for slug in batch:
                if slug not in repositories:
                    try:
                        repositories[slug] = self._rest_repository(slug)
                    except GitHubError as exc:
                        repositories[slug] = exc
                    except (KeyError, TypeError) as exc:
                        repositories[slug] = GitHubError(
                            f"invalid GitHub REST response ({type(exc).__name__})", transient=True)
        return repositories

    def download(self, url: str, destination: Path, max_bytes: int = MAX_ARTIFACT_BYTES,
                 *, manifest: bool = False) -> tuple[int, str]:
        require_https_host(url, ASSET_HOSTS)
        request = Request(url, headers={"User-Agent": "KaiUpdater-catalog"})
        with self._lock:
            if manifest:
                self.manifest_downloads += 1
            else:
                self.binary_downloads += 1
        try:
            with self._thread_asset_opener().open(request, timeout=TIMEOUT) as response:
                length = response.headers.get("Content-Length")
                if length is not None and int(length) > max_bytes:
                    raise GitHubError("artifact exceeds byte cap")
                with destination.open("wb") as output:
                    size, digest, within_cap = copy_bounded_and_hash(response, output, max_bytes)
                if not within_cap:
                    raise GitHubError("artifact exceeds byte cap")
                if length is not None and size != int(length):
                    raise GitHubError("incomplete artifact download", transient=True)
        except HTTPError as exc:
            raise _http_error(exc) from exc
        except (URLError, HTTPException, OSError, ValueError) as exc:
            raise GitHubError(f"artifact download failed ({type(exc).__name__})",
                              transient=True) from exc
        return size, digest
