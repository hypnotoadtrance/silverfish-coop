# Co-op stabilization audit

Use **rc-a844d04** for the current handoff. [Release index](RELEASES.md#latest-test-build) · [Source at build](https://github.com/hypnotoadtrance/silverfish-coop/commit/a844d04a8f29ae63e985cda6b84708cb6e98707f)

## Current verification

| Check | Result |
| --- | --- |
| Packaged worker | 2,432 checks passed from the ZIP. The other 94 passed from the development checkout. [Coverage by system](MULTIPLAYER-REGRESSION.md) |
| Installation | The ZIP passed clean-install preflight. Preflight also verified rejection of an obsolete activation descriptor and acceptance after moving it aside. |
| Native Windows startup | One isolated launch reached the co-op title with the same gameplay DLL, embedded DLL, and worker as the public ZIP. The launch used the private activation profile and preserved the copied singleplayer saves. |
| Native Direct IP pair | The guest saw the fresh host’s custom face, armor and held equipment. Both games agreed on the radio and circuit five seconds after the guest changed them and again after restoring them. |
| Enemy state | Two paired tests confirmed guest damage and death on the Dock worker, with matching inventory changes. Wildlife remains unverified. |
| Separate-PC Steam | The latest field evidence is from the earlier rc-faa3d8d build. Fresh-host appearance, guest combat and world changes still need a Steam retest on rc-a844d04. The earlier three-player trade crash also remains open. |

### Dock regression

The host rejected valid eight-field power reports at a six-field input check. The game reported a busy bridge and the guest preview reverted. The host now uses the same field count at admission and dispatch.

The earlier power fix remains in this build. The new encounter runs with the guest's normal camera during input. The game may stop in the middle of writing a screenshot. The encoder now records and omits that incomplete final frame, then checks the remaining footage against the last test marker.

ZIP SHA-256

4b9abb308634a0ca0883d6e8972a9a470682fec1fc28001b4142b7fd4ebe8d1e

## Completion criteria for this cycle

1. Verify one Windows candidate with grouped checks and record the exact build and test environment.
2. Fix reproduced blockers that prevent joining or recovery, crash a session, or risk campaign saves. Retest the affected paths before a replacement build.
3. Keep the download index current and hand off a short separate-PC route for the remaining checks. Track new reports against the exact build, map, and action.

[Current Steam retest](KNOWN-ISSUES.md#current-playtest-checks) · [Previous audit and rc-99aabfe evidence](https://github.com/hypnotoadtrance/silverfish-coop/blob/7bedb240c67cc5290985c29e19b7173c7444eea5/docs/PROJECT-AUDIT.md)
