# KaiUpdater Configuration Reference

KaiUpdater does not need a hand-written JSON file. Launch it from `hbmenu` and it discovers `.nro` files under `sdmc:/switch/`, matches them to the embedded or refreshed catalog, and creates `sdmc:/config/kaiupdater/` as it records bindings and installs. This page lists those files, the optional `config.json` and legacy `repos.json`, and what **Minus** can change on the console.

Field names match the files the app writes. See [`README.md`](../README.md) for install steps and controls.

## On-Disk Layout

All KaiUpdater files on the console live under `sdmc:/config/kaiupdater/`:

| File | Purpose |
|---|---|
| `bindings.json` | Source Bindings, keyed by `canonical_target_rel`. Each row records `source_kind` (`catalog_package` or `custom_repo`), `package_id`, `github_repo_id`, `repo_slug`, confirmation, `reconfirmation_required` (set when a bound `.nro` is replaced externally by bytes not attributable to the bound repository), the hash confirmed locally, and the original catalog identity used by Restore Upstream Source. |
| `custom_repos.json` | Custom repository definitions, kept per target and `owner/repo` so a previous fork remains defined after the active binding changes. Holds `name`, `asset`, `type` (`nro` or `zip`), `prerelease`, optional `pinned_tag`, and optional `sha256_asset`. |
| `state.json` | `Installation Record` store with `schema_version = 2`, keyed by `canonical_target_rel`. Records `repo`, `package_id`, `github_repo_id`, `release_id`, `release_tag`, `asset_id`, `asset_name`, `nacp_version`, `installed_paths`, `installed_sha256`, and `installed_at`. A crashed replace may leave `state.json.prev` and `state.json.tmp`; startup restores `.prev` and does not treat a missing primary as an empty store. |
| `catalog_v1.json` | Cached official catalog document. Replaced only after the downloaded body validates. Missing or invalid cache falls through to the embedded snapshot. |
| `catalog_meta.json` | Catalog conditional-request metadata (`ETag`) and the HTTPS `Date` clock sample used for the 72-hour freshness window. Reconstructable; not an installation record. |
| `cache.json` | GitHub Releases conditional cache (`ETag`, `Last-Modified`, cached release summary, rate-limit reset) for custom sources and on-demand Release Notes. |
| `local_hashes.json` | Discovery hash cache keyed by path, size, and mtime. A target is hashed again before installation. |
| `config.json` | Optional. `github_token` and request timeouts. Not required for catalog or public releases. |
| `repos.json` | Optional legacy `v0.1.0` app list. Read only. The first launch copies entries that do not already have a binding into `custom_repos.json` and `bindings.json`, then leaves this file unchanged so the migration can be retried. |
| `journal.json` | Active `Transaction Journal` (`schema_version = 2`) used for crash recovery on startup. `journal.json.prev` and `journal.json.tmp` are recovery sidecars, not a second journal. |
| `tmp/` | `Staging Area` and transient backups (`tx_<tx_id>_stage.part`, `tx_<tx_id>_backup.bak`). |
| `last-install-error.log` | Latest ZIP extraction failure. The failure dialog shows where to find this report. It records the archive hashes, expected size, failing ZIP operation and library error codes, with no download URL or credentials. Attach it when reporting a ZIP failure. |

`canonical_target_rel` is the SD-relative path with no `sdmc:` prefix, for example `switch/KaiLocale/KaiLocale.nro`. Bindings, custom repositories, the catalog cache, the HTTP cache, and installation state stay in separate files so changing a fork does not drop the install record.

## Legacy `repos.json` (`v0.1.0`)

```json
{
  "apps": [
    {
      "name": "KaiLocale",
      "repo": "thedavidweng/kailocale",
      "asset": "KaiLocale.nro",
      "target": "sdmc:/switch/KaiLocale/KaiLocale.nro",
      "sha256_asset": "SHA256SUMS"
    }
  ]
}
```

| Field | Required | Description |
|---|---|---|
| `name` | Yes | Display name. Discovery uses the NACP title when the file is installed. |
| `repo` | Yes | GitHub repository in `owner/repo` format. |
| `asset` | Yes | Exact asset filename or glob (`*`, `?`), matched case-sensitively against release assets. |
| `type` | No | `nro` (default) or `zip`. A custom `zip` entry is not installed unless it is a reviewed catalog Single-NRO ZIP (Contract 1). |
| `target` | When `type=nro` | Destination `.nro` path under `sdmc:/switch/`. Migration stores the normalized `canonical_target_rel`. |
| `extract_to` | Legacy ZIP configuration | Not an install destination. Contract 1 uses the catalog's declared NRO member. |
| `version_nro` | Legacy ZIP configuration | Not used. Contract 1 reads the extracted NRO's NACP. |
| `prerelease` | No | `true` to consider non-draft prereleases via `/releases`; default `false` (`/releases/latest`). Catalog packages use the reviewed channel instead. |
| `sha256_asset` | No | Checksum manifest asset name (for example `SHA256SUMS`), used alongside GitHub's asset `digest`. If set but missing from a release, the update is refused. |

A legacy `state.json` with `schema_version = 1`, or v2 rows still keyed by `"<repo>\|<canonical_target>"`, is loaded losslessly and rewritten under `canonical_target_rel`. Repository and package identities stay mutable attributes of that key.

## `config.json`

```json
{
  "github_token": "github_pat_...",
  "request_timeout_sec": 20
}
```

The token is only sent to `https://api.github.com/`. Use a fine-grained token with no extra permissions; public release data needs none. Catalog refresh uses the fixed GitHub Pages origin and does not send the token.

## Managing sources on the console

**Minus** opens Manage Sources. The items depend on the focused app:

| Item | When it appears | What it does |
|---|---|---|
| Add App from GitHub URL | Always | Opens `swkbd`. Enter `owner/repo` or a GitHub release URL to add a cataloged or custom app under `sdmc:/switch/<name>/`. |
| Bind / Switch Source for Selected App | The target is not protected or unauthorized | Opens `swkbd` with the current repository filled in. The previous custom definition is kept. The next install asks you to confirm replacement. |
| Restore Upstream Source | The binding still remembers a different original catalog package | Points the binding back at that package. No files are written under `sdmc:/kaihen/` or outside the app target. |
| Switch Channel: Stable -> Prerelease / Prerelease -> Stable | Selected app uses a custom repository | Toggles `prerelease` in `custom_repos.json` (clearing any pinned tag when switching channels) and re-checks the repository. |
| Unbind / Remove Custom Source | Selected app has a persisted binding or custom source | Removes the binding and custom source record without deleting the installed `.nro` on the SD card, then re-runs local identification. |
| Update Manually / Resume KaiUpdater Updates | The focused target is eligible and the catalog allows KaiUpdater updates | Toggle the setting for this SD path while preserving its binding and installation record. Apps marked for manual updates appear in the inventory with **Manual update** and are skipped during individual and batch installs. |
| Select Release Asset | Custom release exposes multiple eligible `.nro` or Single-NRO ZIP assets | Opens an interactive picker so you can persist the exact asset filename in `custom_repos.json`. |
| View Release Notes | The focused app has release metadata | Fetches release notes on demand with `ETag` / `If-None-Match` caching. Offline failures degrade inside the dialog without changing update status. |
| kaiHEN System Diagnostics (Read-Only) | Always | Displays live `libkaihen` `HenStatus` and published IPC plugins, and `sdmc:/kaihen/system.json` shared-library verification. |

Ambiguous catalog matches open Confirm Source from **A** instead. Up and Down browse every candidate URL and channel before the binding is saved. Unconfirmed, stale, and local-hash-only custom packages stay out of **Y** batch updates.

## Status labels

The list still uses the installer's status, with a catalog-specific line in the detail dialog:

| Label | Meaning |
|---|---|
| Check mark, no label | Up to date: the installed NACP version matches the catalog or release. **A** opens Release Notes. |
| **Update Available** | A newer release exists. Eligible for **Y** when the source is confirmed, the asset is verified, and catalog plus package metadata are inside 72 hours of the HTTPS `Date`. |
| **Not Installed** | The target file does not exist yet. Installed separately, not by **Y**. |
| **Asset Changed** | Same NACP version, different bytes. **A** offers Reinstall Latest and defaults to Cancel. |
| **Local Newer** / **Unknown Version** | The installed file is newer than, or cannot be compared with, the release. Overwriting needs confirmation. |
| **Source confirmation required** | More than one catalog package matches. Confirm before any install. Excluded from **Y**. |
| **Ambiguous Asset** | More than one release asset matches. Use a more specific name or a release tag with one NRO. |
| **Unsupported package/asset** | Custom ZIP without Contract 1 metadata, ineligible repository, or a non-NRO destination. |
| **Missing Checksum** | `sha256_asset` is configured but the release does not include it. |
| **Blocked Target** | `target` is a protected path or outside `sdmc:/switch/*.nro`. |
| **Stale metadata** / **Rate Limited** / **Check Error** | Freshness could not be established, or GitHub refused or failed the request. Cached data is shown when available. Batch update stays off. |

See [catalog governance](catalog-governance.md) for publication rules. The client behavior above is what the current build does; publication automation is specified separately.
