# Co-op stabilization audit

Use **rc-5158598** for the current handoff. [Release index](RELEASES.md#latest-test-build) · [Source at build](https://github.com/hypnotoadtrance/silverfish-coop/commit/51585980647f54a0f1f9dbf830b2e1a1b1153810)

## Current verification

| Check | Result |
| --- | --- |
| Packaged worker | 156 focused tests passed against the packaged worker, covering campaigns, travel, session exit, clock, wallet and title flows. |
| Installation | Clean and upgrade preflight passed. An obsolete activation descriptor was rejected until moved aside. |
| Windows startup | The isolated title opened in 3.85 seconds with matching gameplay and embedded DLLs, worker and loader. Copied singleplayer saves were unchanged. |
| Direct IP | A fresh pair accepted, completed and redeemed the Crossroads jammer bounty, reached the in-debt ending and returned to title. A cold restart restored the guest and wallet. Both reached the ending even with the guest in the Boatman’s greeting. [Test scope and limitations](MULTIPLAYER-REGRESSION.md) |
| Separate PCs | The rc-15f71b7 field session confirmed appearance and the office latch. Retest the remaining [known issues](KNOWN-ISSUES.md#current-playtest-checks) on the current build. The earlier three-player trade crash has no confirmed reproduction. |

### Crossroads regression

The server created a remote pawn before binding the guest's save. Both records contained three High Jump stacks, but the host simulated a jump velocity of 600 and the guest predicted 975. Recomputing the stock jump after binding gave 975 on both sides. [Run the private scenario](VIDEO-REVIEW.md#crossroads)

### Earlier Dock regression

The host rejected valid eight-field power reports at a six-field input check. The game reported a busy bridge and the guest preview reverted. The host now uses the same field count at admission and dispatch.

The earlier power fix remains in this build. The Dock encounter runs with the guest's normal camera during input. The game may stop in the middle of writing a screenshot. The encoder now records and omits that incomplete final frame, then checks the remaining footage against the last test marker.

ZIP SHA-256

307d131e02208ec824a30c236483cb120f0755f95100fa962836488e482268e7

## Completion criteria for this cycle

1. Verify one Windows candidate with grouped checks and record the exact build and test environment.
2. Fix reproduced blockers that prevent joining or recovery, crash a session, or risk campaign saves. Retest the affected paths before a replacement build.
3. Keep the download index current and hand off a short separate-PC route for the remaining checks. Track new reports against the exact build, map, and action.

[Current Steam retest](KNOWN-ISSUES.md#current-playtest-checks) · [Previous audit and rc-99aabfe evidence](https://github.com/hypnotoadtrance/silverfish-coop/blob/7bedb240c67cc5290985c29e19b7173c7444eea5/docs/PROJECT-AUDIT.md)
