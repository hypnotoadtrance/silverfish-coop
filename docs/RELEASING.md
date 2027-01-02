# Build and publish a Windows release candidate

A candidate is a test build from one committed source revision. The release ZIP contains the mod and its redistributable dependencies. Keep stock game files, personal saves, credentials, and build outputs outside Git.

## Build the ZIP on Windows

Use an x64 Visual Studio Developer PowerShell with CMake, Ninja, the pinned UE4SS toolchain, the qualified Steam installation, and the repository's Python dependencies. Use a clean build directory if prior outputs came from another checkout or a manual relink. [Native toolchain](../native/README.md#build-the-matched-runtime-and-add-on) · [Packaged Python runtime](../native/embedded_runtime/README.md#build-and-layout)

Set `$sfDependencyCache`, `$sfRuntime`, `$sfNativeBuild`, `$sfUe4ssSource`, `$sfCpythonInclude`, and `$sfPython` to the matching local paths. Set `$sfGame` to the stock game directory and `$sfUe4ssRelease` to the pinned loader distribution. Set `$sfObjectIndexLoader` to the patched `UE4SS.dll`, `$sfSteamApi` to the pinned `steam_api64.dll`, and `$sfReleaseFolder` to an existing output directory. [Loader patch order](../native/README.md#experimental-object-index-check)

```powershell
$sfRevision = (git rev-parse HEAD).Trim()
$sfVersion = "rc-$($sfRevision.Substring(0,7))"
& $sfPython -m bootstrap.embedded_runtime_build build `
  --cache $sfDependencyCache --source (Get-Location).Path --revision $sfRevision --output $sfRuntime
$sfRuntimeDigest = (Get-FileHash -Algorithm SHA256 "$sfRuntime\runtime-manifest.json").Hash.ToLowerInvariant()

cmake -S native -B $sfNativeBuild -G Ninja `
  "-DSILVERFISH_UE4SS_SOURCE_DIR=$sfUe4ssSource" -DCMAKE_BUILD_TYPE=Game__Shipping__Win64 `
  "-DSILVERFISH_RELEASE_REVISION=$sfRevision" -DSILVERFISH_BUILD_EMBEDDED_RUNTIME=ON `
  "-DSILVERFISH_CPYTHON_INCLUDE_DIR=$sfCpythonInclude" "-DSILVERFISH_RUNTIME_MANIFEST_SHA256=$sfRuntimeDigest"
cmake --build $sfNativeBuild --target SilverfishCoopNative SilverfishCoopEmbeddedRuntime
$sfConfig = Join-Path $sfNativeBuild 'Game__Shipping__Win64'
$sfZip = Join-Path $sfReleaseFolder "Silverfish-Coop-RC-$($sfRevision.Substring(0,7)).zip"

& $sfPython -m bootstrap.resident_drop `
  --output $sfZip --version $sfVersion --revision $sfRevision `
  --shipping "$sfGame\SilverFish\Binaries\Win64\SilverFish-Win64-Shipping.exe" `
  --ue4ss $sfUe4ssRelease --include-loader --object-index-loader $sfObjectIndexLoader `
  --cpp-addon "$sfConfig\SilverfishCoopNative\main.dll" `
  --embedded-addon "$sfConfig\SilverfishCoopEmbeddedRuntime\main.dll" --embedded-runtime $sfRuntime `
  --native-foreground --steam-api $sfSteamApi
```

The packager checks that both DLLs and the worker derive from the selected revision. It verifies the Windows build configuration, stock executable, cooked packages, and patched loader. Use a new ZIP filename and retain the packager's output, including its checksums.

## Verify and publish

1. Select a batch of tests for the changes. Run the packaged worker with `python -m tests.verify_packaged_worker --sha256 $sfZipHash --revision $sfRevision $sfZip tests.test_resident_drop tests.test_embedded_startup`. Use `--snapshot-test-shim` for tests that require the offline comparator. [Packaged worker verifier](../tests/verify_packaged_worker.py)
2. Run clean and upgrade installation checks. Confirm the foreground ZIP contains zero Lua scripts and private fixtures. For the running-game check, use a dedicated Windows profile for the foreground ZIP or a private isolated ZIP with the same DLLs and worker. Record the activation, number of launches, exact checks run, and save baselines. Test joining, travel, reconnect, and Save and Quit where the changes warrant them. [Private activation](../bootstrap/README.md#private-native-only-replicas) · [Upgrade steps](../bootstrap/README.md#update-an-older-installation)
3. Create and push an annotated tag on the exact build commit. Use `vYYYYMMDD.HHMMSS.0-rc.g<SHA>` with UTC date, UTC time as an integer, and the seven-character source revision. For example, `v20261127.103756.0-rc.gd9978a3` represents 10:37:56 UTC.
4. Draft a GitHub **pre-release** with its Mountain Time publication date and short commit ID in the title. Attach the ZIP and include its checksum, changes, install guidance, and a short playtest route. Report packaged checks, isolated gameplay, and separate-PC Steam playtesting as distinct evidence. Verify the asset after publication. [GitHub releases](https://github.com/hypnotoadtrance/silverfish-coop/releases)
5. Keep up to three candidates published on the current Mountain Time day and the newest candidate from each earlier publication day. Retire superseded entries and their corresponding tags. Run `python tools/release_index.py`, then `python tools/release_index.py --check`, and commit the refreshed index. The index orders downloads by publication date. [Latest test build](RELEASES.md#latest-test-build)

Review the README, player guide, install guide, and known issues against the candidate and the latest evidence during the first repository update of each working day.

## Preparing a stable release

Before the first official release, check the actual ZIP on two Steam accounts and separate PCs. Run a fresh lobby, switch equipment, trade, travel, reconnect after an interruption, and resume a saved campaign. Include a party wipe and an ending on a disposable copy. Record both players' results, the game version and the ZIP checksum. Local Direct IP sessions exercise gameplay, but cannot confirm Steam relay timing, overlay invitations or audio on another PC.

Build the stable package from the tested source with a matching version and tag such as `v1.0.0` and a single `Silverfish-Coop-v1.0.0.zip` asset. Recheck its manifest, clean install, upgrade and startup. Set the GitHub release target to the full 40-character source commit. Publish it as the latest official release after verifying the draft asset and its checksum. Retain stable releases when pruning candidates.

Check size as well as the upload state. The download index excludes empty files. The in-game notifier checks the uploaded status, name and exact URL, so it can still announce an empty asset. Confirm the downloaded bytes match the release checksum.

Stable installations check GitHub's latest official release for a higher version. Test builds check recent publications for a newer build. Both require a descendant commit and an exact download URL. The notification opens the release page. Players install updates manually.

## Releases that require a fresh campaign

Name the affected versions in the release notes and explain whether migration is available. A fresh campaign resets the host's co-op world and guest characters. Direct hosts to back up their co-op workspace and optional Steam Cloud backup before starting again. Keep the full reset procedure in one place. [Player reset instructions](PLAYING-COOP.md#reset-co-op-campaigns)
