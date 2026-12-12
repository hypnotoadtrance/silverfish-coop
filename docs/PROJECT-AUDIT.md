# Co-op stabilization audit

Use **rc-faa3d8d** for the current handoff. [Release index](RELEASES.md#latest-test-build) · [Source at build](https://github.com/hypnotoadtrance/silverfish-coop/commit/faa3d8db7efcacb66a7518781ad429b7cd720229)

## Current verification

| Check | Result |
| --- | --- |
| Packaged worker | 894 checks across 30 modules passed. Coverage included campaign persistence, concurrent guest enrollment, encrypted loopback, Steam session handling, trade ordering, combat reports, quests, and party recovery. |
| Installation | The ZIP passed clean-install preflight. Preflight also verified rejection of an obsolete activation descriptor and acceptance after moving it aside. |
| Native Windows startup | One isolated launch reached the Host and Join title with the same gameplay DLL, embedded DLL, and worker as the public ZIP. The launch used the private activation profile and preserved the copied singleplayer saves. |
| Separate-PC Steam | The three-player trading crash, passwordless entry and recovery, and real network and frame timing remain open for the next playtest. |

ZIP SHA-256

d4d33a678e52673d889a0359580a9ac1916302dc1ba632809fc125f87bb2da62

## Completion criteria for this cycle

1. Verify one Windows candidate with grouped checks and record the exact build and test environment.
2. Fix reproduced blockers that prevent joining or recovery, crash a session, or risk campaign saves. Retest the affected paths before a replacement build.
3. Keep the download index current and hand off a short separate-PC route for the remaining checks. Track new reports against the exact build, map, and action.

[Current Steam retest](KNOWN-ISSUES.md#current-playtest-checks) · [Previous audit and rc-d44ad23 evidence](https://github.com/hypnotoadtrance/silverfish-coop/blob/6f2091bf61cc318945614b921644e8c09516f336/docs/PROJECT-AUDIT.md)
