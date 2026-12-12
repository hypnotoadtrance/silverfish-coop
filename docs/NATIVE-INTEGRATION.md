# Native integration verification

The Windows player package uses the C++ gameplay add-on and an embedded Python session worker. This page records what the candidate actually ran and where earlier gameplay evidence applies. [Latest test build](RELEASES.md#latest-test-build) · [Known issues](KNOWN-ISSUES.md)

## Private package without Lua

The `rc-faa3d8d` release ZIP contains the stamped gameplay and embedded-runtime DLLs and a worker manifest for the same source commit. Its installation checks accepted the clean layout, rejected an old activation descriptor, and accepted the updated layout after that descriptor was moved.

| Check | Result |
| --- | --- |
| Exact release worker | 894 focused tests passed from the ZIP. Coverage included campaign persistence, joining and reconnect, real encrypted loopback, simulated Steam, trading, combat, and shared world state. |
| Native title startup | One isolated Windows launch reached Host and Join with the same gameplay DLL, embedded DLL, and worker as the release ZIP. It used the private activation profile. The process shut down and the isolated save baseline matched. |
| Checkpoint and enrollment regressions | Refusing an oversized checkpoint preserved both existing generations. Two guests could create characters while another admitted guest continued sending heartbeats. |
| Transaction regressions | Report retries kept dependency order while independent work could proceed. Closing barter before its first send cancelled the transaction. Receipt recovery still covered exchanges already sent. |

The running-game check reached the title. Separate-PC Steam joins and the trading-crash scenario remain open. [Candidate source](https://github.com/hypnotoadtrance/silverfish-coop/commit/faa3d8db7efcacb66a7518781ad429b7cd720229) · [Packaged worker verifier](../tests/verify_packaged_worker.py) · [Next Steam retest](KNOWN-ISSUES.md#current-playtest-checks)

## Transport verification

Earlier isolated runs and replay fixtures qualify Direct IP, QUIC snapshot and receipt recovery, and simulated lobby transitions. They also provide same-PC timing samples. Compare those with a separate-PC Steam capture before drawing conclusions about relay latency or rendered frame pacing. [Transport design](DESIGN.md#responsiveness) · [Timing capture](PLAYING-COOP.md#network-timing)

## Replication and travel pacing

Earlier grouped gameplay runs exercised stock loot and inventory, doors and lamps, combat and ragdolls, campaign travel, and party wipe recovery. Coverage is specific to the recorded build and test path. The current worker can process compatible reflected ammunition on the same resident reload and unload paths. Novel scripted projectile effects still need in-game checks. [Compatibility design](DESIGN.md#compatibility-with-game-updates-and-other-mods)

## Pending live verification

Use the grouped playtest for the real Steam overlay, concurrent character creation, trader contention, reconnect, and Save and Quit. Add a content-mod scenario when investigating a specific mounted item, map, or quest. [Current playtest checklist](KNOWN-ISSUES.md#current-playtest-checks)

The complete build-by-build evidence, including earlier failure reports and timing tables, remains available at the pre-cleanup source revision. [Full test archive](https://raw.githubusercontent.com/hypnotoadtrance/silverfish-coop/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/NATIVE-INTEGRATION.md)
