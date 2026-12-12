# Embedded co-op runtime add-on

`SilverfishCoopEmbeddedRuntime` starts the packaged Python session worker on a background thread inside Project Silverfish. The native game thread qualifies startup. The worker acquires the host or guest engine lease before issuing gameplay commands. [Release build guide](../../docs/RELEASING.md)

## Build and layout

Build this CMake target with the pinned x64 UE4SS toolchain. Supply the UE4SS checkout as `SILVERFISH_UE4SS_SOURCE_DIR`, the exact CPython 3.14 runtime's headers as `SILVERFISH_CPYTHON_INCLUDE_DIR`, and the lowercase SHA-256 of its package's `runtime-manifest.json` as `SILVERFISH_RUNTIME_MANIFEST_SHA256`. An unpinned build remains inactive. The DLL resolves the necessary Python exports when it loads the verified interpreter at runtime.

```text
SilverFish/Binaries/Win64/ue4ss/Mods/
  SilverfishCoopEmbeddedRuntime/
    dlls/main.dll
    runtime-<manifest hash prefix>/
      runtime-manifest.json
      python314.dll
      python314.zip
      python314._pth
      site-packages/...
      app/tools/silverfish/embedded_startup.py
```

From the repository root, cache the locked Windows x64 packages and build the runtime from the same committed revision as the native add-ons. The build uses the local cache and prints the SHA-256 needed by the CMake target.

```powershell
python -m bootstrap.embedded_runtime_build fetch --cache $dependencyCache
python -m bootstrap.embedded_runtime_build build --cache $dependencyCache --source $releaseCheckout --revision $commit --output $runtimePayload
```

Use the versioned runtime directory for the foreground ZIP. Private native-only replicas use the `runtime/` directory with an explicit activation descriptor. The older staged installer remains available for legacy labs. [Current private activation](../../bootstrap/README.md#private-native-only-replicas) · [Earlier staged installer](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/native/embedded_runtime/README.md#build-and-layout)

The native module checks the manifest pin, platform and interpreter fields, and each payload file before importing Python. Extra files, missing files, reparse points, an unexpected `._pth`, or altered contents cause startup to refuse.

## Game datagram framing and reassembly

The embedded DLL registers its C++ game datagram codec as a CPython built-in before worker startup. The standalone Python tools use the matching Python implementation when that module is unavailable. Both use the same game fragment format and leave compressed payload decoding in the existing worker. [CPython built-in registration](https://docs.python.org/3.14/c-api/import.html#c.PyImport_AppendInittab)

For an offline parity check, build the [test shim](../../tests/fixtures/native_game_datagram_module.cpp) with the same x64 CPython headers and `Py_NO_LINK_LIB`, as `_silverfish_game_datagram_v1.pyd`. Put its directory on `PYTHONPATH` and run `python -B -m unittest tests.test_native_game_datagram tests.test_link`. The shim is for tests. The embedded DLL supplies the built-in in the player ZIP.

## Gameplay snapshot comparison

The worker compares ordinary typed snapshot values, builds changed rows and removal lists, and validates incoming patch keys in C++. Dictionary key order does not affect typed comparison. The native comparator compares matching keys in order, then looks up the remaining exact string keys if their order differs. It builds and applies sparse patches for sorted ASCII actor rosters in a single merge pass. The worker also copies gameplay views so optimistic local edits cannot modify the last confirmed network state. Python handles the snapshot envelope, Unicode actor roster comparison, custom objects, and copies beyond the native nesting limit.

Build the [snapshot test shim](../../tests/fixtures/native_snapshot_compare_module.cpp) with the same x64 CPython headers and `Py_NO_LINK_LIB`, as `_silverfish_snapshot_compare_v1.pyd`. Add its directory to `PYTHONPATH` and run `python -B -m unittest tests.test_native_snapshot_compare tests.test_session_input_scheduling`.

## Startup

The foreground package starts from the stock title and checks the installed game and its runtime. The settings below describe scoped staged diagnostics. [Foreground and private activation](../../bootstrap/README.md#maintainer-setup-for-test-layouts)

The staged engine needs the exact shipping image, a stage manifest, and the bridge under the same workspace's `campaigns/<name>/run/game-bridge/<id>` or `clients/<name>/run/game-bridge/<id>`. `SILVERFISH_COOP_EMBEDDED_STARTUP` is that nonzero lowercase 32-character ID, `SILVERFISH_COOP_BRIDGE` is the full bridge directory, and `SILVERFISH_COOP_EMBEDDED_ENGINE` is `1`. The engine must have started with the same profile's `-userdir`. The guest role requires the loopback bind argument, and the host role chooses its private listener during campaign start.

The staged resident title opts in with `SILVERFISH_COOP_RESIDENT_TITLE=1`. A configured Host reads `resident-host.json` from its campaign bridge, with a schema 1 record containing a numeric `bind` and UDP `port`. The Host form can supply a different port for the next visit. A configured Join reads `resident-join.json` from its guest bridge. Its schema 1 record uses the existing Join selection fields `invite_sha256` and `character_id` to pin the private `startup-invite.json` and exact character. Both workers retain their game process and offer the action again after returning to the stock title and verifying release of the co-op save scope. Run `tests/live_resident_host_smoke.py` against the matched package to exercise both processes.

The worker uses only the pinned runtime's stdlib, native extension, dependency, and application paths. It calls `tools.silverfish.embedded_startup.run()` with zero arguments. On a normal return, it finalizes Python on the same worker thread. The staged loader log reports the startup PID and thread IDs, followed by `state=finished` or a bounded failure state. A native `state=starting` entry confirms package validation. The Python startup receipt confirms request acceptance. The existing session status confirms the game is ready.

## Isolated checks

Verify absent or mismatched startup IDs stay inactive, a wrong profile refuses before import, and changed package contents refuse before import. With the matching package and startup request, observe the same staged game PID in the native and Python receipts, separate engine and worker thread IDs, and advancing stock title frames while the worker starts. Exercise Host, Join, and Stop through the qualified engine lease. Stop should return the game to its isolated stock title. Record original saved-file hashes before and after the staged trial.
