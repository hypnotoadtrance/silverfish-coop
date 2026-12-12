# Co-op stabilization audit

This audit pins `rc-d44ad23` for the current handoff. Use one candidate for the next grouped Steam session. A reproduced release blocker can justify a replacement candidate. [Release index](RELEASES.md#latest-test-build) · [Pinned source](https://github.com/hypnotoadtrance/silverfish-coop/commit/d44ad2366f6eb96c3a15a3dfa40bc9694acdaa8e)

## Findings

| Area | Evidence and remaining work |
| --- | --- |
| Installation and runtime | The published ZIP contains the native game add-on and an embedded Python session worker. Its manifest matches the release source. The ZIP contains 197 Python application modules and zero Lua scripts. The tracked Lua trees include earlier staging paths and test fixtures. Retiring those paths or porting the remaining Python runtime is separate engineering work. Both clean and upgrade preflights passed. |
| Title, joining, and saves | Exact-release checks cover Host and Join forms, save routing and isolation, passwordless Public entry, protected lobbies, admissions that wait through a save, and guest character recovery. Previous isolated gameplay verified stock title return and private save scope. Separate Steam PCs still need to confirm the real overlay, character creation, and a guest restart. |
| Trading, combat, and stability | Earlier three-seat Direct IP checks covered a contested trader, handoff, host gear visibility, and returning to the same guest pawn. The two published packages contain the same gameplay DLL. The earlier live test used a private fixture build, and the current worker has newer ordering and recovery changes. The reported Steam animation-worker crash during trading remains open until the three-seat retest. |
| Shared world and content | Prior isolated runs cover stock loot, doors, lamps, ragdolls, quests, travel, and party recovery on representative maps. The packaged worker checks retained switch state, placed pickups, breakables, journal changes, and wipe results. Custom content that follows stock interfaces has partial coverage. Matching packs and arbitrary scripted behaviors still need their own evidence. |
| Performance | Isolated trials reached about 20 heartbeats per second and collected game-thread timings. The adaptive Steam receive experiment showed mixed latency with no clear CPU gain. Retain the current cadence until separate-PC samples show where time or traffic is spent. The 100 ms interaction target, receive spikes, and displayed-frame pacing remain field measurements. |
| Releases and workspace | The 21 public release entries have 21 corresponding remote tags. The local clone has 313 tags and 634 registered worktrees, of which 624 are detached. The checked-out commits of 606 detached worktrees are outside the current main history. Review those commits and working changes before cleanup. Reuse the active worktree and existing replicas for verification. |

[Detailed integration evidence](NATIVE-INTEGRATION.md#private-package-without-lua) · [Current known issues](KNOWN-ISSUES.md) · [Install and update](../bootstrap/README.md#current-steam-installation)

## Completion criteria for this cycle

1. Verify one pinned Windows candidate against a grouped installation, title, save, session, trade, combat, and shared-world check. Record the exact build, what ran, and where earlier rendered evidence was reused. Reuse a prior result when both the relevant inputs and implementation match.
2. Fix and retest regressions that this pass reproduces and that block joining or recovery, crash the session, damage saves, or break the representative gameplay route. Hold other backlog work for a later cycle. Build a single replacement candidate if gameplay changes.
3. Push the evidence, keep the release index current, and hand off one short Steam route for the remaining checks. A later report should identify the exact build, scene, and action before reopening the corresponding code. Steam-only and content-specific measurements remain listed as pending at handoff.

The release is a test candidate. The audit closes after the grouped verification and handoff. A stable release will need the remaining separate-PC evidence.

## Verification result

The exact `rc-d44ad23` ZIP passed 727 checks across 20 modules in one grouped pass. The tests loaded the worker from the ZIP and covered host and join forms, campaign persistence, admission and recovery, simulated Steam, real encrypted loopback, trading, combat, switches, breakables, pickups, journals, and party wipe. The ZIP also passed clean-install and upgrade preflight. Its SHA-256 is `7c6b5078ccd66114a6f381e4b919f5ca1affb2818aae7b00f2a6f2cd76a30274`.

The pass used zero game launches. It reused earlier rendered native evidence and kept its build and private-fixture limits explicit. The grouped pass reproduced no release blocker. The timing comparison tool separately passed four tests and a command-line check that selected a 75 ms displayed frame and the peer window containing the same moment. This command-line check used a controlled capture.

Use `rc-d44ad23` for the [grouped three-player Steam playtest](KNOWN-ISSUES.md#current-playtest-checks). Prioritize passwordless joining, trader contention, reconnecting the same character, and combat and shared-world agreement. Collect actual Steam traffic and frame timing if a hitch occurs. Keep any new defects tied to this build and their reproduction steps.
