# Native integration verification

The Windows player package uses the C++ gameplay add-on and an embedded Python session worker. This page records what the candidate actually ran and where earlier gameplay evidence applies. [Latest test build](RELEASES.md#latest-test-build) · [Known issues](KNOWN-ISSUES.md)

## Native package without Lua

See the [current audit](PROJECT-AUDIT.md) and [multiplayer regression record](MULTIPLAYER-REGRESSION.md) for release, worker and two-player results. Private test controls and recordings stay outside the Windows download.

## Transport verification

Earlier isolated runs and replay fixtures qualify Direct IP, QUIC snapshot and receipt recovery, and simulated lobby transitions. They also provide same-PC timing samples. Compare those with a separate-PC Steam capture before drawing conclusions about relay latency or rendered frame pacing. [Transport design](DESIGN.md#responsiveness) · [Timing capture](PLAYING-COOP.md#network-timing)

## Replication and travel pacing

Earlier grouped gameplay runs exercised stock loot and inventory, doors and lamps, combat and ragdolls, campaign travel, and party wipe recovery. Coverage is specific to the recorded build and test path. The worker processes compatible reflected ammunition on the same resident reload and unload paths. Novel scripted projectile effects still need in-game checks. [Compatibility design](DESIGN.md#compatibility-with-game-updates-and-other-mods)

## Pending live verification

Start a fresh Steam campaign and verify first-join appearance and movement. Group TV power, melee and Friendly Fire, then the Crossroads latch, props, boar, and jammer in the same session. The earlier trading crash still needs a three-player check. [Current playtest checklist](KNOWN-ISSUES.md#current-playtest-checks)

The build-by-build archive includes earlier failure reports and timing tables. [Full test archive](https://raw.githubusercontent.com/hypnotoadtrance/silverfish-coop/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/NATIVE-INTEGRATION.md)
