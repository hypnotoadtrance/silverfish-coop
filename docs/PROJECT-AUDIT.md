# Co-op stabilization audit

Use **rc-64f07d4** for the current handoff. [Release index](RELEASES.md#latest-test-build) · [Source at build](https://github.com/hypnotoadtrance/silverfish-coop/commit/64f07d453887a9d7218b6a82b93be980891ca28e)

## Current verification

| Check | Result |
| --- | --- |
| Packaged worker | 245 focused checks passed on switch reports, combat, input scheduling, packaging and startup. |
| Installation | The ZIP passed clean-install preflight. Preflight also verified rejection of an obsolete activation descriptor and acceptance after moving it aside. |
| Native Windows startup | One isolated launch reached the co-op title with the same gameplay DLL, embedded DLL, and worker as the public ZIP. The launch used the private activation profile and preserved the copied singleplayer saves. |
| Native Direct IP pair | The guest saw the fresh host’s custom face, armor and held equipment. Both games agreed on the radio and circuit five seconds after the guest changed them and again after restoring them. |
| Enemy state | Both games reported the same live Dock worker and the host resolved its identity. This route has no stock guest attack driver. Guest kills, corpse transitions and Crossroads boars remain unverified. |
| Separate-PC Steam | The latest field evidence is from the earlier rc-faa3d8d build. The fresh-host, guest combat, and shared-world fixes need live verification on rc-64f07d4. The earlier three-player trade crash also remains open. |

### Dock regression

The host rejected valid eight-field power reports at a six-field input check. The game reported a busy bridge and the guest preview reverted. The host now uses the same field count at admission and dispatch.

Three isolated pairs and one startup check used seven game launches. The first pair exposed an invalid host probe. After correcting the probe, the second pair reproduced the rollback on rc-99aabfe. The third pair passed on rc-64f07d4. Each pair used a [private test build](VIDEO-REVIEW.md) with scripted input after target selection. The ZIP excludes those controls and recording code. Separate checks covered the public worker and matching DLLs.

ZIP SHA-256

8c506a9d3077b73cd0ec3c78b5acc8aeb0908d14f801ab40327284a505f2282b

## Completion criteria for this cycle

1. Verify one Windows candidate with grouped checks and record the exact build and test environment.
2. Fix reproduced blockers that prevent joining or recovery, crash a session, or risk campaign saves. Retest the affected paths before a replacement build.
3. Keep the download index current and hand off a short separate-PC route for the remaining checks. Track new reports against the exact build, map, and action.

[Current Steam retest](KNOWN-ISSUES.md#current-playtest-checks) · [Previous audit and rc-99aabfe evidence](https://github.com/hypnotoadtrance/silverfish-coop/blob/7bedb240c67cc5290985c29e19b7173c7444eea5/docs/PROJECT-AUDIT.md)
