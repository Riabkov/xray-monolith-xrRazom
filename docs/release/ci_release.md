# Release workflow

Status: works for dev builds, Slim and Full; rc and release have not been run †. `.github/workflows/xrr-release.yml` builds xrRazom on GitHub-hosted
runners and publishes it as a release. It runs only when started by hand (Actions → Release → Run
workflow); nothing builds on push or pull request.

## Inputs

| Input | Values | Effect |
|---|---|---|
| `kind` | `dev` | Pre-release `v<version>-dev.<commit>`, the same string as the build's version; older dev releases stay until deleted by hand. Any branch |
| | `rc` | Pre-release `v<version>-rc.<n>`; `n` is one past the highest rc of that version among tags and drafts. `develop-mt` only |
| | `release` | `v<version>`. `develop-mt` only |
| `bundle` | `Slim`, `Full`, `All` | Which zips `release.ps1` assembles |
| `configs` | `all`, `DX11-AVX` | `DX11-AVX` is for dev builds; its zip is marked partial. rc and release refuse it |

Every kind lands as a **draft**, visible only to collaborators; publishing it is done by hand on the
Releases page, and a dev or rc keeps its pre-release flag. A draft has no git tag until it is
published.

Runs go one at a time, and GitHub keeps only one waiting: starting a run while another already waits
cancels the waiting one.

`<version>` is `XRR_MOD_VERSION` in `net/xrr_net_handshake.cpp`. An rc or release whose `v<version>`
is already released or drafted is refused: bump the version at the start of a release cycle, before
the first rc.

## The build tag

Every build compiles a tag onto `XRR_MOD_VERSION` (`Invoke-XrrCompile -BuildTag`, through the MSBuild
property `XrrBuildTag` to the `XRR_BUILD_TAG` define on `xrr_net_handshake.cpp` alone):

| Build | Version |
|---|---|
| `build.ps1`, `build_gamma.ps1` | `1.6-local.<commit>` |
| workflow `dev` | `1.6-dev.<commit>` |
| workflow `rc` | `1.6-rc.<n>` |
| workflow `release`, or `release.ps1` without `-Tag` | `1.6` |

The host rejects a `HELLO` whose version differs from its own
([session_lifecycle.md](../guides/session_lifecycle.md#connect-the-hello-checks)), so a build only plays
with the same build. Two machines building one commit with different uncommitted edits still match.
Each commit changes the define, so the first compile after a commit relinks the exe; a script-only
change deploys with `-SkipBuild`.

`release.ps1 -SkipBuild` refuses an exe that does not contain the version it is cutting, which catches
staging local exes under a release name. `release.ps1` without `-Tag` refuses uncommitted changes, so
a bare release version always names committed code.

## Jobs

1. **identity** (Linux): reads the version, picks the tag and release name, refuses rc/release off
   `develop-mt`. For a Full bundle it also refuses to start the compile while a ModDB package is
   missing from the `Mod Packages` draft. It and **assemble** get write access only to list drafts,
   which the API shows to writers alone.
2. **build** (Windows, VS 2026 image): one job per project configuration, `DX8..DX11` and
   `DX8-AVX..DX11-AVX`. The four renderers of one share every object but the renderer's, so a job
   builds them in turn. Uploads the exes and one zipped `.pdb` per exe.
3. **assemble** (Windows): installs the networking runtime, fetches the mods, and runs
   `release.ps1 -SkipBuild` over the downloaded exes.
4. **publish** (Linux): creates the draft with the bundles and PDB zips.

## Inputs that are not in this repo

- **Steamworks SDK and `GameNetworkingSockets.dll`:** the private repo `Riabkov/xrr-ci-inputs`
  (`sdk/` in the SDK's own layout for `tools\setup_steamworks.ps1`, `runtime/` for the DLL). The SDK is
  Valve's and may not be redistributed, so it never goes on a release. Jobs clone it with a read-only
  deploy key whose private half is the Actions secret `XRR_CI_INPUTS_KEY`. Updating the SDK means
  committing the new files there.
- **Mods on GitHub** (xAGNA, MCM): `tools\fetch_mods.ps1` downloads them at pinned commits. A Slim
  bundle needs nothing else.
- **ModDB packages** (FDDA, the two UA archives): ModDB serves files only to a browser, so the Full
  bundle reads them from a draft release named `Mod Packages`, uploaded by hand with the exact file
  names and MD5s in `tools\fetch_mods.ps1`. Drafts are visible only to collaborators. Never publish
  this one. To add or replace a package:
  `gh release upload mod-packages <file> --repo Riabkov/xray-monolith-xrRazom`.
- **`xrr_ua_fixes.zip`**, on the same draft: our corrected `configs/text/ukr/*.xml` and the Agroprom
  megaphone sounds, installed over the two UA archives. The corrected texts are gitignored, so after
  editing one, rebuild this archive from every file that differs from the ModDB originals, under a new
  name, and update its row in `tools\fetch_mods.ps1`; otherwise the Full bundle ships the old text.

A package whose MD5 does not match counts as missing: **assemble** passes every `Bundle = 'Full'` mod to
`fetch_mods.ps1 -Require`, which fails the job instead of packing the mod without its payload.

## Not verified

A Full bundle has been built with `DX11-AVX` alone, not with all configurations, and no CI-built Full
bundle has been installed and played †.
