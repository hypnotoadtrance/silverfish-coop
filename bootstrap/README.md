# Install and test the co-op mod

## Current Steam installation

1. Close Project Silverfish and download the same `Silverfish-Coop-RC-*.zip` on every PC. [Latest test build](../docs/RELEASES.md#latest-test-build)
2. In Steam, choose **Manage → Browse local files**. Before installing over another mod loader, back up `dwmapi.dll` and the `ue4ss` folder from `SilverFish/Binaries/Win64` outside the game directory. Keep that original backup through updates. The ZIP replaces the [bundled loader](../native/README.md#experimental-object-index-check) and `UE4SS-settings.ini`.
3. Merge the ZIP's `SilverFish` folder with the existing `SilverFish` folder beside `SilverFish.exe`. Replace bundled files when prompted. For updates, check the steps below before launching.
4. Launch through Steam and choose **Multiplayer**. Use Steam Networking or Direct IP to connect. [Player guide](../docs/PLAYING-COOP.md)

### Update an older installation

With the game closed, open `SilverFish/Binaries/Win64/ue4ss/Mods`.

1. **Older Lua builds.** In `mods.txt`, set `SilverfishCoop` and `SilverfishCoopBootstrap` to `0` if listed. Remove or rename `enabled.txt` in those two old module directories if present.
2. **Old startup files.** Move `resident-install.json` and `resident-native-only.json` out of `SilverfishCoopEmbeddedRuntime` if present. Keep the new `resident-portable.json` and `resident-native-foreground.json`.
3. **Current modules.** Both `SilverfishCoopNative` and `SilverfishCoopEmbeddedRuntime` need the ZIP's `enabled.txt` markers. No `mods.txt` entries are required. If either name appears, keep exactly one enabled line for that module, such as `SilverfishCoopNative : 1`.

If **Multiplayer** is missing after an update, move those two current module folders outside the game and extract the complete ZIP again. The DLL selects its matching `runtime-…` directory automatically. A missing, changed or extra file in that directory can prevent startup.

Keep the campaign workspace at `%LOCALAPPDATA%\SilverfishCoop\Resident`. Follow the [save reset steps](../docs/PLAYING-COOP.md#reset-co-op-campaigns) only if the release requires a fresh campaign.

### Remove co-op

1. Close the game. Move `SilverfishCoopNative` and `SilverfishCoopEmbeddedRuntime` out of `SilverFish/Binaries/Win64/ue4ss/Mods`. Remove their lines from `mods.txt` if listed. Leave older co-op Lua modules disabled.
2. Move `SilverFish/silverfish-coop-stage.json` and `SilverFish/Silverfish-Coop-README.txt` out of the game directory.
3. If co-op alone installed the loader and no other mods use it, move `dwmapi.dll` and `ue4ss` out of `SilverFish/Binaries/Win64`. For a shared loader, preserve the other mods and restore any loader files and settings you replaced from your backup.

Keep the game's `SaveGames` folder and the co-op workspace intact. Removing the mod needs no save reset.

## Maintainer setup for test layouts

### Foreground Steam development package

Build the player ZIP with `bootstrap.resident_drop --native-foreground` and the matched Steamworks redistributable. Use the release build guide for native provenance and runtime inputs. The foreground package starts from the stock title and targets the Windows Steam installation. [Release build guide](../docs/RELEASING.md)

### Private native-only replicas

Build a private package with `--native-only`, adding the relevant `--native-proof` flags. Extract it to an isolated stock replica with the matching loader. Configure a workspace outside the game directory.

```powershell
python -m bootstrap.resident_boot_config --native-only --isolated --bind 127.0.0.1 --game $replica --work $workspace
```

Start the replica with `-SilverfishCoopIsolated -RenderOffScreen -NoSteam` and the exact private `-userdir` under `$workspace/titles/local/game-user` for the default seat. Use this activation for automated startup and Direct IP gameplay checks. Record the activation used when sharing test results. [Release verification](../docs/RELEASING.md#verify-and-publish)

### Historical F7 coordinator fixtures

The earlier F7 title adapter, installer-based trial, and coordinator tools have their own build and test instructions. Use an isolated replica and the checkout that matches the test layout. [Historical setup and checks](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/bootstrap/README.md#historical-f7-coordinator-fixtures) · [Native title adapter](native/README.md)
