"""Offline tests for Track A discovery and the repository trust boundary."""

from __future__ import annotations

import io
import json
import os
import struct
import sys
import tempfile
import threading
import time
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.catalog.discover import (  # noqa: E402
    DiscoveryError,
    GitHubHttpProvider,
    ReleaseAsset,
    ReleaseSummary,
    RepoMetadata,
    discover,
    normalize_github_url,
    parse_feed_markdown,
    reconcile_pr_state,
)
from tools.catalog.schema_validator import validate_sources  # noqa: E402

WHEN = "2026-11-28T00:00:00Z"
NRO_INSPECT = REPO_ROOT / "build-host" / "nro-inspect"

HBLIST = """
# List
| Name | Open Source | Download | Category | Author | Type |
|---|---|---|---|---|---|
| OunceShell | [Yes](https://github.com/kurumuz/ounceshell/) | Bundled | Tools | kurumuz | Application |
| FTPD Plugin | [Yes](https://github.com/NerdsMcGee/kaihen-ftpd-plugin) | GitHub | Tools | NerdsMcGee | Plugin |
| Moonlight | [Yes](https://gitlab.com/Azkali/moonlight-nx2) | GitLab | Streaming | Azkali | Application |
| Checkpoint | [Yes](https://github.com/wowilookgood/Checkpoint/) | GitHub | Tools | FlagBrew | Application |
| RetroArch | [Yes](https://github.com/NerdsMcGee/retroarch-s2) | GitHub | Emulation | libretro | Application |
| OpenRCT2 | [Yes](https://github.com/souldbminerr/OpenRCT2-Switch) | GitHub | Games | Souldbminer | Application |
| Donut | [Yes](https://github.com/Rix565/ouncedonut/) | GitHub | Fun | Rix565 | Application |
| KaiHEN | [Yes](https://github.com/ouncebrew/kaihen) | GitHub | Tools | ouncebrew | Application |
| Blocked App | [Yes](https://github.com/example/blocked-app) | GitHub | Tools | Example | Application |
| Bad Link | [Yes](http://github.com/example/insecure) | GitHub | Tools | Example | Application |
"""


def _nro_bytes() -> bytes:
    nro_size = 0x10000
    aset_size = 0x38
    nacp_size = 0x4000
    data = bytearray(nro_size + aset_size + nacp_size)
    struct.pack_into("<I", data, 4, 0x80)
    struct.pack_into("<4sII", data, 0x10, b"NRO0", 0, nro_size)
    struct.pack_into("<4s", data, 0x80, b"MOD0")
    struct.pack_into(
        "<4sII4sII4sII",
        data,
        0x9C,
        b"EXT0",
        0,
        0,
        b"OUN0",
        2,
        1,
        b"LNY2",
        2,
        0,
    )
    struct.pack_into("<4sI6Q", data, nro_size, b"ASET", 0, 0, 0, aset_size, nacp_size, 0, 0)
    return bytes(data)


class FakeProvider:
    def __init__(self) -> None:
        self.repos: dict[str, RepoMetadata] = {}
        self.by_id: dict[int, RepoMetadata] = {}
        self.release_map: dict[str, list[ReleaseSummary]] = {}
        self.members: dict[str, list[str] | None] = {}
        self.blobs: dict[str, bytes] = {}

    def add(self, repo_id: int, full_name: str, *, archived: bool = False, disabled: bool = False) -> RepoMetadata:
        metadata = RepoMetadata(
            github_repo_id=repo_id,
            full_name=full_name,
            html_url=f"https://github.com/{full_name}",
            archived=archived,
            disabled=disabled,
        )
        self.repos[full_name.lower()] = metadata
        self.by_id[repo_id] = metadata
        return metadata

    def repo_by_slug(self, owner: str, repo: str) -> RepoMetadata | None:
        return self.repos.get(f"{owner}/{repo}".lower())

    def repo_by_id(self, github_repo_id: int) -> RepoMetadata | None:
        return self.by_id.get(github_repo_id)

    def releases(self, owner: str, repo: str) -> list[ReleaseSummary]:
        return list(self.release_map.get(f"{owner}/{repo}".lower(), []))

    def zip_members(self, asset: ReleaseAsset) -> list[str] | None:
        return self.members.get(asset.name)

    def download(self, url: str, dest: Path, limit: int) -> None:
        blob = self.blobs[url]
        if len(blob) > limit:
            raise AssertionError("download over limit")
        dest.write_bytes(blob)


class CountingProvider(FakeProvider):
    def __init__(self, latency: float = 0.0) -> None:
        super().__init__()
        self.latency = latency
        self.calls: dict[tuple[str, object], int] = {}
        self.download_calls: dict[str, int] = {}
        self._lock = threading.Lock()

    def _count(self, kind: str, key: object) -> None:
        with self._lock:
            self.calls[(kind, key)] = self.calls.get((kind, key), 0) + 1
        if self.latency:
            time.sleep(self.latency)

    def repo_by_slug(self, owner: str, repo: str) -> RepoMetadata | None:
        self._count("slug", f"{owner}/{repo}".lower())
        return super().repo_by_slug(owner, repo)

    def repo_by_id(self, github_repo_id: int) -> RepoMetadata | None:
        self._count("id", github_repo_id)
        return super().repo_by_id(github_repo_id)

    def releases(self, owner: str, repo: str) -> list[ReleaseSummary]:
        self._count("releases", f"{owner}/{repo}".lower())
        return super().releases(owner, repo)

    def download(self, url: str, dest: Path, limit: int) -> None:
        with self._lock:
            self.download_calls[url] = self.download_calls.get(url, 0) + 1
        super().download(url, dest, limit)


def _asset(name: str, url: str = "https://github.com/example/app/releases/download/v1/app.nro") -> ReleaseAsset:
    return ReleaseAsset(name=name, download_url=url, size=4096)


def _release(*assets: ReleaseAsset, draft: bool = False) -> ReleaseSummary:
    return ReleaseSummary(release_id=7, tag="v1.0.0", draft=draft, prerelease=False, assets=tuple(assets))


def _sources(*entries: dict) -> dict:
    return {"schema_version": 1, "sources": list(entries)}


def _overrides(excluded: dict[str, str] | None = None) -> dict:
    document: dict = {"schema_version": 1, "overrides": {}}
    if excluded:
        document["excluded_repos"] = {key: {"reason": value} for key, value in excluded.items()}
    return document


def _source(package_id: str, repo_id: int, slug: str) -> dict:
    return {
        "package_id": package_id,
        "github_repo_id": repo_id,
        "repo_slug": slug,
        "canonical_repo_url": f"https://github.com/{slug}",
        "added_at": WHEN,
    }


class NormalizeTests(unittest.TestCase):
    def test_strips_tail_and_rejects_other_hosts(self) -> None:
        ref = normalize_github_url("https://github.com/Rix565/ouncedonut/")
        self.assertIsNotNone(ref)
        assert ref is not None
        self.assertEqual(ref.repo_slug, "Rix565/ouncedonut")
        self.assertEqual(ref.canonical_repo_url, "https://github.com/Rix565/ouncedonut")
        git_suffix = normalize_github_url("https://github.com/Rix565/ouncedonut.git")
        self.assertIsNotNone(git_suffix)
        assert git_suffix is not None
        self.assertEqual(git_suffix.repo_slug, "Rix565/ouncedonut")
        self.assertEqual(
            normalize_github_url("https://github.com/Rix565/ouncedonut/releases/tag/v1").repo_slug
            if normalize_github_url("https://github.com/Rix565/ouncedonut/releases/tag/v1")
            else "",
            "Rix565/ouncedonut",
        )
        self.assertIsNone(normalize_github_url("https://gitlab.com/Azkali/moonlight-nx2"))
        self.assertIsNone(normalize_github_url("http://github.com/example/insecure"))
        self.assertIsNone(normalize_github_url("https://github.com/only-owner"))


class FeedDiscoveryTests(unittest.TestCase):
    def test_hblist_filters_and_manual_review(self) -> None:
        provider = FakeProvider()
        provider.add(1, "kurumuz/ounceshell")
        provider.add(2, "wowilookgood/Checkpoint")
        provider.add(3, "NerdsMcGee/retroarch-s2")
        provider.add(4, "souldbminerr/OpenRCT2-Switch")
        provider.add(5, "Rix565/ouncedonut")
        provider.add(6, "example/blocked-app")
        provider.release_map["kurumuz/ounceshell"] = []
        provider.release_map["wowilookgood/checkpoint"] = [_release(_asset("bootstrap.bin"))]
        provider.release_map["nerdsmcgee/retroarch-s2"] = [
            _release(_asset("retroarch.zip", "https://github.com/NerdsMcGee/retroarch-s2/releases/download/v1/retroarch.zip"))
        ]
        provider.members["retroarch.zip"] = ["retroarch.nro", "assets/font.ttf", "info/retroarch.info"]
        provider.release_map["souldbminerr/openrct2-switch"] = [
            _release(_asset("openrct2.zip", "https://github.com/souldbminerr/OpenRCT2-Switch/releases/download/v1/openrct2.zip"))
        ]
        provider.members["openrct2.zip"] = ["openrct2.nro", "openrct2/data.park"]
        provider.release_map["rix565/ouncedonut"] = [_release(_asset("Donut.nro"))]
        provider.release_map["example/blocked-app"] = [_release(_asset("Blocked.nro"))]

        from datetime import datetime, timezone

        document, report = discover(
            sources=_sources(),
            overrides=_overrides({"example/blocked-app": "maintainer excluded"}),
            markdown=HBLIST,
            provider=provider,
            now=datetime(2026, 11, 28, tzinfo=timezone.utc),
        )

        non_github = {item["name"] for item in report.skipped_non_github}
        self.assertIn("Moonlight", non_github)
        self.assertIn("Bad Link", non_github)
        reasons = {item["repo_slug"]: item["reason"] for item in report.skipped}
        self.assertIn("Plugin", reasons["NerdsMcGee/kaihen-ftpd-plugin"])
        self.assertIn("protected", reasons["ouncebrew/kaihen"])
        self.assertEqual(reasons["example/blocked-app"], "maintainer excluded")
        self.assertIn("no non-draft releases", reasons["kurumuz/ounceshell"])
        self.assertIn("no eligible", reasons["wowilookgood/Checkpoint"])
        manual = {item["repo_slug"] for item in report.manual_override_candidates}
        self.assertIn("NerdsMcGee/retroarch-s2", manual)
        self.assertIn("souldbminerr/OpenRCT2-Switch", manual)
        self.assertEqual([item["package_id"] for item in document["sources"]], ["donut"])
        self.assertEqual(document["sources"][0]["github_repo_id"], 5)
        self.assertEqual(validate_sources(document), [])

    def test_eligible_nro_is_sorted_and_keeps_repo_id(self) -> None:
        provider = FakeProvider()
        provider.add(20, "Rix565/ouncedonut")
        provider.add(10, "ave/zeta-app")
        provider.add(15, "Example/Middle")
        provider.release_map["rix565/ouncedonut"] = [_release(_asset("Donut.nro"))]
        provider.release_map["ave/zeta-app"] = [_release(_asset("Zeta.nro"))]
        markdown = """
| Name | Open Source | Download | Category | Author | Type |
|---|---|---|---|---|---|
| Donut | [Yes](https://github.com/Rix565/ouncedonut) | GitHub | Fun | Rix | Application |
| Zeta | [Yes](https://github.com/ave/zeta-app) | GitHub | Tools | Ave | Application |
"""
        document, report = discover(
            sources=_sources(_source("middle", 15, "Example/Middle")),
            overrides=_overrides(),
            markdown=markdown,
            provider=provider,
        )
        provider.by_id[15] = RepoMetadata(15, "Example/Middle", "https://github.com/Example/Middle", False, False)
        ids = [item["package_id"] for item in document["sources"]]
        self.assertEqual(ids, ["donut", "middle", "zeta"])
        added = {item["package_id"]: item["github_repo_id"] for item in report.proposed_additions}
        self.assertEqual(added, {"donut": 20, "zeta": 10})
        self.assertEqual(validate_sources(document), [])


class TrustBoundaryTests(unittest.TestCase):
    def test_rename_proposes_slug_update(self) -> None:
        provider = FakeProvider()
        provider.add(42, "new-org/renamed-app")
        document, report = discover(
            sources=_sources(_source("renamed-app", 42, "old-org/old-app")),
            overrides=_overrides(),
            markdown="",
            provider=provider,
        )
        self.assertEqual(len(report.proposed_renames), 1)
        proposal = report.proposed_renames[0]
        self.assertEqual(proposal["kind"], "repo_renamed_or_transferred")
        self.assertEqual(proposal["from_repo_slug"], "old-org/old-app")
        self.assertEqual(proposal["to_repo_slug"], "new-org/renamed-app")
        self.assertIn("not auto-merge", proposal["review"])
        self.assertEqual(document["sources"][0]["github_repo_id"], 42)
        self.assertEqual(document["sources"][0]["repo_slug"], "new-org/renamed-app")
        self.assertEqual(report.trust_alerts, [])

    def test_replacement_does_not_overwrite_repo_id(self) -> None:
        provider = FakeProvider()
        provider.repos["old-org/old-app"] = RepoMetadata(
            99,
            "old-org/old-app",
            "https://github.com/old-org/old-app",
            False,
            False,
        )
        document, report = discover(
            sources=_sources(_source("old-app", 42, "old-org/old-app")),
            overrides=_overrides(),
            markdown="",
            provider=provider,
        )
        self.assertEqual(len(report.trust_alerts), 1)
        alert = report.trust_alerts[0]
        self.assertEqual(alert["kind"], "repo_id_mismatch")
        self.assertEqual(alert["severity"], "high")
        self.assertEqual(alert["expected_github_repo_id"], 42)
        self.assertEqual(alert["observed_github_repo_id"], 99)
        self.assertEqual(document["sources"][0]["github_repo_id"], 42)
        self.assertEqual(document["sources"][0]["repo_slug"], "old-org/old-app")
        self.assertTrue(any("missing or inaccessible" in item["reason"] for item in report.warnings))


class InspectTests(unittest.TestCase):
    def test_nro_inspect_confirms_switch2(self) -> None:
        if not NRO_INSPECT.is_file():
            self.skipTest("build-host/nro-inspect is not built")
        provider = FakeProvider()
        provider.add(8, "Rix565/ouncedonut")
        url = "https://github.com/Rix565/ouncedonut/releases/download/v1/Donut.nro"
        provider.release_map["rix565/ouncedonut"] = [_release(_asset("Donut.nro", url))]
        provider.blobs[url] = _nro_bytes()
        markdown = """
| Name | Open Source | Type |
|---|---|---|
| Donut | [Yes](https://github.com/Rix565/ouncedonut) | Application |
"""
        document, report = discover(
            sources=_sources(),
            overrides=_overrides(),
            markdown=markdown,
            provider=provider,
            nro_inspect_bin=NRO_INSPECT,
        )
        self.assertEqual([item["package_id"] for item in report.proposed_additions], ["donut"])
        self.assertEqual(validate_sources(document), [])

        provider.blobs[url] = b"not an nro"
        document, report = discover(
            sources=_sources(),
            overrides=_overrides(),
            markdown=markdown,
            provider=provider,
            nro_inspect_bin=NRO_INSPECT,
        )
        self.assertEqual(document["sources"], [])
        self.assertTrue(report.skipped)


class ApiCallOptimizationTests(unittest.TestCase):
    def test_unchanged_repos_skip_repo_id_lookup_without_changing_warnings(self) -> None:
        provider = CountingProvider()
        provider.add(1, "Example/Current")
        provider.add(2, "new-org/renamed-app")
        provider.repos["old-org/hijacked-app"] = RepoMetadata(
            99,
            "old-org/hijacked-app",
            "https://github.com/old-org/hijacked-app",
            False,
            False,
        )
        provider.add(4, "Example/Archived", archived=True)

        _document, report = discover(
            sources=_sources(
                _source("current", 1, "Example/Current"),
                _source("renamed-app", 2, "old-org/old-app"),
                _source("hijacked-app", 3, "old-org/hijacked-app"),
                _source("archived", 4, "Example/Archived"),
            ),
            overrides=_overrides(),
            markdown="",
            provider=provider,
        )

        self.assertEqual(provider.calls.get(("slug", "example/current")), 1)
        self.assertIsNone(provider.calls.get(("id", 1)))
        self.assertEqual(provider.calls.get(("slug", "old-org/old-app")), 1)
        self.assertEqual(provider.calls.get(("id", 2)), 1)
        self.assertEqual(provider.calls.get(("slug", "old-org/hijacked-app")), 1)
        self.assertEqual(provider.calls.get(("id", 3)), 1)
        self.assertEqual(provider.calls.get(("slug", "example/archived")), 1)
        self.assertIsNone(provider.calls.get(("id", 4)))

        self.assertEqual(len(report.proposed_renames), 1)
        self.assertEqual(report.proposed_renames[0]["to_repo_slug"], "new-org/renamed-app")
        self.assertEqual(len(report.trust_alerts), 1)
        self.assertEqual(report.trust_alerts[0]["kind"], "repo_id_mismatch")
        reasons = [item["reason"] for item in report.warnings]
        self.assertIn("repository is missing or inaccessible; source kept for human review", reasons)
        self.assertIn("repository is archived; source kept for human review", reasons)


class AssetCacheTests(unittest.TestCase):
    def test_single_nro_zip_is_downloaded_once_across_partition_and_inspect(self) -> None:
        blob_io = io.BytesIO()
        with zipfile.ZipFile(blob_io, "w") as archive:
            archive.writestr("switch/cached/cached.nro", _nro_bytes())
        blob = blob_io.getvalue()
        url = "https://github.com/example/cached/releases/download/v1/cached.zip"

        class CachedProvider(GitHubHttpProvider):
            def __init__(self) -> None:
                super().__init__()
                self.downloads = 0
                self._download_lock = threading.Lock()

            def repo_by_slug(self, owner: str, repo: str) -> RepoMetadata | None:
                return RepoMetadata(7, "example/cached", "https://github.com/example/cached", False, False)

            def releases(self, owner: str, repo: str) -> list[ReleaseSummary]:
                return [_release(_asset("cached.zip", url))]

            def _download_uncached(self, download_url: str, dest: Path, limit: int) -> None:
                with self._download_lock:
                    self.downloads += 1
                self.assert_less_equal(len(blob), limit)
                dest.write_bytes(blob)

            def assert_less_equal(self, left: int, right: int) -> None:
                if left > right:
                    raise AssertionError("download over limit")

        markdown = """
| Name | Open Source | Type |
|---|---|---|
| Cached | [Yes](https://github.com/example/cached) | Application |
"""
        with tempfile.TemporaryDirectory() as directory:
            inspector = Path(directory) / "nro-inspect"
            inspector.write_text(
                "#!/usr/bin/env python3\n"
                "import json\n"
                "print(json.dumps({'valid_nro': True, 'platform': 'switch2'}))\n",
                encoding="utf-8",
            )
            os.chmod(inspector, 0o755)
            provider = CachedProvider()
            try:
                with patch("tools.catalog.discovery_provider.shutil.copyfile") as copyfile:
                    document, report = discover(
                        sources=_sources(),
                        overrides=_overrides(),
                        markdown=markdown,
                        provider=provider,
                        nro_inspect_bin=inspector,
                    )
                copyfile.assert_not_called()
            finally:
                provider.close()

        self.assertEqual(provider.downloads, 1)
        self.assertEqual([item["package_id"] for item in report.proposed_additions], ["cached"])
        self.assertEqual([item["package_id"] for item in document["sources"]], ["cached"])


    def test_rejected_oversized_zip_leaves_no_partial_cache_file(self) -> None:
        class OversizedProvider(GitHubHttpProvider):
            def __init__(self) -> None:
                super().__init__()
                self.downloads = 0

            def _download_uncached(self, download_url: str, dest: Path, limit: int) -> None:
                self.downloads += 1
                dest.write_bytes(b"partial")
                raise DiscoveryError(f"asset exceeded {limit} bytes: {download_url}")

        provider = OversizedProvider()
        asset = _asset("huge.zip", "https://github.com/example/huge/releases/download/v1/huge.zip")
        try:
            for _ in range(3):
                self.assertIsNone(provider.zip_members(asset))
            self.assertEqual(provider.downloads, 3)
            self.assertEqual(list(Path(provider._tempdir.name).iterdir()), [])
        finally:
            provider.close()

    def test_concurrent_cached_asset_paths_share_one_download(self) -> None:
        blob = b"cached-asset"
        url = "https://github.com/example/shared/releases/download/v1/shared.nro"

        class SlowProvider(GitHubHttpProvider):
            def __init__(self) -> None:
                super().__init__()
                self.downloads = 0
                self._download_lock = threading.Lock()

            def _download_uncached(self, download_url: str, dest: Path, limit: int) -> None:
                with self._download_lock:
                    self.downloads += 1
                time.sleep(0.02)
                dest.write_bytes(blob)

        provider = SlowProvider()
        paths: list[Path] = []
        contents: list[bytes] = []
        errors: list[BaseException] = []
        lock = threading.Lock()

        def load() -> None:
            try:
                path = provider.cached_asset_path(url, len(blob))
                data = path.read_bytes()
                with lock:
                    paths.append(path)
                    contents.append(data)
            except BaseException as exc:
                with lock:
                    errors.append(exc)

        threads = [threading.Thread(target=load) for _ in range(6)]
        try:
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
        finally:
            provider.close()

        self.assertEqual(errors, [])
        self.assertEqual(provider.downloads, 1)
        self.assertEqual(len(set(paths)), 1)
        self.assertEqual(contents, [blob] * 6)

    def test_zip_member_extraction_is_capped(self) -> None:
        from tools.catalog.asset_inspector import _extract_single_nro

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = root / "big.zip"
            with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as output:
                output.writestr("switch/big.nro", b"x" * 2048)
            with patch("tools.catalog.asset_inspector.MAX_DOWNLOAD_BYTES", 1024):
                self.assertIsNone(_extract_single_nro(archive, root))


class ParallelDeterminismTests(unittest.TestCase):
    def test_workers_four_produces_byte_identical_report_to_workers_one(self) -> None:
        from datetime import datetime, timezone

        def build_provider() -> CountingProvider:
            provider = CountingProvider()
            for index in range(6):
                slug = f"example/existing-{index}"
                provider.add(100 + index, slug)
            for index in range(8):
                slug = f"example/feed-{index}"
                provider.add(200 + index, slug)
                url = f"https://github.com/example/feed-{index}/releases/download/v1/feed-{index}.nro"
                provider.release_map[slug] = [_release(_asset(f"feed-{index}.nro", url))]
            return provider

        sources = _sources(*[_source(f"existing-{index}", 100 + index, f"example/existing-{index}") for index in range(6)])
        rows = "\n".join(
            f"| Feed {index} | [Yes](https://github.com/example/feed-{index}) | Application |" for index in range(8)
        )
        markdown = f"""
| Name | Open Source | Type |
|---|---|---|
{rows}
"""
        moment = datetime(2026, 11, 28, tzinfo=timezone.utc)
        document_one, report_one = discover(
            sources=sources,
            overrides=_overrides(),
            markdown=markdown,
            provider=build_provider(),
            now=moment,
            workers=1,
        )
        document_four, report_four = discover(
            sources=sources,
            overrides=_overrides(),
            markdown=markdown,
            provider=build_provider(),
            now=moment,
            workers=4,
        )

        self.assertEqual(report_one, report_four)
        self.assertEqual(
            json.dumps(report_one.to_dict(), sort_keys=True),
            json.dumps(report_four.to_dict(), sort_keys=True),
        )
        self.assertEqual(json.dumps(document_one, sort_keys=True), json.dumps(document_four, sort_keys=True))


def build_benchmark_case(existing_count: int = 91, feed_count: int = 20, latency: float = 0.005):
    provider = CountingProvider(latency=latency)
    entries = []
    for index in range(existing_count):
        slug = f"example/existing-{index}"
        provider.add(1000 + index, slug)
        entries.append(_source(f"existing-{index}", 1000 + index, slug))
    rows = []
    for index in range(feed_count):
        slug = f"example/feed-{index}"
        provider.add(2000 + index, slug)
        url = f"https://github.com/example/feed-{index}/releases/download/v1/feed-{index}.nro"
        provider.release_map[slug] = [_release(_asset(f"feed-{index}.nro", url))]
        rows.append(f"| Feed {index} | [Yes](https://github.com/{slug}) | Application |")
    markdown = "| Name | Open Source | Type |\n|---|---|---|\n" + "\n".join(rows) + "\n"
    return provider, _sources(*entries), markdown


class ParseShapeTests(unittest.TestCase):
    def test_rows_carry_table_metadata(self) -> None:
        entries = parse_feed_markdown(HBLIST)
        by_name = {item.name: item for item in entries}
        self.assertEqual(by_name["Checkpoint"].category, "Tools")
        self.assertEqual(by_name["Checkpoint"].author, "FlagBrew")
        self.assertEqual(by_name["Checkpoint"].download_type, "GitHub")
        self.assertEqual(by_name["Checkpoint"].ref.repo_slug if by_name["Checkpoint"].ref else "", "wowilookgood/Checkpoint")
        self.assertIsNone(by_name["Moonlight"].ref)
        dumped = json.dumps([entry.name for entry in entries])
        self.assertNotIn("\\u2014", dumped)


class RepeatedRunReconciliationTests(unittest.TestCase):
    def test_reconcile_deep_copies_override_values(self) -> None:
        nested = {
            "default_target_rel": "switch/example.nro",
            "identity_aliases": [{"normalized_title": "example", "normalized_author": "author"}],
        }
        _merged_sources, merged_overrides = reconcile_pr_state(
            main_sources=_sources(),
            main_overrides={"schema_version": 1, "overrides": {"example": nested}},
            base_sources=_sources(),
            base_overrides={"schema_version": 1, "overrides": {}},
            pr_sources=_sources(),
            pr_overrides={"schema_version": 1, "overrides": {}},
        )

        merged_overrides["overrides"]["example"]["identity_aliases"][0]["normalized_title"] = "mutated"
        self.assertEqual(nested["identity_aliases"][0]["normalized_title"], "example")

    def test_repeated_runs_preserve_human_edits_rejections_and_main_approvals(self) -> None:
        provider = FakeProvider()
        provider.add(8, "Rix565/ouncedonut")
        provider.add(9, "souldbminerr/bad-apple-switch")
        provider.add(10, "example/concurrent-main")
        donut_url = "https://github.com/Rix565/ouncedonut/releases/download/v1/Donut.nro"
        apple_url = "https://github.com/souldbminerr/bad-apple-switch/releases/download/v1/bad-apple.nro"
        provider.release_map["rix565/ouncedonut"] = [_release(_asset("Donut.nro", donut_url))]
        provider.release_map["souldbminerr/bad-apple-switch"] = [_release(_asset("bad-apple.nro", apple_url))]
        feed_md = """
| Name | Open Source | Type |
|---|---|---|
| Donut | [Yes](https://github.com/Rix565/ouncedonut) | Application |
| Bad Apple! | [Yes](https://github.com/souldbminerr/bad-apple-switch) | Application |
"""
        base_sources = _sources()
        base_overrides = _overrides()

        # Run 1 opens the PR proposing donut + bad-apple.
        pr_sources_run1, report_run1 = discover(
            sources=base_sources,
            overrides=base_overrides,
            markdown=feed_md,
            provider=provider,
        )
        self.assertEqual([item["package_id"] for item in report_run1.proposed_additions], ["donut", "bad-apple"])

        # Human edits the open PR branch:
        # 1. Renames package_id "donut" -> "ouncedonut", customizes notes, and adds an override.
        # 2. Rejects souldbminerr/bad-apple-switch via excluded_repos and removes it from sources.json.
        pr_sources_edited = _sources(
            {
                "package_id": "ouncedonut",
                "github_repo_id": 8,
                "repo_slug": "Rix565/ouncedonut",
                "canonical_repo_url": "https://github.com/Rix565/ouncedonut",
                "added_at": WHEN,
                "notes": "Reviewed by maintainer: keep package_id ouncedonut.",
            }
        )
        pr_overrides_edited = {
            "schema_version": 1,
            "overrides": {
                "ouncedonut": {
                    "default_target_rel": "switch/ouncedonut/Donut.nro",
                },
            },
            "excluded_repos": {
                **base_overrides.get("excluded_repos", {}),
                "souldbminerr/bad-apple-switch": {
                    "reason": "Maintainer declined demo package on PR.",
                },
            },
        }

        # Meanwhile on main, another package (concurrent-main) was approved and merged.
        main_sources = _sources(_source("concurrent-main", 10, "example/concurrent-main"))
        main_overrides = _overrides()

        reconciled_sources, reconciled_overrides = reconcile_pr_state(
            main_sources=main_sources,
            main_overrides=main_overrides,
            base_sources=base_sources,
            base_overrides=base_overrides,
            pr_sources=pr_sources_edited,
            pr_overrides=pr_overrides_edited,
        )

        # Run 2 executes against the reconciled state and computes report vs main_sources.
        final_sources, report_run2 = discover(
            sources=reconciled_sources,
            overrides=reconciled_overrides,
            markdown=feed_md,
            provider=provider,
            base_sources=main_sources,
        )

        self.assertEqual([item["package_id"] for item in final_sources["sources"]], ["concurrent-main", "ouncedonut"])
        ouncedonut = next(item for item in final_sources["sources"] if item["package_id"] == "ouncedonut")
        self.assertEqual(ouncedonut["notes"], "Reviewed by maintainer: keep package_id ouncedonut.")
        self.assertEqual(ouncedonut["added_at"], WHEN)
        self.assertIn("souldbminerr/bad-apple-switch", reconciled_overrides["excluded_repos"])
        self.assertIn("ouncedonut", reconciled_overrides["overrides"])
        self.assertEqual([item["package_id"] for item in report_run2.proposed_additions], ["ouncedonut"])


if __name__ == "__main__":
    unittest.main()
