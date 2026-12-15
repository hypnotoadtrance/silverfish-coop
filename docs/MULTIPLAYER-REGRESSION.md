# Multiplayer regression record

## December 15, 2026 · Boatman dialogue and rejoin

**rc-5158598** on Windows. [Repeat the one-host, one-guest route](VIDEO-REVIEW.md#campaign-route). Both processes ran on the same PC over Direct IP.

| Check | What both players saw |
| --- | --- |
| Fresh campaign | Both completed character creation. The pair crossed River Dock → Observatory → Crossroads → Observatory → River Dock. Revisions advanced from 3 to 5, 7, 9 and 11. |
| Jammer | The guest took the contract, destroyed the target and redeemed it. Both journals advanced together. The shared wallet increased by $200 once. |
| Departure | The host dropped three items and the guest dropped one through the inventory menu. The host spoke to the Boatman, selected the exit option, advanced the warning and confirmed. Both saw $200 cash, $3,448,575 debt, a final balance of −$3,448,375 and the in-debt ending. Both returned to the multiplayer menu. |
| Cold restart | A copy of the earlier Dock checkpoint restored the same guest and $200. The host chose departure while the guest was in the Boatman’s greeting. The guest previously stayed in that conversation. Both players now reach the results and return to the multiplayer menu. |
| Remaining gear | The Boatman checks the host’s inventory. On restart the guest retained an item worth $8. The stock results credited it only to the guest. The shared cash and debt matched. |
| Arrival time | The guest’s English arrival banner previously showed 1:01 on each map. It now advances with the shared clock. At Crossroads the host’s arrival read 5:59 and the guest’s later sample read 6:01. |

The earlier refusal check showed the Boatman declining a host carrying gear. The new route uses the inventory and dialogue widgets instead of clearing inventory arrays or sending the final dialogue signal. The driver positions both players near encounters and exits, supplies encounter equipment and targets the jammer. The host crosses each boundary with movement input. The game chooses the destination and settles the quest and ending. Video confirms the menus. This covers one assisted in-debt route. Long walks between landmarks, free aiming, debt-free escape, audio and separate PCs remain unverified.

This follow-up used eight isolated pairs, including six development runs, plus one startup check of the packaged binaries. The final two pairs returned to title and all isolated game processes stopped. The copied singleplayer saves were unchanged.

## December 15, 2026 · Campaign and escape

**rc-934cacf** on Windows. [Repeat the private route](VIDEO-REVIEW.md#campaign-route). One host and one guest ran on the same PC over Direct IP.

| Check | Observed result |
| --- | --- |
| Fresh start | Both stock creators completed. The guest saw the host’s customized avatar and held equipment. |
| Travel | River Dock → Observatory → Crossroads → Observatory → River Dock. Both players arrived together. Checkpoint revisions advanced from 3 through 5, 7, 9 and 11. |
| Bounty | The guest selected the Crossroads jammer at the Observatory board. Both journals read 1/2, then 2/2 after the guest destroyed the jammer. Guest turn-in paid $200 once to the shared wallet. |
| Ending | Starter equipment prevented escape. With both disposable inventories emptied, both screens showed $200 cash and $3,448,575 debt, then the in-debt outcome. Both returned to the co-op menu. |
| Cold restart | The host loaded revision 12. The guest selected the same character. Both retained the redeemed bounty and $200. |

The first run that reached the ending left the guest in the world. After mirroring the results page, Continue could reconnect the guest while the host remained on the ending screen. The stock ending now requests an orderly co-op exit. A simultaneous guest leave could also wait on a stopped host queue. A focused test reproduced that wait and verified pending requests resolve only after a successful checkpoint.

The final two pairs used four game launches. Six earlier pairs used twelve launches to reproduce failures and verify intermediate changes. One additional isolated startup checked the release DLLs and packaged worker. The copied singleplayer save baselines were unchanged.

The paired runs used private instrumentation and muted video. They staged positions, supplied equipment, invoked the final Boatman dialogue signal and cleared test inventories in memory. This covers the shared progression gates on one route. Natural traversal, dialogue choices, sale or disposal of gear, debt-free escape, audio and separate-PC timing still need playtesting.

## December 13, 2026 · Recovery and guest actions

**[rc-4e53053](https://github.com/hypnotoadtrance/silverfish-coop/commit/4e530539dbe844aa579af8ff68cb7535b04b3ebe)** on Windows. The packaged worker passed 326 focused tests. Clean and upgrade preflight passed. An isolated startup used the same two DLLs and worker as the public ZIP. Separate Direct IP pairs used the [private harness](VIDEO-REVIEW.md#crossroads), staged encounters and disposable saves.

| Check | Observations across the paired runs |
| --- | --- |
| Lost to the Zone | A fresh save pointing to the tutorial dock without a bed stopped recovery before the chooser. After the fix both choosers opened. Host Continue waited for the guest. Both players resumed in the Observatory from there and from Crossroads. A title frame was briefly visible during guest travel. The original field stall happened later, after selection. |
| Friendly Fire | The guest’s knife took the host from 250 to 196 health. After some regeneration the ranged hit took the host from 199 to 140. The impact log identified the host pawn. An earlier shot intercepted by a boar and another intercepted by a floor were excluded. |
| Shared objects | Guest input destroyed the Crossroads jammer on both sides. Both games also removed the office acid bottle after the guest’s melee hit. A shorter swing from farther away missed the shelf bottle. |
| Moving enemies | The host started one round behind the guest. In separate runs, both instances observed the same HandyMan lose health and die and the same worker robot go from 120 health to dead after guest input. Both still reported the robot dead at the same location two seconds later. The two negative health values differed. |

Nine private pairs and one isolated package startup used 19 launches in this batch. Earlier runs uncovered the missing rest route, blocked test positions, an unloaded squad and a wipe during combat. The final Crossroads pair completed all checks in one visit. The guest selected two items and the host selected four. Both seats resumed and the campaign checkpoint included the guest. The private test populates preview slots and invokes the stock Continue delegate.

Audio, the midair canister blast, the exact lockpick scroll sequence, full faction reactions and manual selection on separate PCs need human confirmation.

## December 13, 2026 · Observatory

Private build `be3841f` extended health and combat target updates to replicated NPCs placed by the map. The final fresh Direct IP pair saw the same Wanderer go from 200 to 176 health and target the host in both game instances. The test called the game's damage handler directly. Reactions to a thrown prop and hostility across the whole faction still need a live check.

The guest's staged pipe swing reduced host health from 250 to about 226. Paired video showed the host damage flash at 48.5 seconds. This check supplies matching equipment and simulated input. Guest-selected gear, regular input, and the field reports of guest-only hits and kills remain open. The test did not trigger a party wipe.

Three pairs ran, for six game launches. The first two stopped at test harness errors involving map actor names and a script import. The third completed the route after both corrections. [Observed issues](KNOWN-ISSUES.md#current-playtest-checks)

## December 12, 2026 · Crossroads

**[rc-15f71b7](https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/v20261213.52601.0-rc.g15f71b7)** on Windows. We expanded the private [paired Direct IP route](VIDEO-REVIEW.md#crossroads) to start a disposable campaign directly on Crossroads. We used the same two processes for all checks in each run. The test supplies inputs and positions, can ask unused stock spawners for missing actors and checks both sides against live game state. The public ZIP omits the Crossroads test controls and recordings.

| Check | Observed result |
| --- | --- |
| Appearance and jump | The guest saw the fresh host’s custom face, eyes, armor and held equipment. Three High Jump stacks originally gave 600 on the host and 975 on the guest. After rebinding movement, both reported 975 and reached approximately 3.2 m. |
| Office and TV | The guest unlatched, opened and closed the upstairs office door. Both peers agreed after each 4.5 second wait. TV power and selected clip agreed after the guest switched it on. Both saw it switch off. |
| Friendly Fire and glass | The guest’s swing reduced host health from 250 to approximately 226 and left guest health unchanged. Paired footage showed the acid splash and both seats removed the bottle. A swing can miss on both seats. |
| NPC hostility | We triggered the stock damage handler on a neutral freelancer. The guest previously saw full health and no target. Both now observed reduced health within one point and host player ID as the combat target. The host continued to run the AI. |
| Boar | One nonfatal hit had left about 270 health on the host versus 230 on the guest. With live damage reports enabled, both recorded 350, 230.45 and 150.75 before agreeing on death and corpse position. The test checks the death flag, since the final health number can be zero or negative. |
| Signal Jammer | Both peers identified the same jammer and position and saw the actor disappear after guest input. This check does not exercise journal credit. |

295 targeted packaged tests passed. Clean install, obsolete descriptor rejection and isolated startup passed. Both seats shut down and restored the original replica files and singleplayer saves. Development and verification used 14 paired sessions plus two isolated startup checks, for 30 game launches. The final candidate used three of those pairs and one startup. The last pair passed the full route, including a one-hit boar death. The multi-hit sample came from another run of the same build. Earlier attempts exposed the regressions above, busy input, missing targets and interference from other NPCs.

Some camera views were obstructed after scripted repositioning. The readings establish actor state even when the target is off camera. Use the [Steam route](KNOWN-ISSUES.md#current-playtest-checks) to check actual aim, audio, hit feedback, attack animations, travel and separate-PC timing.

## December 12, 2026 · Earlier Dock pass

**[rc-a844d04](https://github.com/hypnotoadtrance/silverfish-coop/commit/a844d04a8f29ae63e985cda6b84708cb6e98707f)** on Windows. Both game instances use isolated user folders and disposable profiles. Tests use Direct IP on loopback. The Steam tests exercise an adapter and simulated sessions without a second Steam account.

All 2,526 checks across 175 modules passed. The packaged worker ran 2,432 checks with the offline snapshot extension. The other 94 ran in the checkout because they use developer scripts, process and installation fixtures, or separate Steam and datagram test libraries. Counts group whole modules by their primary subject. They measure automated coverage. The last column records separate observations from running two game instances.

| Area | Modules | Checks | Paired observations and remaining risks |
| --- | ---: | ---: | --- |
| Admission and title | 11 | 212 | Fresh host creation and guest join worked. Public discovery, invitations and reconnect after a Steam client crash need two accounts. |
| Saves and travel | 11 | 200 | Validated the primary checkpoint, resume selection, guest identity and appearance, scoped save checksum and unchanged singleplayer saves. Exercise cross-map travel, interrupted rejoin and restored guest slots on a retained campaign. |
| Items and economy | 34 | 598 | Includes loot, stack and gear changes, trading, consumables and shared cash. The stock Milk Bites profile restores food and has zero healing. |
| Install and maintenance | 15 | 205 | Checked clean install, obsolete descriptor rejection, isolated startup and restoration of both replicas. |
| Transport | 11 | 327 | Connected two native seats. Datagram, snapshot and simulated Steam message libraries loaded. Loopback cannot establish internet latency. |
| Combat and hazards | 13 | 219 | Both runs matched guest damage, death after two hits, and the remaining inventory count on both seats. Check Crossroads wildlife and faction hostility separately. |
| Party and player | 23 | 232 | Guest component checks matched host face, eyes, clothing and held rig. Keep high jump, party wipe and voice on the multiplayer checklist. |
| Missions and dialogue | 42 | 345 | Includes contract discovery, placement, journal, reputation and rewards. Crossroads jammer destruction needs a separate observation. |
| World and time | 15 | 188 | Guest changed and restored the Dock radio and circuit. Both seats agreed. Check the office latch, TV playback and physics separately. |

### What the recordings establish

Two combat runs and a separate appearance run used this candidate's gameplay code with [recording and encounter controls](VIDEO-REVIEW.md) added just for the test. The modes, multiplayer, host and new campaign screens showed amber buttons on a dark panel. The controls retained their labels at 640 × 480. The connection status and character picker led into stock character creation. The party strip stayed clear of tutorial prompts and the area banner. In the separate appearance run the guest saw the host's red crest, glowing eyes, armor and held gear at 39–43 seconds. The second combat recording showed the host's view of the worker at 60.4 seconds and both views of the warehouse at 64 seconds. The staged camera could not establish precise corpse or dropped prop alignment.

In each combat run, the worker started at 120 health. Host and guest agreed on 34.95 after the first input and death after the second. A second read confirmed death after two seconds. Both inventory counts went from eight to six. The input fixture supplies the item and stages the contact. It cannot establish free aim or real network latency.

### How to repeat the automated checks

Use the development checkout for the full suite. Run the [isolated pair](VIDEO-REVIEW.md) separately. For a ZIP run, pass the release SHA-256, full commit ID and offline snapshot extension to `tests.verify_packaged_worker`. This selection keeps the developer-only modules in the source run.

```powershell
$sourceOnly = @('test_native_game_datagram', 'test_native_steam_messages',
    'test_bootstrap_coordinator', 'test_compare_network_reports', 'test_runtime')
$modules = Get-ChildItem tests -Filter 'test_*.py' | Where-Object BaseName -NotIn $sourceOnly |
    ForEach-Object { 'tests.' + $_.BaseName }
python -B -m tests.verify_packaged_worker --sha256 $sha256 --revision $revision --snapshot-test-shim $shim $archive $modules
```

The five source modules cover developer utilities, stock staging, child processes and the two native network fixtures. Check the final summary for skipped tests. The source run needs the three offline native extension modules on `PYTHONPATH` and `SILVERFISH_TEST_STEAM_DLL` pointing to the test adapter.

### Separate PC checks

* Use a fresh Steam lobby for identity, portraits, invitations, join latency, reconnect, voice and a third player trading. These require additional accounts and independent audio devices.
* Exercise the [Crossroads route](KNOWN-ISSUES.md#current-playtest-checks). The scripted pair covers a Dock worker and two controls. A boar, latched office door, jammer, Friendly Fire, and modded content have different interactions. Their field reports remain open.
* Run through a transition, a rest and Save and Quit. Reopen the save and inspect all guest slots. The scoped checkpoint check only reads the new campaign and cannot prove a complete multi-map replay.

A test that cannot start, find a target or observe the result is inconclusive. Keep the last successful step and the first disagreement. Recheck the affected path after a change. Recordings are silent and sampled independently of game frames.

See [known issues](KNOWN-ISSUES.md) for the compact group playtest route.
