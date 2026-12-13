"""Track A source discovery and trust-boundary audit.

External community lists such as ouncebrew/hblist are untrusted discovery
feeds, never trusted registries. This module proposes additions and rename
updates for catalog/sources.json. It never silently adopts a replacement
github_repo_id and never merges its own proposals.
"""

from __future__ import annotations

import argparse
import json
import sys
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable, TypeVar

from tools.catalog.asset_inspector import (
    _DIRECT_ASSET_SUFFIXES,
    _asset_eligible,
    _extract_single_nro,
    _inspect_asset,
    _nro_is_switch2,
    _partition_assets,
    _zip_kind,
    classify_zip_names,
)
from tools.catalog.discovery_provider import (
    GITHUB_API,
    MAX_DOWNLOAD_BYTES,
    REQUEST_TIMEOUT_SECONDS,
    USER_AGENT,
    DiscoveryError,
    GitHubHttpProvider,
    ReleaseAsset,
    ReleaseSummary,
    RepoMetadata,
    RepoMetadataProvider,
    _metadata_from_payload,
    _note_rate_limit,
    _write_bounded,
    _zip_member_names,
)
from tools.catalog.eligibility import check_repo_and_asset_eligibility
from tools.catalog.feed_parser import (
    FeedEntry,
    GithubRef,
    _first_link,
    _header_key,
    _is_separator,
    _ref_from_full_name,
    _slug_ok,
    _split_row,
    _strip_markup,
    normalize_github_url,
    package_id_for,
    parse_feed_markdown,
)
from tools.catalog.schema_validator import PACKAGE_ID, validate_overrides, validate_sources

DEFAULT_FEED_URL = "https://raw.githubusercontent.com/ouncebrew/hblist/main/docs/index.md"
_PLUGIN_ENTRY_TYPES = frozenset({"plugin"})


@dataclass
class DiscoveryReport:
    proposed_additions: list[dict[str, Any]] = field(default_factory=list)
    proposed_renames: list[dict[str, Any]] = field(default_factory=list)
    trust_alerts: list[dict[str, Any]] = field(default_factory=list)
    manual_override_candidates: list[dict[str, Any]] = field(default_factory=list)
    skipped: list[dict[str, Any]] = field(default_factory=list)
    skipped_non_github: list[dict[str, Any]] = field(default_factory=list)
    warnings: list[dict[str, Any]] = field(default_factory=list)

    def to_dict(self) -> dict[str, Any]:
        return {
            "proposed_additions": self.proposed_additions,
            "proposed_renames": self.proposed_renames,
            "trust_alerts": self.trust_alerts,
            "manual_override_candidates": self.manual_override_candidates,
            "skipped": self.skipped,
            "skipped_non_github": self.skipped_non_github,
            "warnings": self.warnings,
        }


@dataclass
class _FeedAssessment:
    report: DiscoveryReport
    addition: dict[str, Any] | None
    feed_name: str
    repo_name: str


def load_sources(path: Path) -> dict[str, Any]:
    document = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(document, dict) or not isinstance(document.get("sources"), list):
        raise DiscoveryError(f"{path} is not a source registry")
    return document


def load_overrides(path: Path) -> dict[str, Any]:
    document = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(document, dict):
        raise DiscoveryError(f"{path} is not an override document")
    return document


def excluded_slugs(overrides: dict[str, Any]) -> dict[str, str]:
    """Lowercase slugs refused by excluded_repos or overrides.excluded = true."""
    found: dict[str, str] = {}
    excluded = overrides.get("excluded_repos")
    if isinstance(excluded, dict):
        for key, value in excluded.items():
            if not isinstance(key, str):
                continue
            reason = ""
            if isinstance(value, dict) and isinstance(value.get("reason"), str):
                reason = value["reason"]
            found[key.lower()] = reason or "listed in excluded_repos"
    packages = overrides.get("overrides")
    if isinstance(packages, dict):
        for key, value in packages.items():
            if not isinstance(value, dict) or value.get("excluded") is not True:
                continue
            if not isinstance(key, str) or "/" not in key:
                continue
            reason = value.get("exclusion_reason")
            found[key.lower()] = reason if isinstance(reason, str) and reason else "excluded override"
    return found


def reconcile_pr_state(
    *,
    main_sources: dict[str, Any],
    main_overrides: dict[str, Any],
    base_sources: dict[str, Any],
    base_overrides: dict[str, Any],
    pr_sources: dict[str, Any],
    pr_overrides: dict[str, Any],
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Reconcile an open Track A review branch onto main without losing human edits."""
    merged_overrides: dict[str, Any] = {"schema_version": main_overrides.get("schema_version", 1)}
    for section in ("overrides", "excluded_repos"):
        base_map = dict(base_overrides.get(section) or {})
        main_map = dict(main_overrides.get(section) or {})
        pr_map = dict(pr_overrides.get(section) or {})
        out_map = {key: json.loads(json.dumps(val)) for key, val in main_map.items()}
        for key, pr_val in pr_map.items():
            if pr_val != base_map.get(key) and main_map.get(key) == base_map.get(key):
                out_map[key] = json.loads(json.dumps(pr_val))
        for key in base_map:
            if key not in pr_map and key in out_map and main_map.get(key) == base_map.get(key):
                del out_map[key]
        if section in main_overrides or section in pr_overrides or out_map:
            merged_overrides[section] = dict(sorted(out_map.items()))

    def by_repo_id(doc: dict[str, Any]) -> dict[int, dict[str, Any]]:
        result: dict[int, dict[str, Any]] = {}
        for item in doc.get("sources", []):
            if isinstance(item, dict) and isinstance(item.get("github_repo_id"), int):
                result[item["github_repo_id"]] = item
        return result

    base_by_id = by_repo_id(base_sources)
    main_by_id = by_repo_id(main_sources)
    pr_by_id = by_repo_id(pr_sources)
    blocked = excluded_slugs(merged_overrides)

    reconciled_entries: list[dict[str, Any]] = []
    taken_ids: set[str] = set()
    known_slugs: set[str] = set()

    for main_item in main_sources.get("sources", []):
        if not isinstance(main_item, dict) or not isinstance(main_item.get("github_repo_id"), int):
            continue
        rid = main_item["github_repo_id"]
        if rid in base_by_id and rid not in pr_by_id and main_item == base_by_id[rid]:
            continue
        chosen = dict(main_item)
        if rid in pr_by_id and pr_by_id[rid] != base_by_id.get(rid) and main_item == base_by_id.get(rid):
            chosen = dict(pr_by_id[rid])
        slug = str(chosen.get("repo_slug", ""))
        if slug.lower() in blocked:
            continue
        pkg_id = str(chosen.get("package_id", ""))
        if pkg_id in taken_ids:
            pkg_id = package_id_for(pkg_id, slug.partition("/")[2] or pkg_id, taken_ids)
            chosen["package_id"] = pkg_id
        taken_ids.add(pkg_id)
        known_slugs.add(slug.lower())
        reconciled_entries.append(chosen)

    for rid, pr_item in pr_by_id.items():
        if rid in base_by_id or rid in main_by_id:
            continue
        slug = str(pr_item.get("repo_slug", ""))
        if slug.lower() in blocked or slug.lower() in known_slugs:
            continue
        chosen = dict(pr_item)
        pkg_id = str(chosen.get("package_id", ""))
        if pkg_id in taken_ids or PACKAGE_ID.fullmatch(pkg_id) is None:
            pkg_id = package_id_for(pkg_id or slug, slug.partition("/")[2] or "package", taken_ids)
            chosen["package_id"] = pkg_id
        taken_ids.add(pkg_id)
        known_slugs.add(slug.lower())
        reconciled_entries.append(chosen)

    reconciled_entries.sort(key=lambda item: item.get("package_id", ""))
    merged_sources = {
        "schema_version": main_sources.get("schema_version", 1),
        "sources": reconciled_entries,
    }
    return merged_sources, merged_overrides


_T = TypeVar("_T")


def _ordered_parallel(items: list[_T], workers: int, function: Callable[[_T], Any]) -> list[Any]:
    if workers < 1:
        raise DiscoveryError("workers must be >= 1")
    if workers == 1 or len(items) < 2:
        return [function(item) for item in items]
    with ThreadPoolExecutor(max_workers=workers, thread_name_prefix="catalog-discovery") as executor:
        return list(executor.map(function, items))


def _merge_report(target: DiscoveryReport, source: DiscoveryReport) -> None:
    target.proposed_additions.extend(source.proposed_additions)
    target.proposed_renames.extend(source.proposed_renames)
    target.trust_alerts.extend(source.trust_alerts)
    target.manual_override_candidates.extend(source.manual_override_candidates)
    target.skipped.extend(source.skipped)
    target.skipped_non_github.extend(source.skipped_non_github)
    target.warnings.extend(source.warnings)


def discover(
    *,
    sources: dict[str, Any],
    overrides: dict[str, Any],
    markdown: str,
    provider: RepoMetadataProvider,
    nro_inspect_bin: Path | None = None,
    now: datetime | None = None,
    base_sources: dict[str, Any] | None = None,
    workers: int = 1,
) -> tuple[dict[str, Any], DiscoveryReport]:
    """Audit the existing registry and propose eligible new sources.

    Returns the updated source document (additions and reviewed renames applied)
    and the structured report. github_repo_id is never overwritten on mismatch.
    When `base_sources` (main) is provided, report.proposed_additions and
    report.proposed_renames reflect cumulative net proposals against `base_sources`.
    """
    if workers < 1:
        raise DiscoveryError("workers must be >= 1")
    report = DiscoveryReport()
    stamp = (now or datetime.now(timezone.utc)).strftime("%Y-%m-%dT%H:%M:%SZ")
    blocked = excluded_slugs(overrides)
    entries = [
        entry
        for entry in sources.get("sources", [])
        if not (
            isinstance(entry, dict)
            and isinstance(entry.get("repo_slug"), str)
            and entry["repo_slug"].lower() in blocked
        )
    ]

    def audit_one(entry: Any) -> tuple[Any, DiscoveryReport]:
        local_report = DiscoveryReport()
        if not isinstance(entry, dict):
            return entry, local_report
        return _audit_existing(entry, provider, local_report), local_report

    updated: list[dict[str, Any]] = []
    for audited, local_report in _ordered_parallel(entries, workers, audit_one):
        _merge_report(report, local_report)
        if isinstance(audited, dict) and isinstance(audited.get("repo_slug"), str) and audited["repo_slug"].lower() in blocked:
            continue
        updated.append(audited)

    known_ids = {
        item["github_repo_id"]
        for item in updated
        if isinstance(item, dict) and isinstance(item.get("github_repo_id"), int)
    }
    known_slugs = {
        item["repo_slug"].lower()
        for item in updated
        if isinstance(item, dict) and isinstance(item.get("repo_slug"), str)
    }
    taken_ids = {
        item["package_id"]
        for item in updated
        if isinstance(item, dict) and isinstance(item.get("package_id"), str)
    }

    feed_entries = parse_feed_markdown(markdown)

    def consider_one(feed: FeedEntry) -> _FeedAssessment:
        return _consider_feed(
            feed,
            provider,
            nro_inspect_bin,
            blocked,
            known_ids,
            known_slugs,
            taken_ids,
            stamp,
        )

    for feed, assessment in zip(feed_entries, _ordered_parallel(feed_entries, workers, consider_one)):
        _merge_report(report, assessment.report)
        if assessment.addition is None:
            continue
        addition = dict(assessment.addition)
        repo_id = addition["github_repo_id"]
        slug = str(addition["repo_slug"])
        if repo_id in known_ids or slug.lower() in known_slugs:
            continue
        if addition["package_id"] in taken_ids:
            addition["package_id"] = package_id_for(assessment.feed_name, assessment.repo_name, taken_ids)
        taken_ids.add(addition["package_id"])
        known_ids.add(repo_id)
        known_slugs.add(slug.lower())
        report.proposed_additions.append(addition)

    additions = list(report.proposed_additions)
    merged = [item for item in updated if isinstance(item, dict)]
    merged.extend(additions)
    merged.sort(key=lambda item: item.get("package_id", ""))
    document = {"schema_version": sources.get("schema_version", 1), "sources": merged}
    errors = validate_sources(document)
    if errors:
        raise DiscoveryError("proposed sources.json failed validation: " + "; ".join(errors))

    if base_sources is not None:
        base_by_id = {
            item["github_repo_id"]: item
            for item in base_sources.get("sources", [])
            if isinstance(item, dict) and isinstance(item.get("github_repo_id"), int)
        }
        report.proposed_additions = [
            dict(item) for item in merged if item["github_repo_id"] not in base_by_id
        ]
        report.proposed_renames = [
            {
                "package_id": item["package_id"],
                "github_repo_id": item["github_repo_id"],
                "from_repo_slug": base_by_id[item["github_repo_id"]]["repo_slug"],
                "to_repo_slug": item["repo_slug"],
                "to_canonical_repo_url": item["canonical_repo_url"],
                "kind": "repo_renamed_or_transferred",
                "review": "human review required; do not auto-merge",
            }
            for item in merged
            if item["github_repo_id"] in base_by_id
            and item["repo_slug"].lower() != str(base_by_id[item["github_repo_id"]].get("repo_slug", "")).lower()
        ]
    return document, report


def _audit_existing(
    entry: dict[str, Any],
    provider: RepoMetadataProvider,
    report: DiscoveryReport,
) -> dict[str, Any]:
    slug = entry.get("repo_slug")
    repo_id = entry.get("github_repo_id")
    if not isinstance(slug, str) or not isinstance(repo_id, int) or isinstance(repo_id, bool):
        report.warnings.append({"package_id": entry.get("package_id"), "reason": "source entry is missing identity"})
        return entry
    owner, _, repo = slug.partition("/")
    by_slug = provider.repo_by_slug(owner, repo)
    needs_id_lookup = (
        by_slug is None
        or by_slug.github_repo_id != repo_id
        or by_slug.full_name.lower() != slug.lower()
    )
    by_id = provider.repo_by_id(repo_id) if needs_id_lookup else None

    if by_slug is not None and by_slug.github_repo_id != repo_id:
        report.trust_alerts.append(
            {
                "severity": "high",
                "kind": "repo_id_mismatch",
                "package_id": entry.get("package_id"),
                "repo_slug": slug,
                "expected_github_repo_id": repo_id,
                "observed_github_repo_id": by_slug.github_repo_id,
                "observed_full_name": by_slug.full_name,
                "action": "refused to adopt the new github_repo_id; maintainer investigation required",
            }
        )

    if by_id is not None and by_id.github_repo_id == repo_id and by_id.full_name.lower() != slug.lower():
        new_ref = normalize_github_url(by_id.html_url) or _ref_from_full_name(by_id.full_name)
        if new_ref is not None:
            renamed = dict(entry)
            renamed["repo_slug"] = new_ref.repo_slug
            renamed["canonical_repo_url"] = new_ref.canonical_repo_url
            report.proposed_renames.append(
                {
                    "package_id": entry.get("package_id"),
                    "github_repo_id": repo_id,
                    "from_repo_slug": slug,
                    "to_repo_slug": new_ref.repo_slug,
                    "to_canonical_repo_url": new_ref.canonical_repo_url,
                    "kind": "repo_renamed_or_transferred",
                    "review": "human review required; do not auto-merge",
                }
            )
            entry = renamed
            slug = new_ref.repo_slug

    current = by_id if by_id is not None and by_id.github_repo_id == repo_id else None
    if current is None and not needs_id_lookup and by_slug is not None and by_slug.github_repo_id == repo_id:
        current = by_slug
    if current is None and (by_slug is None or by_slug.github_repo_id != repo_id):
        report.warnings.append(
            {
                "package_id": entry.get("package_id"),
                "repo_slug": slug,
                "github_repo_id": repo_id,
                "reason": "repository is missing or inaccessible; source kept for human review",
            }
        )
    elif current is not None and (current.archived or current.disabled):
        state = "archived" if current.archived else "disabled"
        report.warnings.append(
            {
                "package_id": entry.get("package_id"),
                "repo_slug": slug,
                "github_repo_id": repo_id,
                "reason": f"repository is {state}; source kept for human review",
            }
        )
    return entry


def _consider_feed(
    feed: FeedEntry,
    provider: RepoMetadataProvider,
    nro_inspect_bin: Path | None,
    blocked: dict[str, str],
    known_ids: set[int],
    known_slugs: set[str],
    taken_ids: set[str],
    stamp: str,
) -> _FeedAssessment:
    report = DiscoveryReport()
    assessment = _FeedAssessment(report=report, addition=None, feed_name=feed.name, repo_name=feed.ref.repo if feed.ref else "")
    if feed.ref is None:
        if feed.url or feed.skip_reason:
            report.skipped_non_github.append(
                {"name": feed.name, "url": feed.url, "reason": feed.skip_reason or "not a GitHub repository"}
            )
        return assessment

    slug = feed.ref.repo_slug
    if feed.entry_type.lower() in _PLUGIN_ENTRY_TYPES:
        report.skipped.append({"name": feed.name, "repo_slug": slug, "reason": "entry_type is Plugin"})
        return assessment

    ok, reason = check_repo_and_asset_eligibility(slug)
    if not ok:
        report.skipped.append({"name": feed.name, "repo_slug": slug, "reason": reason})
        return assessment

    if slug.lower() in blocked:
        report.skipped.append({"name": feed.name, "repo_slug": slug, "reason": blocked[slug.lower()]})
        return assessment

    if slug.lower() in known_slugs:
        return assessment

    metadata = provider.repo_by_slug(feed.ref.owner, feed.ref.repo)
    if metadata is None:
        report.warnings.append({"name": feed.name, "repo_slug": slug, "reason": "repository metadata unavailable"})
        return assessment
    if metadata.github_repo_id in known_ids:
        return assessment
    if metadata.archived or metadata.disabled:
        state = "archived" if metadata.archived else "disabled"
        report.skipped.append({"name": feed.name, "repo_slug": slug, "reason": f"repository is {state}"})
        return assessment

    releases = [item for item in provider.releases(feed.ref.owner, feed.ref.repo) if not item.draft]
    if not releases:
        report.skipped.append({"name": feed.name, "repo_slug": slug, "reason": "no non-draft releases"})
        return assessment

    assets = [asset for release in releases for asset in release.assets]
    eligible = [asset for asset in assets if _asset_eligible(asset)]
    if not eligible:
        report.skipped.append(
            {"name": feed.name, "repo_slug": slug, "reason": "no eligible .nro or .zip release assets"}
        )
        return assessment

    direct, uncertain = _partition_assets(provider, eligible)
    if uncertain and not direct:
        report.manual_override_candidates.append(
            {
                "name": feed.name,
                "repo_slug": slug,
                "github_repo_id": metadata.github_repo_id,
                "category": feed.category,
                "author": feed.author,
                "reason": "needs_manual_override_review",
                "assets": [asset.name for asset in uncertain],
            }
        )
        return assessment
    if not direct:
        report.skipped.append(
            {"name": feed.name, "repo_slug": slug, "reason": "no direct .nro or single-nro zip asset"}
        )
        return assessment

    chosen = direct[0]
    if nro_inspect_bin is not None:
        inspected = _inspect_asset(provider, nro_inspect_bin, chosen)
        if inspected is not True:
            report.skipped.append(
                {
                    "name": feed.name,
                    "repo_slug": slug,
                    "reason": "nro-inspect did not confirm a Switch 2 NRO" if inspected is False else str(inspected),
                }
            )
            return assessment

    package_id = package_id_for(feed.name, feed.ref.repo, set(taken_ids))
    canonical = normalize_github_url(metadata.html_url)
    assessment.addition = {
        "package_id": package_id,
        "github_repo_id": metadata.github_repo_id,
        "repo_slug": canonical.repo_slug if canonical is not None else slug,
        "canonical_repo_url": canonical.canonical_repo_url if canonical is not None else feed.ref.canonical_repo_url,
        "added_at": stamp,
        "notes": f"Discovered from hblist as {feed.name}. Human review required.",
    }
    return assessment


def render_markdown(report: DiscoveryReport) -> str:
    """PR body. Human review is mandatory; this text must never be treated as approval."""
    sections = [
        "# Catalog discovery report",
        "",
        "Human review and merge are mandatory. "
        "A pull request opened with GITHUB_TOKEN does not auto-merge, and this workflow never merges itself.",
        "",
        "## Proposed Additions",
        _bullet_or_none(
            report.proposed_additions,
            lambda item: f"`{item['package_id']}` from `{item['repo_slug']}` (github_repo_id `{item['github_repo_id']}`)",
        ),
        "## Transfers/Renames",
        _bullet_or_none(
            report.proposed_renames,
            lambda item: (
                f"`{item['package_id']}` `{item['from_repo_slug']}` -> `{item['to_repo_slug']}` "
                f"(same github_repo_id `{item['github_repo_id']}`; human review required, not auto-merged)"
            ),
        ),
        "## High-Severity Trust Alerts",
        _bullet_or_none(
            report.trust_alerts,
            lambda item: (
                f"`{item['kind']}` for `{item.get('repo_slug')}`: "
                f"expected github_repo_id `{item.get('expected_github_repo_id')}`, "
                f"observed `{item.get('observed_github_repo_id')}` ({item.get('observed_full_name')}). "
                f"{item.get('action')}"
            ),
        ),
        "## Manual Override Candidates",
        _bullet_or_none(
            report.manual_override_candidates,
            lambda item: f"`{item['repo_slug']}` needs_manual_override_review ({', '.join(item.get('assets', []))})",
        ),
        "## Skipped Ineligible Feeds",
        _bullet_or_none(
            report.skipped + report.skipped_non_github,
            lambda item: f"{item.get('name') or item.get('repo_slug')}: {item.get('reason')}",
        ),
    ]
    if report.warnings:
        sections.extend(
            [
                "## Warnings",
                _bullet_or_none(
                    report.warnings,
                    lambda item: f"{item.get('repo_slug') or item.get('package_id')}: {item.get('reason')}",
                ),
            ]
        )
    return "\n".join(sections).rstrip() + "\n"


def _bullet_or_none(items: list[dict[str, Any]], render: Any) -> str:
    if not items:
        return "None.\n"
    return "\n".join(f"- {render(item)}" for item in items) + "\n"


def write_sources(path: Path, document: dict[str, Any]) -> None:
    path.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


def write_overrides(path: Path, document: dict[str, Any]) -> None:
    path.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Discover Track A catalog sources and audit repository identity")
    parser.add_argument("--sources", type=Path, default=Path("catalog/sources.json"))
    parser.add_argument("--overrides", type=Path, default=Path("catalog/overrides.json"))
    parser.add_argument("--pr-base-sources", type=Path)
    parser.add_argument("--pr-sources", type=Path)
    parser.add_argument("--pr-base-overrides", type=Path)
    parser.add_argument("--pr-overrides", type=Path)
    parser.add_argument("--input-markdown", type=Path)
    parser.add_argument("--feed-url", default=DEFAULT_FEED_URL)
    parser.add_argument("--nro-inspect-bin", type=Path)
    parser.add_argument("--write-sources", type=Path)
    parser.add_argument("--write-overrides", type=Path)
    parser.add_argument("--report-markdown", type=Path)
    parser.add_argument("--report-json", type=Path)
    parser.add_argument("--offline", action="store_true", help="read only --input-markdown; do not fetch the feed")
    parser.add_argument("--token", default="", help="GitHub token (default: GITHUB_TOKEN)")
    parser.add_argument("--workers", type=int, default=1, help="parallel repository discovery workers (default: 1)")
    args = parser.parse_args(argv)

    if args.offline and args.input_markdown is None:
        parser.error("--offline requires --input-markdown")
    if args.workers < 1:
        parser.error("--workers must be >= 1")
    pr_flags = [args.pr_base_sources, args.pr_sources, args.pr_base_overrides, args.pr_overrides]
    if any(flag is not None for flag in pr_flags) and not all(flag is not None for flag in pr_flags):
        parser.error("--pr-base-sources, --pr-sources, --pr-base-overrides, and --pr-overrides must be used together")

    try:
        main_sources = load_sources(args.sources)
        main_overrides = load_overrides(args.overrides)
        base_for_report: dict[str, Any] | None = None
        if args.pr_sources is not None:
            sources, overrides = reconcile_pr_state(
                main_sources=main_sources,
                main_overrides=main_overrides,
                base_sources=load_sources(args.pr_base_sources),
                base_overrides=load_overrides(args.pr_base_overrides),
                pr_sources=load_sources(args.pr_sources),
                pr_overrides=load_overrides(args.pr_overrides),
            )
            base_for_report = main_sources
        else:
            sources = main_sources
            overrides = main_overrides
        markdown = _read_markdown(args)
        token = args.token or _env_token()
        with GitHubHttpProvider(token=token) as provider:
            document, report = discover(
                sources=sources,
                overrides=overrides,
                markdown=markdown,
                provider=provider,
                nro_inspect_bin=args.nro_inspect_bin,
                base_sources=base_for_report,
                workers=args.workers,
            )
        known_ids = {item["package_id"] for item in document["sources"]}
        override_errors = validate_overrides(overrides, known_package_ids=known_ids if known_ids else None)
        if override_errors:
            raise DiscoveryError("reconciled overrides.json failed validation: " + "; ".join(override_errors))
    except DiscoveryError as exc:
        print(str(exc), file=sys.stderr)
        return 1

    body = render_markdown(report)
    payload = report.to_dict()
    if args.write_sources is not None:
        write_sources(args.write_sources, document)
    if args.write_overrides is not None:
        write_overrides(args.write_overrides, overrides)
    if args.report_markdown is not None:
        args.report_markdown.write_text(body, encoding="utf-8")
    if args.report_json is not None:
        args.report_json.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    if args.report_markdown is None and args.report_json is None:
        sys.stdout.write(body)
    return 0


def _read_markdown(args: argparse.Namespace) -> str:
    if args.input_markdown is not None:
        return args.input_markdown.read_text(encoding="utf-8")
    if args.offline:
        raise DiscoveryError("--offline requires --input-markdown")
    request = urllib.request.Request(args.feed_url, headers={"User-Agent": USER_AGENT})
    try:
        with urllib.request.urlopen(request, timeout=REQUEST_TIMEOUT_SECONDS) as response:
            return response.read().decode("utf-8")
    except (urllib.error.URLError, UnicodeDecodeError) as exc:
        raise DiscoveryError(f"failed to fetch discovery feed: {args.feed_url}") from exc


def _env_token() -> str:
    import os

    return os.environ.get("GITHUB_TOKEN", "")


__all__ = [
    "DEFAULT_FEED_URL",
    "GITHUB_API",
    "MAX_DOWNLOAD_BYTES",
    "REQUEST_TIMEOUT_SECONDS",
    "USER_AGENT",
    "DiscoveryError",
    "DiscoveryReport",
    "FeedEntry",
    "GithubRef",
    "GitHubHttpProvider",
    "ReleaseAsset",
    "ReleaseSummary",
    "RepoMetadata",
    "RepoMetadataProvider",
    "classify_zip_names",
    "discover",
    "excluded_slugs",
    "load_overrides",
    "load_sources",
    "main",
    "normalize_github_url",
    "package_id_for",
    "parse_feed_markdown",
    "reconcile_pr_state",
    "render_markdown",
    "write_overrides",
    "write_sources",
]


if __name__ == "__main__":
    raise SystemExit(main())
