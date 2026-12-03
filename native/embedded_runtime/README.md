# Embedded co-op runtime add-on

`SilverfishCoopEmbeddedRuntime` starts the packaged Python session worker inside the isolated Project Silverfish process. Once the engine tick hook runs on the game thread, it starts one worker thread. Python owns the typed startup request and acquires the exact host or guest engine lease before issuing gameplay commands. Native startup reads the launch environment and verifies the runtime package.

The staged host game starts without `-MULTIHOME` or `-port`. The campaign service passes the selected private UDP port to Unreal when it starts hosting, and verifies the socket belongs to that game and binds only to loopback. The guest still starts with `-MULTIHOME=127.0.0.1` and connects to its own local relay.

## Build and layout

Build this CMake target with the pinned x64 UE4SS toolchain. Supply the UE4SS checkout as `SILVERFISH_UE4SS_SOURCE_DIR`, the exact CPython 3.14 runtime's headers as `SILVERFISH_CPYTHON_INCLUDE_DIR`, and the lowercase SHA-256 of its package's `runtime-manifest.json` as `SILVERFISH_RUNTIME_MANIFEST_SHA256`. An unpinned build remains inactive. The DLL resolves the necessary Python exports when it loads the verified interpreter at runtime.

```text
stage/SilverFish/Binaries/Win64/ue4ss/Mods/
  SilverfishCoopEmbeddedRuntime/
    dlls/main.dll
    runtime/
      runtime-manifest.json
      python314.dll
      python314.zip
      python314._pth
      site-packages/...
      app/tools/silverfish/embedded_startup.py
```

From the repository root, cache the locked Windows x64 packages, then build the runtime from the exact co-op revision used for the windowless coordinator. The build uses the local cache and prints the SHA-256 needed by the CMake target.

```powershell
python -m bootstrap.embedded_runtime_build fetch --cache $dependencyCache
python -m bootstrap.embedded_runtime_build build --cache $dependencyCache --source $releaseCheckout --revision $commit --output $runtimePayload
```

Switch to that same co-op checkout before installing the matched package in an existing private C++ stage.

```powershell
python -m bootstrap.install_stage --work $workspace --embedded-addon $embeddedDll --embedded-runtime $runtimePayload
```

To create a new stage in the same command, add `--game $steamGame --ue4ss $ue4ssRelease --signatures $silverfishSignatures --cpp-addon $gameplayDll`. The stage copies stock game files from the local install and needs space for a full copy. The setup checks the runtime manifest against the native DLL's pin, verifies the payload and the matching Python and Lua sources, and publishes the enabled module. A repeat with the same package validates the existing installation. Keep an existing stage idle during setup. The module verifies the manifest pin, its Windows x64 and CPython build fields, and every payload file against the manifest before importing Python. Extra files, missing files, reparse points, an unexpected `._pth`, or altered contents refuse startup.

## Game datagram framing and reassembly

The embedded DLL registers its C++ game datagram codec as a CPython built-in before worker startup. The standalone Python tools use the matching Python implementation when that module is unavailable. Both use the same game fragment format and leave compressed payload decoding in the existing worker. [CPython built-in registration](https://docs.python.org/3.14/c-api/import.html#c.PyImport_AppendInittab)

For an offline parity check, build the [test shim](../../tests/fixtures/native_game_datagram_module.cpp) with the same x64 CPython headers and `Py_NO_LINK_LIB`, as `_silverfish_game_datagram_v1.pyd`. Put its directory on `PYTHONPATH` and run `python -B -m unittest tests.test_native_game_datagram tests.test_link`. The shim is for tests. The embedded DLL supplies the built-in in the player ZIP.

## Gameplay snapshot comparison

The worker compares ordinary typed snapshot values, builds changed rows and removal lists, and validates incoming patch keys in C++. Dictionary key order does not affect typed comparison. The native comparator compares matching keys in order, then looks up the remaining exact string keys if their order differs. It builds and applies sparse patches for sorted ASCII actor rosters in a single merge pass. The worker also copies gameplay views so optimistic local edits cannot modify the last confirmed network state. Python handles the snapshot envelope, Unicode actor roster comparison, custom objects, and copies beyond the native nesting limit.

Build the [snapshot test shim](../../tests/fixtures/native_snapshot_compare_module.cpp) with the same x64 CPython headers and `Py_NO_LINK_LIB`, as `_silverfish_snapshot_compare_v1.pyd`. Add its directory to `PYTHONPATH` and run `python -B -m unittest tests.test_native_snapshot_compare tests.test_session_input_scheduling`.

## Startup

The staged engine needs the exact shipping image, a stage manifest, and the bridge under the same workspace's `campaigns/<name>/run/game-bridge/<id>` or `clients/<name>/run/game-bridge/<id>`. `SILVERFISH_COOP_EMBEDDED_STARTUP` is that nonzero lowercase 32-character ID, `SILVERFISH_COOP_BRIDGE` is the full bridge directory, and `SILVERFISH_COOP_EMBEDDED_ENGINE` is `1`. The engine must have started with the same profile's `-userdir`. The guest role requires the loopback bind argument, and the host role chooses its private listener during campaign start.

The staged resident title opts in with `SILVERFISH_COOP_RESIDENT_TITLE=1`. A configured Host reads `resident-host.json` from its campaign bridge, with a schema 1 record containing a numeric `bind` and UDP `port`. The Host form can supply a different port for the next visit. A configured Join reads `resident-join.json` from its guest bridge. Its schema 1 record uses the existing Join selection fields `invite_sha256` and `character_id` to pin the private `startup-invite.json` and exact character. Both workers retain their game process and offer the action again after returning to the stock title and verifying release of the co-op save scope. Run `tests/live_resident_host_smoke.py` against the matched package to exercise both processes.

The worker uses only the pinned runtime's stdlib, native extension, dependency, and application paths. It calls `tools.silverfish.embedded_startup.run()` with zero arguments. On a normal return, it finalizes Python on the same worker thread. The staged loader log reports the startup PID and thread IDs, followed by `state=finished` or a bounded failure state. A native `state=starting` entry confirms package validation. The Python startup receipt confirms request acceptance. The existing session status confirms the game is ready.

## Isolated checks

Verify absent or mismatched startup IDs stay inactive, a wrong profile refuses before import, and changed package contents refuse before import. With the matching package and startup request, observe the same staged game PID in the native and Python receipts, separate engine and worker thread IDs, and advancing stock title frames while the worker starts. Exercise Host, Join, and Stop through the qualified engine lease. Stop should return the game to its isolated stock title. Record original saved-file hashes before and after the staged trial.
