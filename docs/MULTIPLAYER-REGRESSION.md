# Multiplayer regression record

## January 2, 2027 · Guest purchases and trade recovery

[rc-add5742](https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/v20270102.165353.0-rc.gadd5742) tracks the guest's selected stack when the stock popup opens directly. Confirmed recoverable refusals now keep the shop open. Replay tests exposed a second debit when unrelated actions displaced the original receipt, and a returning player's barter receipt could disappear after another guest traded. The host now retains cash outcomes for the area visit and favors the latest barter receipt per player.

| Check | Evidence |
| --- | --- |
| Lone Wolf Saloon | Private Direct IP pair `65830f38`, 70 seconds and two launches. The test set the initial balance to $5,000 and positioned the guest at the counter. Stock widget calls opened the quantity popup for an 82-round pistol ammo stack and confirmed two rounds for $11. Both copies of the backpack gained two rounds, the balance settled at $4,989 and total limited ammo fell from 422 to 420. Reopening preserved all three counts. |
| Paired recording | The guest saw the quantity popup at 48 s. At 50 s the original shop remained open with two rounds in the backpack. The new window at 52 s showed the same purchase. The checkpoint passed the title picker's resume check. |
| Automated checks | 212 focused tests passed in the checkout and again against the extracted worker with offline test dependencies. Simulated competing buyers, interrupted replies, campaign save changes, stock refusals, history rollover and full caches used controlled inputs outside the live pair. |
| Delivery | Clean install, upgrade from rc-b31b410 and repaired install matched. Both stale startup descriptors and a changed worker were detected. One isolated launch with matching gameplay DLL, embedded DLL and worker reached the title in 4.04 s and preserved the copied saves. The previous candidate discovered the update. The public ZIP matched SHA-256 `5fc9c627d1f2b1d6b1432117c9ea7749d3f160264a4356922e8a87d80a6a1f22`. |

The original report did not identify the input method or give a refusal code. The recording confirms a working stock popup path. Physical mouse input, the context-menu route on Steam and the earlier three-player crash remain [field checks](KNOWN-ISSUES.md#current-playtest-checks).

## January 2, 2027 · Interrupted pickups, campaign recovery and binoculars

[rc-b31b410](https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/v20270102.161013.0-rc.gb31b410) includes these changes. The guest now retries a delayed pickup locally when the inventory is briefly busy. Replaying the claim on the host could duplicate items, so the retry only applies the original receipt. Connected guests wait for outstanding pickup and drop work before confirming rest or travel. A timeout leaves the party in place and allows another attempt.

| Source and private run | Time and launches | Observed outcome |
| --- | --- | --- |
| d4d25c8 · 6cd18d04 | 142 s · 2 | Both observers passed 57 cues each. The wrist remained within the binocular bounds across 139 samples, including 34 while rising. Both rescue roles cancelled and completed a revive. |
| d4d25c8 · f8e4129a | 109 s · 2 | Playback stopped on both screens, but the first test treated a retained reference to a destroyed box as an active component. Changed the check to inspect the TV's owned interaction boxes. |
| b31b410 · 4a6a088e | 122 s · 2 | Two nine-round grants arrived in reverse order with a forced busy reply. The guest finished with one stack of 18. The warehouse latch and the guest shot against the host worked. A second shot broke the playing TV. Both sides lost playback, light and interaction. |
| b31b410 · 4382a419 | 169 s · 2 | The Dock blocked the host while the guest was 212 m away. All four crossings with the party together had zero pending reports. Both journals recorded the Crossroads jammer, one $200 payout, matching balances on escape and a return to the co-op title. |
| b31b410 · 11071483 | 74 s · 3 | Restarted the campaign and replaced the guest process during the Boatman conversation. The same character returned to the running host after 17.35 s. The journals, cash, debt and exit choice survived. Both players finished. |
| b31b410 · e010fbce | 95 s · 2 | With friendly fire disabled, guest melee and rifle contacts left the host at 250 health. Both games registered the worker's death. The host confirmed four kept items and waited for the guest to confirm three. Both reported the Observatory. Recording ended during the guest fade. |
| b31b410 · d6684410 | 154 s · 2 | Both melee and rifle friendly fire worked with damage enabled. The guest confirmed three items first and waited for the host's four. Both games resumed in the Observatory on video. The overall run failed because two swings below the cupboard left the acid bottle untouched on both PCs. |
| b31b410 · 8bb41b83 | 54 s · 2 | Loaded a checkpoint from an earlier private build. With debt cleared by the test, both ending screens showed $200 and both returned to the title. |
| b31b410 · 245011fe | 121 s · 2 | The guest found a clear approach above the cupboard but lost aim during the swing. The guest reported no applied hit, and both games retained the bottle. |
| b31b410 · 0398fcaa | 68 s · 2 | Held the test camera on the bottle through the animation. One guest contact applied. Both games removed the same bottle and rendered the acid burst at 49.2 s. |

The full checkout passed 2,559 checks. The worker extracted from the ZIP passed 2,558 checks using the offline test dependencies. The extra checkout check audited departure receipts. After adding the bottle check, 108 focused tests passed directly against the packaged worker, including both new event checks. These suites overlap.

The clean install, a merge upgrade from rc-a30bbd9 and a repaired legacy install produced the same active build. The upgrade preserved synthetic saves and settings. The previous worker directory remained on disk but inactive. A separate isolated launch with the public gameplay DLL, embedded DLL and worker reached the title in 4.47 s. The copied singleplayer saves were unchanged. The published ZIP matched its build checksum. Both packaged update checkers offered rc-b31b410 to the previous version and offered no update to rc-b31b410.

The paired games used private Direct IP fixtures on one PC. Some encounters deliberately gave the host and guest different weapon IDs to check damage when equipment identities disagree. The standard campaign accepted all three guest selections across maps. Staged encounters do not establish save persistence for mismatched weapons. Muted 5 fps clips supplement game state checks. Verify audio, the guest-only cracked-glass decal, animation timing and real Steam reconnects on two PCs. [Playtest checklist](KNOWN-ISSUES.md#current-playtest-checks) · [Repeat the routes](VIDEO-REVIEW.md)

## January 1, 2027 · Guest pickups, latches and remote equipment

**[rc-a30bbd9](https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/v20270102.45518.0-rc.ga30bbd9)** fixes out-of-order pickups into the same guest stack, an early latch rejection, a rifle disappearing after aim release and poor hand placement during a binocular lift. The final change removes a redundant drop command. [Reusable test routes](VIDEO-REVIEW.md) · [Steam checks](KNOWN-ISSUES.md#current-playtest-checks)

Independent reviewers compared both players' recordings, event logs and saved state. The office door appeared to work in the first run, but the host rejected the guest action before the lock animation finished. The repeat checked the actual reply as well as the door. The host accepted the original request in about 452 ms without a second press.

| Source and private run | Time and launches | Observed outcome |
| --- | --- | --- |
| c088f44 · a6cf417d | 151 s · 2 | Baseline exposed the latch rejection. Guest melee and rifle damage with friendly fire on, stacked jump, jammer, worker death and host-first recovery passed. |
| c088f44 · 883cf363 | 150 s · 2 | Dock to Observatory, Crossroads and back. The distance guard blocked early travel. A guest took the jammer bounty, destroyed the target and collected one shared $200 reward. Both journals, debt and return to title agreed. |
| c088f44 · 860652e1 | 48 s · 3 | Restarting the guest from a copied checkpoint recovered the character, completed quest and balance. |
| 0d25272 · b0e4caa4 | 153 s · 2 | Both observers passed 57 cues each. The rifle stayed visible across 228 checks after releasing aim. The wrist stayed inside the binocular prop bounds in 97 lift and reversal samples. Both players cancelled and completed revives. |
| 0d25272 · ee901f9a | 119 s · 2 | Invalid run. An in-game test probe failed while reading the event history. Moved the check outside the game and discarded dependent results. |
| 0d25272 · 98ea7070 | 127 s · 2 | Two reversed nine-round pickups produced one stack of 18. Both games agreed on the office door, guest-destroyed jammer, hostility target, glass, TV clip and music-box power. The host fell from the jammer platform, blocking the later worker and recovery checks. |
| a30bbd9 · 50971083 | 90 s · 2 | The repeated pickups gave 18 rounds and removed both drops without a duplicate command. With friendly fire off, knife and rifle hits left the host at 250 health. The guest killed a moving worker. Both games still showed it dead two seconds later. The guest kept three items and waited for the host to keep four. Both returned to the Observatory. |

Seven isolated Direct IP pairs used 15 launches. The single-player save baselines matched and the private replicas were restored after every run. A separate cold start with the release binaries and worker reached the title in 3.43 seconds. Clean and upgrade preflight passed, along with 423 focused checkout checks and 414 packaged checks. The campaign and reconnect results above are baseline evidence.

**Limits.** The pickup test drives the stock drop and guest pickup queue directly. A separate check covers a changed reserve after reload. Test the full reload, pickup and travel sequence by hand. The two games recorded different negative health values after the worker died, with matching death and position. The muted recordings do not establish TV playback timing or sound. One wrist briefly measured about 23 cm outside the binocular bounds when standing up while lowering them. The 5 fps recording could miss a brief gap. With capture paused the two observers updated 80 and 135 times per second, with 95th percentile gaps of 15 and 9 ms. These are local playback measurements.

## December 26, 2026 · Motion and menu review

**rc-c088f44** keeps the stock movement clips. Compatible changes carry the current stride or stroke forward. Running landings add a small dip, while standing landings retain the stock animation. The display follows the game frame between 20 Hz network samples. A single-node clip switch can still be visible, particularly when the two poses differ.

The review found two problems that clip names alone missed.

- The first paired recording showed a mushroom above the eyes on a leaning character. The revised gesture lifts the right hand with the food. The test checks the visible mesh center against the snout and wrist, and the recording shows the weapon returning afterward.
- A front view made a level rifle look steep. The display axis was level, but combining a lean with an upward look introduced 3.85° of error on both screens. After combining the rotations, the remaining difference rounded to 0.00° on both rigs for upward and downward leans. The displayed rifle does not control gameplay traces.

Four isolated Direct IP pairs covered the initial audit, hand placement, rifle diagnosis and final verification. The last pair passed 57 controlled cues per observer. Both players cancelled and completed a revive. With screenshots paused for two seconds, playback advanced 122 times per second for the host and 143 for the guest. The 95th percentile gaps were 10 and 8 ms respectively. This measures observer playback on one PC. Video sampled at up to 5 fps shows placement and UI feedback. It cannot establish smoothness at full speed.

The menu checks cover host and join settings, lobby feedback and permanent deletion warnings. Twelve combinations of character name and creator kept the same text layout and button offset with and without a portrait. HUD layout checks cover the screen edge and roster overlap. The pass included 434 focused checks in the checkout and 88 against the packaged worker, plus clean and upgrade preflight checks. One isolated cold start with the release binaries and worker reached the title in 3.43 seconds. Save baselines matched.

The pairs drive observer poses and display equipment in a private build. They do not cover physical input on separate PCs, sound, every weapon and outfit combination, or every screen scale. See the [Steam playtest checklist](KNOWN-ISSUES.md#current-playtest-checks).

## December 21, 2026 · Binoculars

**rc-7ccc72d** adds a two-handed binocular pose for remote players. The first recording showed the lenses following the head while the hands stayed low. The revised Direct IP pair at 2474c2c passed 47 animation checks per observer, including eight binocular cases. The recording showed the two hands rising with the lenses, tracking a sideways scan and an upward look, and returning to the lowered pose. The final change guards visual cleanup during pawn teardown.

The private test supplies equipment and motion cues directly to the observers. It checks the live mesh attachment, arm pose, lean and stock animation clips. It does not exercise a physical aim button over Steam. Check rapid aim reversals and equipment swaps on separate PCs. Rigs without the required arm joints retain the stock pose.

## December 20, 2026 · Recovery after exchanging items

**rc-a07ec7f** follows a two-player session that stalled on the keep-items screen. The startup report did not contain the rejected selections. The native path now tries to match unique, equivalent backpack rows when internal IDs differ. The regression covers different IDs, altered payloads and ambiguous duplicates.

Two isolated Direct IP pairs opened Lost to the Zone with different loadouts. The host selected four items and the guest selected two. The first confirmation stayed pending for the other player, then both games returned to the Observatory. The host confirmed first on the recovery change at 5964e54a. The guest confirmed first on a07ec7f after the backpack refresh and Insomnia changes. These runs do not recreate an entire Steam session with the original items.

On a07ec7f, both observers passed 39 controlled animation checks and both players cancelled and completed revives. The paired video showed the progress bar only on the rescuer's view. A rifle still tilted steeply during aim entry. The simulated cues do not establish actual food placement or flashlight alignment with a specific loadout.

The focused suite passed 339 checks. The release passed clean install and outdated descriptor checks. An isolated launch with matching gameplay, embedded and worker binaries reached the title menu. Check live ammo transfers, broken media, package awards, Insomnia and travel consumables on separate PCs.

## December 20, 2026 · Animation and revive feedback

**rc-cab6f32** passed 39 controlled animation checks on each side of an isolated Direct IP pair. The first run caught an extra idle clip as a moving player stood up from crouch. In the final run each observer saw one clip change through that transition. The stock clips still switch at a threshold while stance and movement inputs ease between samples.

With recording paused for a two-second walking sample, playback advanced 113 times per second on the host and 143 on the guest. The 95th percentile intervals between observer updates were 11 and 9 ms respectively. These measurements describe local playback on one PC. Network updates stayed at 20 Hz.

Both players took turns releasing Interact early and then completing a fresh five-second revive. The [paired recording procedure](VIDEO-REVIEW.md) checks cancellation and recovery. Review the meter in both views and check movement, weapon changes and recoil over Steam on separate PCs.

## December 20, 2026 · Guest combat and travel

**rc-a6129d0** follows a Steam Public playtest of rc-723450e. The host report showed missing weapon and shot records. The earlier test had used identical inventory identifiers on both sides. The revised [Crossroads run](VIDEO-REVIEW.md) deliberately uses different weapon identifiers and a different starting round count on the host's copy.

- The host lost health to guest melee and rifle hits with Friendly Fire enabled. With it disabled, the host stayed at 250 health and the guest recorded contact. The guest broke a glass acid bottle, killed a worker robot and destroyed a jammer. Both games agreed on each outcome. The test did not check quest credit or a loose object's full trajectory.
- Both games reported the music box starting and stopping. A damaged NPC showed aggression on both sides and included the guest on the host's target list. The harness used direct stock damage. A thrown object at the Observatory still needs a field check.
- Host adoption and guest projection both set the stock open state on a fridge, trunk, regular wardrobe, gun wardrobe and large crate. The fixture checks the observer path independently on each side. It does not prove physical looting, lid timing or artifact chest behavior.
- Each observer passed 31 animation checks. Clip selection alone missed a neutral lean earlier. The new test reads the body transform and the recording shows both actors tilt. The walk sample recorded about 88 and 122 local updates per second against a 20 Hz network tick.
- A robot downed a player before the planned wipe in a combined run. A separate pair tested recovery before ambient combat. Both confirmation orders returned the party to the Observatory. Reviewing the recording caught the title showing despite a successful rejoin. The final host-first sample showed black through the handoff and then the destination on both sides.

The pass used 450 focused automated tests, nine isolated pairs (18 game launches including diagnosis) and a cold start using the public build's gameplay, embedded and worker files. The clean install check passed and startup rejected the old descriptor. These are isolated Direct IP results with muted recordings. See the [Steam checks](KNOWN-ISSUES.md#current-playtest-checks) for remaining field coverage.

## December 19, 2026 · Host and guest animations

**rc-723450e** passed [31 controlled animation checks](VIDEO-REVIEW.md#review-host-and-guest-animations) on each observer in an isolated Direct IP pair. The test read the asset the game bound to each remote character. It covered rifle and pistol holds, offhand light, walk and run, aim and lean, crouching, landing, climbing, swimming, reload, throw, interaction, item use, hit reaction, downing, crawl and recovery. Holding Interact produced one reach.

Reviewing both views caught a raised muzzle during level aim, empty-handed crouches with a rifle, and weapons visible in the crawl and early stand-up. After correction, the recorded rifle followed the sight line and the weapon returned after the rise. The [animation ownership table](DESIGN.md#animation-ownership) describes which movements use stock clips. The ladder and swim samples drove the rig in place. They do not establish contact with a ladder or water. The recordings were muted.

A separate Crossroads run passed with pipe and rifle hits, a moving boar, the jammer, office latch, TV, acid bottle, NPC hostility and guest-first wipe recovery. Both views showed the players back in the Observatory. The guest kept two items and the host kept four.

Four knife and robot runs failed to complete every check in one session. An early fight and lingering acid damage disrupted later inputs. The knife also missed the bottle behind the cupboard in one run. The guest destroyed it in another. The runner now schedules the fight last and moves the guest clear of the acid on contact. Forced placement near a randomized jammer could put the host camera below terrain even when both peers agreed on destruction. Keep the knife contact and rooftop setup open for follow-up.

The animation pass used ten isolated pairs across development and verification. Both replicas were restored and single-player saves stayed unchanged. A separate cold launch used the release binaries. Clean and upgrade preflights and 151 focused checks against the packaged worker passed. The public ZIP matched its published SHA-256. [Separate-PC checks](KNOWN-ISSUES.md#current-playtest-checks) include rapid utility swaps, hand placement, timing during combat and a live teammate revival.

## December 18, 2026 · One host and one guest

**rc-5158598** passed ten isolated Direct IP runs on one Windows PC. These used 21 game launches, including one replacement guest. An additional cold start checked the release binaries. Both game replicas were restored after every run and the copied single-player save slots stayed unchanged.

| Scenario | Evidence |
| --- | --- |
| New characters | Both creators completed. The guest matched the host’s face, eyes, armor and held rig. Three High Jump stacks gave both simulations a jump velocity of 975. |
| River Dock | Guest radio and circuit changes persisted beyond the preview, then reverted on request. The warehouse worker died in both games and ammunition matched. |
| Crossroads | Guest attacks killed a moving boar and a worker in separate runs. Both games agreed on the jammer, office latch, door, TV clip and broken acid bottle. One boar death reached the guest after the host. Both recorded death at the two-second follow-up. |
| Friendly Fire | Pipe, knife and rifle attacks lowered host health when enabled. With damage disabled, the guest hit the host with a knife and rifle. Health stayed at 250 on both seats. The guest still saw blood. Impact logs confirmed the rifle hit the host. |
| Hostility | The Observatory and Crossroads checks matched the affected NPC’s combat target after scripted host contact. This does not establish a whole faction’s reaction to a thrown prop. |
| Wipe and recovery | Both confirmation orders worked. The guest submitted two selections and the host four in the guest-first test. The guest briefly saw the title during cross-map recovery. Two cold loads returned to the Observatory. One continued through Crossroads, back through the Observatory and out of River Dock. |
| Fresh campaign | At 212 m separation, the host stopped 62 cm short of the Dock exit centre. Together they crossed four gates. Both journals advanced and redeemed the jammer bounty once for $200. Both saw the in-debt outcome and returned to the co-op menu. |
| Rejoin | The fresh campaign loaded at revision 12. The runner stopped only the guest and reconnected in 17.1 seconds. The host session stayed up with one bound guest, the same character, $200 and the redeemed contract. On a separate post-wipe load, the guest’s debt initially read zero and matched the host’s outstanding debt at the next sample two seconds later. |
| Alternate ending | The fixture cleared debt on a copy of a Dock save. Both screens showed $200 cash and “Debts paid”. The guest’s retained gear added $8 only to their results. Both returned to the co-op menu. |

[Run the scenarios](VIDEO-REVIEW.md). The fixture supplies equipment, stages positions, invokes selected stock controls and aims test attacks. Nine silent recordings were sampled against the paired game state. Guest replacement ran unrecorded. These checks cover an assisted route through the game, with no claim of every quest, free aiming, real network latency or Steam coverage.

The [release ZIP](https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/v20261215.225731.0-rc.g5158598) matched the GitHub asset digest. Clean installation, upgrade preflight, cold startup and 49 checks against the embedded worker passed. All 2,532 tests also passed with the native test libraries in both the checkout and the extracted worker. The full ZIP suite required developer fixtures for the report tool, stock staging and bootstrap subprocess. The C++ stash ticket, crate wake and mushroom path checks passed separately.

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

## How to repeat the automated checks

Build the three test extensions and Steam SDK fixture from `tests/fixtures` for the worker’s Python version. Set `$fixtures` to their directory and use the development environment with the worker dependencies. Supply the archive, full commit ID and expected SHA-256 from the build record.

```powershell
$env:PYTHONPATH = "$fixtures;$env:PYTHONPATH"
$env:SILVERFISH_TEST_STEAM_DLL = "$fixtures/steam_sdk_fixture.dll"
python -B -m unittest discover -s tests -v

$modules = Get-ChildItem tests -Filter 'test_*.py' | ForEach-Object { 'tests.' + $_.BaseName }
python -B -m tests.verify_packaged_worker --sha256 $sha256 --revision $revision `
    --snapshot-test-shim "$fixtures/_silverfish_snapshot_compare_v1.pyd" `
    --datagram-test-shim "$fixtures/_silverfish_game_datagram_v1.pyd" `
    --steam-test-shim "$fixtures/_silverfish_steam_messages_v1.pyd" `
    --steam-test-sdk $env:SILVERFISH_TEST_STEAM_DLL --development-fixtures $archive @modules
```

Check both summaries for skipped tests. The full verifier adds the offline libraries and developer inputs only under a temporary directory. For a focused check without those additions, follow [release verification](RELEASING.md). Historical Lua-driven game scenarios require a different loader and do not validate the native-only build.

## Separate PC checks

Use the [Steam retest list](KNOWN-ISSUES.md#current-playtest-checks). Prioritize unscripted hits, visual and audio effects, reconnecting after a crash and confirming a wipe with the actual item picker.
