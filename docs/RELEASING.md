# Build and publish a Windows release candidate

The mod is a proof of concept in heavy development. Publish Windows release candidates on GitHub Releases for people testing and [reporting bugs](https://github.com/hypnotoadtrance/silverfish-coop/issues/new). Ask players to wait for a stable release for regular play. Each release tag identifies the source revision used to build it. Keep the ZIP as a release asset and keep game files, saves, credentials, and local build directories outside Git. [GitHub Releases](https://github.com/hypnotoadtrance/silverfish-coop/releases)

## Build the ZIP on Windows

Use a local Windows x64 machine with the qualified Steam installation, the pinned UE4SS v4.0.0 release, and the matching C++ build dependencies. Build from one committed revision throughout. [Native add-on build](../native/README.md) · [Embedded runtime build and manifest pin](../native/embedded_runtime/README.md#build-and-layout)

1. Build the embedded Python runtime from the committed release revision and compute its `runtime-manifest.json` SHA-256.
2. Build both native DLLs from that revision with the pinned UE4SS toolchain and `Game__Shipping__Win64` CMake configuration. Set `SILVERFISH_RELEASE_REVISION` to the full commit, `SILVERFISH_BUILD_EMBEDDED_RUNTIME=ON`, `SILVERFISH_CPYTHON_INCLUDE_DIR` to the matching Python headers, and `SILVERFISH_RUNTIME_MANIFEST_SHA256` to the manifest hash. Build `SilverfishCoopNative` and `SilverfishCoopEmbeddedRuntime` with Ninja tracking the full dependency graph. Use a fresh build directory if a previous build used objects from manual relinks or a different checkout.
3. Run `bootstrap.resident_drop` from the repository root. Set the paths in the example to your matching local artifacts. Use a new output filename. The older installer-based and F7 packagers are still available for their test layouts. [Legacy tooling](../bootstrap/README.md#maintainer-setup-for-test-layouts)

```powershell
$sfRevision = (git rev-parse HEAD).Trim()
$sfVersion = "rc-$($sfRevision.Substring(0,7))"
$sfRuntimeDigest = (Get-FileHash -Algorithm SHA256 "$sfRuntime\runtime-manifest.json").Hash.ToLowerInvariant()
cmake -S native -B $sfNativeBuild -G Ninja `
  "-DSILVERFISH_UE4SS_SOURCE_DIR=$sfUe4ssSource" -DCMAKE_BUILD_TYPE=Game__Shipping__Win64 `
  "-DSILVERFISH_RELEASE_REVISION=$sfRevision" -DSILVERFISH_BUILD_EMBEDDED_RUNTIME=ON `
  "-DSILVERFISH_CPYTHON_INCLUDE_DIR=$sfCpythonInclude" "-DSILVERFISH_RUNTIME_MANIFEST_SHA256=$sfRuntimeDigest"
cmake --build $sfNativeBuild --target SilverfishCoopNative SilverfishCoopEmbeddedRuntime
& $sfPython -m bootstrap.resident_drop `
  --output "$sfReleaseFolder\Silverfish-Coop-RC-$($sfRevision.Substring(0,7)).zip" `
  --version $sfVersion --revision $sfRevision `
  --shipping "$sfGame\SilverFish\Binaries\Win64\SilverFish-Win64-Shipping.exe" `
  --ue4ss $sfUe4ssRelease --include-loader `
  --cpp-addon $sfGameplayDll --embedded-addon $sfEmbeddedDll --embedded-runtime $sfRuntime `
  --native-foreground --steam-api $sfSteamApi
```

`$sfPython` is the Python interpreter with the repository requirements installed. `$sfSteamApi` points to the matching redistributable `steam_api64.dll` from Steamworks. `$sfReleaseFolder` should already exist. The packager reports the ZIP’s SHA-256. Use the complete ZIP for both first installs and updates. The package contains the mod and bundled runtime and loader files. Players use their own Steam installation.

The foreground packager checks the source revision and build configuration in both DLLs, the revision in the worker manifest, and the stock executable and cooked packages. It records the native and worker hashes alongside the ZIP’s checksum. Use `--native-only` and the selected `--native-proof` flags for the isolated test pair. [Foreground activation and upgrade steps](../bootstrap/README.md#foreground-steam-development-package)

The private packager checks the native bindings for the selected role and stock travel proofs. If it reports a missing binding, build the DLL with the named fixture before starting either replica. When a grouped summary omits a case, check the existing host and guest receipts against the campaign and visit before relaunching.

After the UE4SS build with the object-index and travel patches passes isolated startup and gameplay, a native foreground ZIP can bundle it with `--object-index-loader` and `--include-loader`. The packager verifies the DLL's pinned hash and keeps the upstream proxy, settings, and MIT license. Identify the modified loader in the release notes. [Loader patches and build](../native/README.md#experimental-object-index-check)

For a foreground upgrade test, start from a copied earlier co-op installation in a dedicated Windows profile. Follow the current upgrade instructions, keep the workspace, and test the supported campaign load separately. Verify the final ZIP contains no Lua files or private fixtures. The isolated loopback pair can use the same DLLs and worker under the private activation profile for Direct IP and gameplay. Confirm Steam invites, passwordless Public discovery, and joining again after a guest disconnect with separate Steam accounts. [Upgrade instructions](../bootstrap/README.md#update-an-older-installation)

## Verify and publish

1. Run the changed worker checks from the exact ZIP with `python -m tests.verify_packaged_worker --sha256 $sfZipHash --revision $sfRevision $sfZip tests.test_resident_drop tests.test_embedded_startup`. Apply the exact foreground ZIP to a clean test install and over an older supported resident install in dedicated Windows profiles. Keep the upgrade replica's old runtime directory. Check that the in-game title opens, both seats can host and join, and singleplayer saves remain isolated. Verify loading an existing co-op campaign when the release supports it. If a fundamental change makes earlier campaigns incompatible, verify the documented reset and fresh campaign. Record whether each check ran the ZIP's standalone worker, its DLLs and worker with private activation, or the foreground ZIP in game. [Worker check](../tests/verify_packaged_worker.py)
2. When the ZIP is ready to publish, create and push one annotated tag at the exact source commit used for the ZIP. Use `vYYYYMMDD.HHMMSS.0-rc.g<SHA>` with the UTC date, the UTC time as an integer, and the seven-character source revision. For example, `v20261127.103756.0-rc.gd9978a3` represents 10:37:56 UTC. The version increases throughout the day so GitHub can sort the tags by version. Existing tags keep their published URLs. On GitHub, open **Releases → Draft a new release** and select that tag. [GitHub release ordering discussion](https://github.com/orgs/community/discussions/8226#discussioncomment-1728546)
3. Include the Mountain Time publication date and short commit ID in the release title. State that the candidate is for testing and bug reports. Summarize changes, supported game build, installation, known issues, and the ZIP’s SHA-256. Record automated checks and human playtesting separately. If the exact ZIP is awaiting human verification, say so. Give testers a short list of actions, expected results, and details to include if they report a problem.
4. Attach `Silverfish-Coop-RC-*.zip` under the release assets and select **This is a pre-release**. Publish once the upload is complete, then open the release and verify the asset name and checksum. Keep the automatically generated **Source code** downloads available for readers who need the source snapshot.
5. Retain up to three published candidates for the current Mountain Time day and the newest candidate from each earlier publication day. Prune retired release entries together with their tags. Keep only the tags that back the builds still available on GitHub Releases.
6. Run `python tools/release_index.py` from the repository root after publishing and pruning. The index features the newest candidate with an uploaded ZIP. Run `python tools/release_index.py --check` to compare it with GitHub without rewriting it, then commit the refreshed index. GitHub's Releases page can order prereleases differently from their publication times. GitHub reserves its **Latest** badge for full releases. [Latest test build](RELEASES.md#latest-test-build) · [GitHub release API](https://docs.github.com/en/rest/releases/releases#update-a-release)

Review the README, player guide, installation steps, and known issues during the first repository update of each working day. Compare them with the published candidate and recent test evidence. The download index tracks each publication and pruning pass.

The current workflow builds locally and uploads through GitHub Releases. A future automated build would need a Windows runner with access to the pinned SDK dependencies and the qualified Steam executable. [GitHub’s release publishing guide](https://docs.github.com/en/repositories/releasing-projects-on-github/managing-releases-in-a-repository)

## Releases that require a fresh campaign

Development candidates can require a fresh co-op campaign when the save format changes. Begin maintaining save compatibility with the first official release. In that release's notes, name the affected versions, say whether migration is available, and explain that starting fresh resets the host world and its guest characters. Include the reset steps in the release itself. Tell hosts to close the game, pause Steam Cloud for Project Silverfish if enabled, and move `%LOCALAPPDATA%\SilverfishCoop\Resident\campaigns` and the optional `%LOCALAPPDATA%\SilverFish\Saved\SaveGames\SilverfishCoopCloud` folder to a backup outside AppData. Explain that hosts should leave the parent `SaveGames` folder in place, and then start a new co-op campaign. Include a link to the full instructions, including custom workspace locations and how to prevent automatic re-import of incompatible cloud backups. [Player reset instructions](PLAYING-COOP.md#reset-co-op-campaigns)
