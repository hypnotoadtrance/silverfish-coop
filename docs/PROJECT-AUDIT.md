# Co-op stabilization audit

This audit records **rc-5158598**. See [recent regression results](MULTIPLAYER-REGRESSION.md) and the [release index](RELEASES.md#latest-test-build) · [Source at build](https://github.com/hypnotoadtrance/silverfish-coop/commit/51585980647f54a0f1f9dbf830b2e1a1b1153810)

## Verification at the time of the audit

| Check | Result |
| --- | --- |
| Packaged worker | 49 checks passed directly against the ZIP. All 2,532 tests also passed in both the checkout and the extracted worker with [offline test dependencies](MULTIPLAYER-REGRESSION.md#how-to-repeat-the-automated-checks). |
| Installation | Clean and upgrade preflight passed. An obsolete activation descriptor was rejected until moved aside. |
| Windows startup | The isolated title opened in 3.54 seconds with matching gameplay and embedded DLLs, worker and loader. Copied singleplayer saves were unchanged. |
| Direct IP | A fresh pair accepted, completed and redeemed the Crossroads jammer bounty, reached the in-debt ending and returned to title. The same guest recovered after an abrupt exit. Both confirmation orders passed the wipe check. A separate checkpoint covered a debt-free ending. [Test scope and limitations](MULTIPLAYER-REGRESSION.md) |
| Separate PCs | The rc-15f71b7 field session confirmed appearance and the office latch. Retest the remaining [known issues](KNOWN-ISSUES.md#current-playtest-checks) on the current build. The earlier three-player trade crash has no confirmed reproduction. |

### Crossroads regression

The server created a remote pawn before binding the guest's save. Both records contained three High Jump stacks, but the host simulated a jump velocity of 600 and the guest predicted 975. Recomputing the stock jump after binding gave 975 on both sides. [Run the private scenario](VIDEO-REVIEW.md#crossroads)

### Earlier Dock regression

The host rejected valid eight-field power reports at a six-field input check. The game reported a busy bridge and the guest preview reverted. The host now uses the same field count at admission and dispatch.

The earlier power fix remains in this build. The Dock encounter runs with the guest's normal camera during input. The game may stop in the middle of writing a screenshot. The encoder now records and omits that incomplete final frame, then checks the remaining footage against the last test marker.

ZIP SHA-256

e892f5e4e2bbf6729237f5353028b7f5f7217631d869f32384260c4e11fc547d

## Completion criteria for this cycle

1. Verify one Windows candidate with grouped checks and record the exact build and test environment.
2. Fix reproduced blockers that prevent joining or recovery, crash a session, or risk campaign saves. Retest the affected paths before a replacement build.
3. Keep the download index current and hand off a short separate-PC route for the remaining checks. Track new reports against the exact build, map, and action.

[Current Steam retest](KNOWN-ISSUES.md#current-playtest-checks) · [Previous audit and rc-99aabfe evidence](https://github.com/hypnotoadtrance/silverfish-coop/blob/7bedb240c67cc5290985c29e19b7173c7444eea5/docs/PROJECT-AUDIT.md)
