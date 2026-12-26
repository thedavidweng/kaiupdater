"""Behavioral tests for catalog v1 schema, registry, overrides, and eligibility."""

from __future__ import annotations

import copy
import json
import subprocess
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.catalog.eligibility import (  # noqa: E402
    check_repo_and_asset_eligibility,
    is_authorized_nro_target,
    is_protected_sd_path,
    normalize_sd_rel_path,
)
from tools.catalog.schema_validator import (  # noqa: E402
    check_repo_files,
    validate_catalog,
    validate_overrides,
    validate_sources,
)

SHA = "a" * 64
SHA_B = "b" * 64
WHEN = "2026-11-28T00:00:00Z"


def _asset(**overrides: object) -> dict:
    asset = {
        "id": 10,
        "name": "Example.nro",
        "download_url": "https://github.com/ExampleOwner/ExampleApp/releases/download/v1.0.0/Example.nro",
        "size": 4096,
        "sha256": SHA,
        "updated_at": WHEN,
        "upstream_digest_verified": True,
    }
    asset.update(overrides)
    return asset


def _package(**overrides: object) -> dict:
    package = {
        "package_id": "example-app",
        "github_repo_id": 1001,
        "repo_slug": "ExampleOwner/ExampleApp",
        "canonical_repo_url": "https://github.com/ExampleOwner/ExampleApp",
        "title": "Example",
        "author": "Owner",
        "normalized_title": "example",
        "normalized_author": "owner",
        "nacp_version": "1.0.0",
        "nacp_lang_slot": 1,
        "release_id": 50,
        "release_tag": "v1.0.0",
        "release_title": "1.0.0",
        "published_at": WHEN,
        "channel": "stable",
        "install_type": "nro",
        "platform": "switch2",
        "oun0_version": 1,
        "abi_revision": 0,
        "default_target_rel": "switch/Example/Example.nro",
        "asset": _asset(),
        "last_verified_at": WHEN,
    }
    package.update(overrides)
    return package


def _zip_package() -> dict:
    return _package(
        package_id="zip-app",
        github_repo_id=1002,
        repo_slug="ExampleOwner/ZipApp",
        canonical_repo_url="https://github.com/ExampleOwner/ZipApp",
        install_type="single_nro_zip",
        default_target_rel="switch/ZipApp.nro",
        asset=_asset(
            id=11,
            name="ZipApp.zip",
            download_url="https://objects.githubusercontent.com/ExampleOwner/ZipApp/ZipApp.zip",
            sha256=SHA_B,
        ),
        zip_nro={"member_path": "switch/ZipApp.nro", "size": 2048, "sha256": SHA},
    )


def _kaihen() -> dict:
    return {
        "repo_slug": "ouncebrew/kaihen",
        "github_repo_id": 9,
        "canonical_repo_url": "https://github.com/ouncebrew/kaihen",
        "releases": [],
    }


def _catalog(packages: list[dict] | None = None) -> dict:
    return {
        "schema_version": 1,
        "generated_at": WHEN,
        "packages": [_package()] if packages is None else packages,
        "kaihen": _kaihen(),
    }


class EligibilityTests(unittest.TestCase):
    def test_normalize_matches_cpp_helper(self) -> None:
        self.assertEqual(normalize_sd_rel_path("sdmc:/switch/App/App.nro"), "switch/App/App.nro")
        self.assertEqual(normalize_sd_rel_path("/switch/./App/App.nro"), "switch/App/App.nro")
        self.assertEqual(normalize_sd_rel_path("sdmc:/"), "")
        self.assertIsNone(normalize_sd_rel_path("switch/../secret.nro"))
        self.assertIsNone(normalize_sd_rel_path("ftp://switch/App.nro"))
        self.assertIsNone(normalize_sd_rel_path("switch\\App.nro"))
        self.assertIsNone(normalize_sd_rel_path("switch/\x01App.nro"))
        self.assertIsNone(normalize_sd_rel_path("switch/a|b.nro"))
        self.assertEqual(normalize_sd_rel_path("\u2003switch/App.nro"), "\u2003switch/App.nro")

    def test_protected_and_authorized_targets(self) -> None:
        self.assertTrue(is_protected_sd_path("sdmc:/kaihen/bin/hen/main"))
        self.assertTrue(is_protected_sd_path("atmosphere/contents/0100"))
        self.assertTrue(is_protected_sd_path("config/kaiupdater/state.json"))
        self.assertTrue(is_protected_sd_path("hbmenu.nro"))
        self.assertTrue(is_protected_sd_path("switch/hbmenu.nro"))
        self.assertTrue(is_protected_sd_path("switch/KaiUpdater/KaiUpdater.nro"))
        self.assertTrue(is_protected_sd_path("switch/kaiupdater/kaiupdater.nro"))
        self.assertTrue(is_protected_sd_path("switch/KaiUpdater/KaiUpdater.nro", "switch/custom/updater.nro"))
        self.assertTrue(is_protected_sd_path("switch/kaihen/payload.nro"))
        self.assertTrue(is_protected_sd_path("switch/tmp/payload.nro"))
        self.assertTrue(is_protected_sd_path("switch/a|b.nro"))
        self.assertFalse(is_protected_sd_path("switch/\u212aaiupdater/kaiupdater.nro"))
        self.assertFalse(is_protected_sd_path("switch/Example/Example.nro"))
        self.assertTrue(is_authorized_nro_target("switch/App.nro"))
        self.assertTrue(is_authorized_nro_target("sdmc:/switch/App/App.nro"))
        self.assertFalse(is_authorized_nro_target("switch/App/Sub/App.nro"))
        self.assertFalse(is_authorized_nro_target("switch/App.NRO"))
        self.assertFalse(is_authorized_nro_target("sdmc:/kaihen/bin/hen/main"))


class CatalogDocumentTests(unittest.TestCase):
    def test_valid_nro_and_zip_catalog(self) -> None:
        document = _catalog([_package(), _zip_package()])
        self.assertEqual(validate_catalog(document), [])

    def test_rejects_unsupported_schema_version(self) -> None:
        for version in (0, 2, "1"):
            document = _catalog()
            document["schema_version"] = version
            errors = validate_catalog(document)
            self.assertTrue(any("schema_version" in item for item in errors), errors)

    def test_rejects_bloated_and_unknown_fields(self) -> None:
        for key, value in (
            ("body", "notes"),
            ("release_notes", "notes"),
            ("historical_assets", []),
            ("extra", 1),
        ):
            document = _catalog()
            document[key] = value
            errors = validate_catalog(document)
            self.assertTrue(any(key in item for item in errors), errors)
        document = _catalog()
        document["packages"][0]["description"] = "nope"
        errors = validate_catalog(document)
        self.assertTrue(any("description" in item for item in errors), errors)

    def test_rejects_bad_sha_url_nacp_and_ordering(self) -> None:
        bad_sha = _catalog()
        bad_sha["packages"][0]["asset"]["sha256"] = "ABCD"
        self.assertTrue(any("sha256" in item for item in validate_catalog(bad_sha)))

        missing_sha = _catalog()
        del missing_sha["packages"][0]["asset"]["sha256"]
        self.assertTrue(any("sha256" in item for item in validate_catalog(missing_sha)))

        http_url = _catalog()
        http_url["packages"][0]["asset"]["download_url"] = "http://github.com/ExampleOwner/ExampleApp/a.nro"
        self.assertTrue(any("download_url" in item for item in validate_catalog(http_url)))

        other_host = _catalog()
        other_host["packages"][0]["asset"]["download_url"] = "https://evil.example/Example.nro"
        self.assertTrue(any("download_url" in item for item in validate_catalog(other_host)))

        missing_nacp = _catalog()
        del missing_nacp["packages"][0]["nacp_version"]
        self.assertTrue(any("nacp_version" in item for item in validate_catalog(missing_nacp)))

        duplicate = _catalog([_package(), _package(github_repo_id=8)])
        errors = validate_catalog(duplicate)
        self.assertTrue(any("unique" in item for item in errors), errors)

        unsorted = _catalog([_zip_package(), _package()])
        errors = validate_catalog(unsorted)
        self.assertTrue(any("sorted" in item for item in errors), errors)

    def test_zip_conditional_and_member_traversal(self) -> None:
        missing_zip = _zip_package()
        del missing_zip["zip_nro"]
        errors = validate_catalog(_catalog([missing_zip]))
        self.assertTrue(any("zip_nro" in item for item in errors), errors)

        nro_with_zip = _package(zip_nro={"member_path": "App.nro", "size": 128, "sha256": SHA})
        errors = validate_catalog(_catalog([nro_with_zip]))
        self.assertTrue(any("forbidden" in item for item in errors), errors)

        for member in ("../evil.nro", "/abs.nro", "sub\\a.nro", "plugin.nso"):
            package = _zip_package()
            package["zip_nro"]["member_path"] = member
            errors = validate_catalog(_catalog([package]))
            self.assertTrue(errors, member)

    def test_rejects_publishing_kaihen_release_fingerprints(self) -> None:
        document = _catalog()
        document["kaihen"]["releases"] = [{"tag": "20261127"}]
        self.assertTrue(any("kaihen.releases" in error for error in validate_catalog(document)))

    def test_uniform_eligibility_rejection(self) -> None:
        cases = [
            {"repo_slug": "ouncebrew/kaihen", "canonical_repo_url": "https://github.com/ouncebrew/kaihen"},
            {"repo_slug": "ouncebrew/ounce-hbmenu", "canonical_repo_url": "https://github.com/ouncebrew/ounce-hbmenu"},
            {"repo_slug": "thedavidweng/kaiupdater", "canonical_repo_url": "https://github.com/thedavidweng/kaiupdater"},
            {"asset": _asset(name="hbmenu.nro")},
            {"asset": _asset(name="ftpd-plugin")},
            {"asset": _asset(name="sys.nso")},
            {"asset": _asset(name="bootstrap.bin")},
            {"default_target_rel": "sdmc:/kaihen/bin/hen/main"},
            {"platform": "switch1"},
            {"platform": "unknown"},
        ]
        for overrides in cases:
            document = _catalog([_package(**overrides)])
            errors = validate_catalog(document)
            self.assertTrue(errors, overrides)

    def test_slug_url_case_and_release_asset_host(self) -> None:
        package = _package(
            canonical_repo_url="https://github.com/exampleowner/exampleapp",
            asset=_asset(
                download_url="https://release-assets.githubusercontent.com/assets/example.nro",
            ),
        )
        self.assertEqual(validate_catalog(_catalog([package])), [])
        mismatch = _package(canonical_repo_url="https://github.com/Other/ExampleApp")
        self.assertTrue(any("canonical_repo_url" in item for item in validate_catalog(_catalog([mismatch]))))


class RegistryTests(unittest.TestCase):
    def test_repo_files_pass(self) -> None:
        self.assertEqual(check_repo_files(), [])

    def test_sources_rejects_missing_id_and_url_mismatch(self) -> None:
        missing = {
            "schema_version": 1,
            "sources": [
                {
                    "package_id": "example-app",
                    "repo_slug": "ExampleOwner/ExampleApp",
                    "canonical_repo_url": "https://github.com/ExampleOwner/ExampleApp",
                    "added_at": WHEN,
                }
            ],
        }
        self.assertTrue(any("github_repo_id" in item for item in validate_sources(missing)))
        mismatch = copy.deepcopy(missing)
        mismatch["sources"][0]["github_repo_id"] = 5
        mismatch["sources"][0]["canonical_repo_url"] = "https://github.com/Other/ExampleApp"
        self.assertTrue(any("canonical_repo_url" in item for item in validate_sources(mismatch)))

    def test_overrides_reject_hardcoded_fields_and_protected_targets(self) -> None:
        for key, value in (("sha256", SHA), ("download_url", "https://github.com/a/b/c"), ("version", "1.0.0")):
            document = {"schema_version": 1, "overrides": {"example-app": {key: value}}}
            errors = validate_overrides(document)
            self.assertTrue(any(key in item for item in errors), errors)
        protected = {
            "schema_version": 1,
            "overrides": {"example-app": {"default_target_rel": "sdmc:/kaihen/bin/hen/main"}},
        }
        self.assertTrue(validate_overrides(protected))
        hbmenu = {
            "schema_version": 1,
            "overrides": {"example-app": {"default_target_rel": "switch/hbmenu.nro"}},
        }
        self.assertTrue(validate_overrides(hbmenu))

    def test_excluded_repos_need_no_package_id(self) -> None:
        document = {
            "schema_version": 1,
            "overrides": {},
            "excluded_repos": {"ouncebrew/kaihen": {"reason": "read-only diagnostics only"}},
        }
        self.assertEqual(validate_overrides(document, known_package_ids=set()), [])

    def test_eligibility_helper_covers_custom_repositories(self) -> None:
        ok, reason = check_repo_and_asset_eligibility(
            "ouncebrew/kaihen",
            asset_name="hen.nro",
            target_rel="switch/hen.nro",
        )
        self.assertFalse(ok)
        self.assertIn("protected repository", reason)
        ok, reason = check_repo_and_asset_eligibility(
            "ExampleOwner/ExampleApp",
            asset_name="payload.bin",
        )
        self.assertFalse(ok)
        self.assertIn("payload.bin", reason)
        ok, reason = check_repo_and_asset_eligibility(
            "ExampleOwner/ExampleApp",
            target_rel="switch/tmp/payload.nro",
        )
        self.assertFalse(ok)
        self.assertEqual(reason, "target_rel is protected: switch/tmp/payload.nro")
        ok, _reason = check_repo_and_asset_eligibility(
            "ExampleOwner/ExampleApp",
            asset_name="Example.nro",
            target_rel="switch/Example/Example.nro",
            member_path="Example.nro",
        )
        self.assertTrue(ok)


class CliTests(unittest.TestCase):
    def test_check_repo_files_cli(self) -> None:
        result = subprocess.run(
            [sys.executable, "-m", "tools.catalog.schema_validator", "--check-repo-files"],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")

    def test_catalog_cli_rejects_bad_document(self) -> None:
        document = _catalog()
        document["schema_version"] = 2
        path = REPO_ROOT / "tests" / "_tmp_catalog_cli.json"
        try:
            path.write_text(json.dumps(document), encoding="utf-8")
            result = subprocess.run(
                [sys.executable, "-m", "tools.catalog.schema_validator", "--catalog", str(path)],
                cwd=REPO_ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(result.returncode, 1)
            self.assertIn("schema_version", result.stderr)
        finally:
            path.unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main()
