"""Release-asset classification and Switch 2 NRO inspection for discovery."""

from __future__ import annotations

import json
import subprocess
import tempfile
import zipfile
from pathlib import Path
from typing import BinaryIO

from tools.catalog.discovery_provider import (
    MAX_DOWNLOAD_BYTES,
    DiscoveryError,
    ReleaseAsset,
    RepoMetadataProvider,
)
from tools.catalog.eligibility import check_repo_and_asset_eligibility

_DIRECT_ASSET_SUFFIXES = (".nro", ".zip")
_ZIP_COPY_CHUNK_BYTES = 128 * 1024


def _asset_eligible(asset: ReleaseAsset) -> bool:
    lower = asset.name.lower()
    if not lower.endswith(_DIRECT_ASSET_SUFFIXES):
        return False
    ok, _reason = check_repo_and_asset_eligibility("example/example", asset_name=asset.name)
    return ok


def _partition_assets(
    provider: RepoMetadataProvider,
    assets: list[ReleaseAsset],
) -> tuple[list[ReleaseAsset], list[ReleaseAsset]]:
    """Split assets into direct packages and ones needing a reviewed override."""
    direct: list[ReleaseAsset] = []
    uncertain: list[ReleaseAsset] = []
    for asset in assets:
        kind = _zip_kind(provider, asset)
        if kind == "direct":
            direct.append(asset)
        elif kind == "uncertain":
            uncertain.append(asset)
    return direct, uncertain


def _zip_kind(provider: RepoMetadataProvider, asset: ReleaseAsset) -> str:
    lower = asset.name.lower()
    if lower.endswith(".nro"):
        return "direct"
    if not lower.endswith(".zip"):
        return "ineligible"
    listing = getattr(provider, "zip_members", None)
    if not callable(listing):
        return "uncertain"
    names = listing(asset)
    if names is None:
        return "uncertain"
    classified = classify_zip_names(names)
    if classified == "single_nro":
        return "direct"
    if classified == "resource_tree":
        return "uncertain"
    return "ineligible"


def classify_zip_names(names: list[str]) -> str:
    """Return 'single_nro', 'resource_tree', or 'ineligible' for archive member names."""
    nro_members = [name for name in names if name.lower().endswith(".nro") and not name.endswith("/")]
    extra = [name for name in names if name not in nro_members and name not in ("",) and not name.endswith("/")]
    if len(nro_members) == 1 and not extra:
        ok, _reason = check_repo_and_asset_eligibility("example/example", member_path=nro_members[0])
        if ok:
            return "single_nro"
        return "ineligible"
    if nro_members and extra:
        return "resource_tree"
    if len(nro_members) > 1:
        return "resource_tree"
    return "ineligible"


def _inspect_asset(provider: RepoMetadataProvider, binary: Path, asset: ReleaseAsset) -> bool | str:
    with tempfile.TemporaryDirectory(prefix="kaiupdater-discover-") as directory:
        cached_path = getattr(provider, "cached_asset_path", None)
        if callable(cached_path):
            try:
                source_path = cached_path(asset.download_url, MAX_DOWNLOAD_BYTES)
            except DiscoveryError as exc:
                return str(exc)
        else:
            source_path = Path(directory) / "asset"
            try:
                provider.download(asset.download_url, source_path, MAX_DOWNLOAD_BYTES)
            except DiscoveryError as exc:
                return str(exc)
        target = source_path
        if asset.name.lower().endswith(".zip"):
            extracted = _extract_single_nro(source_path, Path(directory))
            if extracted is None:
                return "zip is not a single-nro package"
            target = extracted
        return _nro_is_switch2(binary, target)


def _extract_single_nro(archive: Path, directory: Path) -> Path | None:
    try:
        with zipfile.ZipFile(archive) as handle:
            names = [info.filename for info in handle.infolist() if not info.is_dir()]
            if classify_zip_names(names) != "single_nro":
                return None
            member = next(name for name in names if name.lower().endswith(".nro"))
            destination = directory / "member.nro"
            with handle.open(member) as source, destination.open("wb") as output:
                if not _copy_zip_member_bounded(source, output):
                    return None
            return destination
    except (zipfile.BadZipFile, OSError):
        return None


def _copy_zip_member_bounded(source: BinaryIO, output: BinaryIO) -> bool:
    size = 0
    while chunk := source.read(_ZIP_COPY_CHUNK_BYTES):
        size += len(chunk)
        if size > MAX_DOWNLOAD_BYTES:
            return False
        output.write(chunk)
    return True


def _nro_is_switch2(binary: Path, path: Path) -> bool:
    try:
        completed = subprocess.run(
            [str(binary), str(path)],
            check=False,
            capture_output=True,
            text=True,
            timeout=30,
        )
    except (OSError, subprocess.TimeoutExpired):
        return False
    if completed.returncode != 0:
        return False
    try:
        payload = json.loads(completed.stdout)
    except json.JSONDecodeError:
        return False
    return payload.get("valid_nro") is True and payload.get("platform") == "switch2"
