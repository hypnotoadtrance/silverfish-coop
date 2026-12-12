# Native integration verification

The Windows player package uses the C++ gameplay add-on and an embedded Python session worker. This page records what the candidate actually ran and where earlier gameplay evidence applies. [Latest test build](RELEASES.md#latest-test-build) · [Known issues](KNOWN-ISSUES.md)

## Private package without Lua

The rc-99aabfe release ZIP contains stamped gameplay and embedded-runtime DLLs and a worker manifest for the same source commit. Its installation checks accepted the clean layout, rejected an obsolete activation descriptor, and accepted the updated layout after that descriptor was moved.

| Check | Result |
| --- | --- |
| Packaged worker | 390 focused tests passed from the ZIP. Coverage included avatar presentation, guest combat, linked door and switch actions, props, and personal inventory. |
| Native title startup | One isolated Windows launch reached the co-op title with the same gameplay DLL, embedded DLL, and worker as the release ZIP. It used the private activation profile. The process shut down and the isolated save baseline matched. |
| Separate-PC Steam | The rc-99aabfe gameplay changes still need live verification. A two-player Steam Public session on rc-faa3d8d reached character creation and joined successfully. Its gameplay reports inform the current route. |

[Candidate source](https://github.com/hypnotoadtrance/silverfish-coop/commit/99aabfe84eac10d221bb62d19a0479062358abb4) · [Packaged worker verifier](../tests/verify_packaged_worker.py) · [Previous candidate verification](https://github.com/hypnotoadtrance/silverfish-coop/blob/99aabfe84eac10d221bb62d19a0479062358abb4/docs/NATIVE-INTEGRATION.md)

## Transport verification

Earlier isolated runs and replay fixtures qualify Direct IP, QUIC snapshot and receipt recovery, and simulated lobby transitions. They also provide same-PC timing samples. Compare those with a separate-PC Steam capture before drawing conclusions about relay latency or rendered frame pacing. [Transport design](DESIGN.md#responsiveness) · [Timing capture](PLAYING-COOP.md#network-timing)

## Replication and travel pacing

Earlier grouped gameplay runs exercised stock loot and inventory, doors and lamps, combat and ragdolls, campaign travel, and party wipe recovery. Coverage is specific to the recorded build and test path. The worker processes compatible reflected ammunition on the same resident reload and unload paths. Novel scripted projectile effects still need in-game checks. [Compatibility design](DESIGN.md#compatibility-with-game-updates-and-other-mods)

## Pending live verification

Start a fresh Steam campaign and verify first-join appearance and movement. Group TV power, melee and Friendly Fire, then the Crossroads latch, props, boar, and jammer in the same session. The earlier trading crash still needs a three-player check. [Current playtest checklist](KNOWN-ISSUES.md#current-playtest-checks)

The build-by-build archive includes earlier failure reports and timing tables. [Full test archive](https://raw.githubusercontent.com/hypnotoadtrance/silverfish-coop/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/NATIVE-INTEGRATION.md)
