# Co-op stabilization audit

Use **rc-15f71b7** for the current handoff. [Release index](RELEASES.md#latest-test-build) · [Source at build](https://github.com/hypnotoadtrance/silverfish-coop/commit/15f71b749cd9c680075abac0be097cbd7b0f7984)

## Current verification

| Check | Result |
| --- | --- |
| Packaged worker | 295 targeted tests passed from the ZIP, including combat, host saves, party state, switches and jammer contracts. [Previous full pass and current scope](MULTIPLAYER-REGRESSION.md) |
| Installation | The ZIP passed clean-install preflight. Preflight also verified rejection of an obsolete activation descriptor and acceptance after moving it aside. |
| Native Windows startup | One isolated launch reached the co-op title with the same gameplay DLL, embedded DLL, and worker as the public ZIP. The launch used the private activation profile and preserved the copied singleplayer saves. |
| Native Direct IP pair | The guest saw the fresh host’s custom face, armor and held equipment. The guest unlocked, opened and closed the warehouse office door. The TV power and selected clip agreed after the guest switched it on. Both seats observed the jammer disappear after guest input. |
| Enemy state | A Crossroads freelancer went from 230 to 209 health and targeted the host on both seats. Both seats saw the same boar die. Two earlier Dock runs matched guest damage, death and inventory changes. |
| Separate-PC Steam | The latest field evidence is from the earlier rc-faa3d8d build. Fresh-host appearance, guest combat and world changes still need a Steam retest on rc-15f71b7. The earlier three-player trade crash also remains open. |

### Crossroads regression

The server created a remote pawn before binding the guest's save. Both records contained three High Jump stacks, but the host simulated a jump velocity of 600 and the guest predicted 975. Recomputing the stock jump after binding gave 975 on both sides. [Run the private scenario](VIDEO-REVIEW.md#crossroads)

### Earlier Dock regression

The host rejected valid eight-field power reports at a six-field input check. The game reported a busy bridge and the guest preview reverted. The host now uses the same field count at admission and dispatch.

The earlier power fix remains in this build. The Dock encounter runs with the guest's normal camera during input. The game may stop in the middle of writing a screenshot. The encoder now records and omits that incomplete final frame, then checks the remaining footage against the last test marker.

ZIP SHA-256

91d8b1d988887887b3647271b623b05dbb9115e4e063f4bb4f611fb6b0c4c1cc

## Completion criteria for this cycle

1. Verify one Windows candidate with grouped checks and record the exact build and test environment.
2. Fix reproduced blockers that prevent joining or recovery, crash a session, or risk campaign saves. Retest the affected paths before a replacement build.
3. Keep the download index current and hand off a short separate-PC route for the remaining checks. Track new reports against the exact build, map, and action.

[Current Steam retest](KNOWN-ISSUES.md#current-playtest-checks) · [Previous audit and rc-99aabfe evidence](https://github.com/hypnotoadtrance/silverfish-coop/blob/7bedb240c67cc5290985c29e19b7173c7444eea5/docs/PROJECT-AUDIT.md)
