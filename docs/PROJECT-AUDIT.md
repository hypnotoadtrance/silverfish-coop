# Co-op stabilization audit

Use **rc-99aabfe** for the current handoff. [Release index](RELEASES.md#latest-test-build) · [Source at build](https://github.com/hypnotoadtrance/silverfish-coop/commit/99aabfe84eac10d221bb62d19a0479062358abb4)

## Current verification

| Check | Result |
| --- | --- |
| Packaged worker | 390 focused checks passed on avatar, combat, input scheduling, stock interactions, and inventory paths. |
| Installation | The ZIP passed clean-install preflight. Preflight also verified rejection of an obsolete activation descriptor and acceptance after moving it aside. |
| Native Windows startup | One isolated launch reached the co-op title with the same gameplay DLL, embedded DLL, and worker as the public ZIP. The launch used the private activation profile and preserved the copied singleplayer saves. |
| Separate-PC Steam | The latest field evidence is from the earlier rc-faa3d8d build. The fresh-host, guest combat, and shared-world fixes need live verification on rc-99aabfe. The earlier three-player trade crash also remains open. |

ZIP SHA-256

84d432006c380c93df18147bb7ccf4fc00570a8c4d0de0e75754a60da79da36a

## Completion criteria for this cycle

1. Verify one Windows candidate with grouped checks and record the exact build and test environment.
2. Fix reproduced blockers that prevent joining or recovery, crash a session, or risk campaign saves. Retest the affected paths before a replacement build.
3. Keep the download index current and hand off a short separate-PC route for the remaining checks. Track new reports against the exact build, map, and action.

[Current Steam retest](KNOWN-ISSUES.md#current-playtest-checks) · [Previous audit and rc-faa3d8d evidence](https://github.com/hypnotoadtrance/silverfish-coop/blob/99aabfe84eac10d221bb62d19a0479062358abb4/docs/PROJECT-AUDIT.md)
