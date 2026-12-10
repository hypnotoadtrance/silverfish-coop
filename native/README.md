# Native C++ playtest

The C++ add-on hooks the stock `Player_FP_C:Die` Blueprint function in a stage built with the original game packages. The explicit diagnostic arms one authority pawn for one call. The paired playtest renews a short-lived scope for the exact host and authenticated guest after their native health becomes independent.

## Build the matched runtime and add-on

Fetch UE4SS v4.0.0 with recursive submodules. The release points to UEPseudo `6f8683ffb1be2425e649fc3817189b99316cad0f` and PatternSleuth `1d90b02c7610b595f940af04ce97e0f6feb06923`. Epic-linked GitHub access is needed for UEPseudo. Keep the SDK checkout and build outputs in the local Tools workspace. [UE4SS C++ build guide](https://github.com/UE4SS-RE/RE-UE4SS/blob/v4.0.0/docs/guides/creating-a-c%2B%2B-mod.md)

From an x64 Visual Studio Developer PowerShell with CMake, Ninja, and a Windows MSVC Rust toolchain on its path, run from the mod repository root. The pinned Rust dependency uses edition 2024 and let chains, so use Rust 1.88 or newer. The validated build used MSVC 19.44 and Rust 1.100.0.

```powershell
cmake -S native -B $sfBuild -G Ninja "-DSILVERFISH_UE4SS_SOURCE_DIR=$sfUe4ssSource" -DCMAKE_BUILD_TYPE=Game__Shipping__Win64
cmake --build $sfBuild --target SilverfishCoopNative
$sfConfig = Join-Path $sfBuild 'Game__Shipping__Win64'
$sfCppRuntime = Join-Path $sfConfig 'bin\UE4SS.dll'
$sfCppAddon = Join-Path $sfConfig 'SilverfishCoopNative\main.dll'
```

Use the current `SilverfishCoopNative` CMake target output as the release ZIP's gameplay DLL.

## Travel URL dispatch

The UE4SS `LoadMap` detour borrows its entry URL while dispatching callbacks. Registered callbacks and the original engine call still receive their by-value URL arguments. The entry parameter remains owned by the detour and is destroyed there. This removes the extra internal copies at detour entry and at the pre- and post-callback loop boundaries. Apply the patch after the object-index patches and rebuild the loader with the same Windows x64 UE4SS v4.0.0 toolchain. Check the export names and ordinals, then verify the pinned DLL on the isolated paired travel route. [Travel dispatch patch](patches/ue4ss-v4-loadmap-url-dispatch.patch)

Apply the map callback isolation patch after the travel dispatch patch. During `LoadMap`, the loader logs and retires a callback that throws a C++ exception, then continues to later callbacks in the same phase. [Map callback isolation patch](patches/ue4ss-v4-loadmap-callback-isolation.patch)

## Experimental object-index check

A cold isolated launch of the rc-f1633ae test package reported 1,534 actors in UE4SS's object index and 1,468 in the object array. The loader disabled the index, so the co-op title never became ready. The array scan omits unreachable object slots. The index scan in the pinned loader counts those slots.

The patch applies the array's lifetime rule to the index counts and requires each indexed object to match the pointer in its array slot. If only the actor counts disagree, the loader compares exact actor memberships and can repeat complete validation on later engine ticks. It allows up to three additional checks spaced 150 ms apart. The loader bundled with `rc-539d184` uses a 750 ms window. The development patch extends that window to five seconds so a slow startup frame can reach the first recheck. Structural failures and unresolved counts retain the array fallback. The patched Windows x64 DLL matches the official loader's 4,511 export names and ordinals. In a cold replay, the first scans counted 1,533 versus 1,468 live actors. Three immediate membership samples agreed on all 1,534 actors, and the first retry passed. The result confirms the initial counts sampled different startup populations in that run. [Index verification patch](patches/ue4ss-v4-object-index-verification.patch) · [Engine tick patch](patches/ue4ss-v4-object-index-engine-tick.patch)

The rebuilt loader with the five-second window passed 22 grouped Direct IP checks across two isolated executable launches. The pair completed manual reload, ammunition switching, ordinary travel, link recovery, and party wipe recovery. Both copied and original save baselines matched afterward.

To reproduce the bundled loader, apply the index verification patch with Git from the UE4SS checkout's `deps/first/Unreal` directory at `6f8683ffb1be2425e649fc3817189b99316cad0f`. Apply the engine tick patch from the root of the `30afe5fff94a94c2313e220b2002059a080da9a0` UE4SS checkout. Build with the pinned toolchain above and verify in an isolated game replica. The `rc-a7f34de` ZIP uses the patched loader. [Release and package](https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/v20261130.064958.0-rc.ga7f34de)

## Stage and verify

Select a new workspace for `$sfCppLab`. The stage manifest records both DLL hashes and gives the C++ lab a distinct compatibility fingerprint. Use the UE4SS release folder and Silverfish signatures described in the main README for the loader package and configuration.

Keep two dedicated executable paths for repeated Windows release tests. Reuse those replicas and give each run its own isolated save workspace. Windows Firewall's app rules apply to the executable path, so a new replica can raise a new prompt. The isolated portable title runs its Direct IP listener on `127.0.0.1`.

```powershell
& $sfPython -m tools.silverfish --work $sfCppLab stage --source $sfGame --ue4ss $sfUe4ss --signatures $sfSignatures --cpp-runtime $sfCppRuntime --cpp-addon $sfCppAddon
& $sfPython tests/live_smoke.py --work $sfCppLab --native-damage --native-backend cpp --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
```

The live check invokes native direct damage against a transient independent guest save. It checks that the native hook routed the result to co-op, the original save references were restored, both stock `Dead` flags stayed clear, and the guest retained the same pawn and could be revived. The smoke test also checks reconnect and restart.

## Native guest ownership

```powershell
& $sfPython tests/live_smoke.py --work $sfCppLab --native-inventory --native-damage --native-backend cpp-scoped --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-guest --native-pair --native-pickup --native-wipe --native-shop --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-guest --native-pair --native-fall --native-roster --native-pickup --native-guest-save --zones --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
```

The inventory check copies allowlisted inventory, equipment, and vitals from the stock save to a temporary guest SaveGame. It changes one guest-side native item value and verifies that the donor's value stays fixed. The report identifies an existing stock item or a synthetic Bandage in temporary guest storage. This check restores the normal pawn save references.

The paired playtest uses `host --fixtures --native-events --native-guest`. C++ rechecks pawn, controller, connection, world, and save ownership at the stock death call. The smoke test waits for scope renewal, triggers stock direct damage, and checks both in-place revives at 10% of native maximum HP. It tests friendly fire separately through the stock damage interface. The wipe check tests full native health at the saved rest location, removal of the guest Bandage from the backpack, and recovery by its owner through the co-op ledger.

The staged merchant quotes one Bandage from real infinite stock. `native-shop-buy` applies the quoted amount to the shared wallet before issuing the item. The sampled merchant quote is zero. Automated transaction tests cover positive prices and insufficient funds. The `status` JSON exposes the verified native inventory GUIDs, native pawn HP, downed state, wallet, and quest progress. The [current playtest backlog](../docs/KNOWN-ISSUES.md) records stock inventory, item-use, and finite-trade coverage.

For stock quest verification, use the portable title runner with `--stock-simmi-jammers --stock-streamed-board`. It covers the actual jammer objectives and shared payouts plus a live quest supplied by a streamed board. Use the two private replicas described in [the release test instructions](../docs/RELEASING.md).

## Authored travel

```powershell
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-walls --authored-zone --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-walls --observatory-zone --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-door --native-transport --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-gold --native-walls --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-blue --native-transport --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-stardust --native-seed --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-stardust --dream-early --native-seed --native-host-save --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-red --native-roster --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
& $sfPython tests/live_smoke.py --work $sfCppLab --native-zones --native-green --native-roster --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
```

For a manual run, start a new campaign with `host --native-zones --native-zone-walls --start-zone /Game/Classes/Maps/Maps_OverWorld/CrossRoads_P`. Invitations carry the native travel options. The qualified DeadBridge route uses the physical blocker and `DB_CR` arrival marker. The Cistern route uses the stock transition door and `CR_Cstrn` marker. In CrossRoads a Golden Cube in the host's backpack opens the qualified Gold Nexus route. The host service checks the active party within 15 meters and places guests near the host after travel. The host's `native_gold_request` event identifies which character is blocking a Golden Cube use. The host's campaign status records the committed cube GUID and settles its receipt after verified arrival. The `native-gold-*` local fixture actions are available in tests with `--fixtures`.

Add `--native-events --native-guest` for detached stock character saves and scoped native death handling. This combination supports a normal staged Direct IP session without fixture actions. Add `--native-expanded-zones` to opt into the expanded authored route catalog.

The Observatory route uses the stock `Obsv_Etr` exit and arrival marker in both directions. In fixture mode, `native-exit-position` and `native-exit-wall-probe` accept `--entrance Obsv_Etr` to select that exit in CrossRoads. Omit `--entrance` to select `DB_CR` there.

A Blue Cube use by the host reads the exact recorded Observatory or DeadBridge rest. In a campaign with no rest set, it uses the Observatory fallback. `native_blue_request` provides the distance-gate outcome, and `blue_travel_completed` records the live stock bed identity, reputation threshold, and verified arrival location. The Blue smoke test uses a rest-field fixture to exercise in-zone teleport and save restoration.

In CrossRoads, host Stardust use reaches Exchange when all Tarot flags are inactive. The natural smoke test waits the full stock-length visit. Add `--dream-early` to exercise the stock countdown actor's powered return. The host's structured status exposes the visit phase and deadline. `stardust_return_completed` records the exact stock rest placement. `--native-seed` checks the restored seed against the stock day-cycle random stream after restart.

The host save smoke test checks the Unreal save file against its campaign reference, verifies the host pawn adopted the same canonical save generation at startup, and inspects the exact remaining inventory GUID. The generated slots live in the campaign's isolated game profile. Keep that profile with the campaign JSON and backup when moving a campaign.

The Red Cube smoke test exercises a real stock use request, the distance gate, and the durable draw and debit. The `native_roster` status lists each native connection and its verified controller and pawn on the host. `--native-roster` checks the identity through relay reconnect. To exercise two concurrently enrolled guests, run:

```powershell
& $sfPython tests/live_multi_smoke.py --work $sfCppLab --vanilla-saved "$env:LOCALAPPDATA\SilverFish\Saved"
```

`--native-green` checks the live eligible destinations and faction relationships, the stock placement for the rolled map, and the durable charge. The guest save test verifies that the separate character's hashed Unreal save is reattached to the correct pawn and still contains the claimed Bandage after host restart. `--native-fall` reports the measured authoritative duration and vertical speed from the stock landing callback.
