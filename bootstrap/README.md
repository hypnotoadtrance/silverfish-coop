# Install and test the co-op mod

## Current Steam installation

1. Close Project Silverfish and download the same `Silverfish-Coop-RC-*.zip` on every PC. [Latest test build](../docs/RELEASES.md#latest-test-build)
2. In Steam, choose **Manage → Browse local files**. Merge the ZIP's `SilverFish` folder with the existing `SilverFish` folder beside `SilverFish.exe`. Replace files when prompted. The package also replaces its bundled UE4SS settings INI. [Bundled loader](../native/README.md#experimental-object-index-check)
3. Launch through Steam and choose **Multiplayer**. Use Steam Networking or Direct IP to connect. [Player guide](../docs/PLAYING-COOP.md)

### Update an older installation

Before launching a current native build after an older Lua or private test build:

1. Open `SilverFish/Binaries/Win64/ue4ss/Mods`. In `mods.txt`, set `SilverfishCoop` and `SilverfishCoopBootstrap` to `0` if listed. Remove or rename `enabled.txt` in those two old module directories if present.
2. Move `resident-install.json` and `resident-native-only.json` out of the `SilverfishCoopEmbeddedRuntime` directory if present. The current add-on selects the versioned runtime that matches its DLL.
3. Keep the co-op campaign workspace at `%LOCALAPPDATA%\SilverfishCoop\Resident`. If release notes require a fresh save, follow the campaign reset steps. [Save reset](../docs/PLAYING-COOP.md#reset-co-op-campaigns)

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
