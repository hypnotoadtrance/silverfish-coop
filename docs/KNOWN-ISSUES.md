# Known Issues

Use the same release candidate on every PC. Campaigns from before `rc-ad3c9da` require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

## Current priorities

1. Retest the **party HUD** and **Multiplayer Options** on Steam. Isolated play covered two resolutions, the full five-player roster before and after movement, night portraits, the five-metre threshold, health updates after a revive in either direction, and removal after leaving. The menu controls, stock sound assets, and navigation rules passed isolated checks. Try both revive directions, physical menu navigation, and audible hover and clicks on Steam. [Party HUD design](DESIGN.md#party-hud-and-menu-review)
2. Compare the stock menu and interaction presentation with the same users on Steam, including public joining, save management, trade, travel, revive, and party wipe.
3. Capture networking and frame timing under active Steam gameplay. The five-player local Depot test kept the 20 Hz heartbeat and peaked at 540 kbps sent from the host. One host and two guest frame intervals crossed 50 ms while all five copies rendered on the same PC. [Measured results](NATIVE-INTEGRATION.md#private-package-without-lua)

Earlier Steam tests reported input delay, micro-stutters, and traffic spikes. Later two-player tests reported smooth play. Use matched routes and player counts to compare the next build, and record the map, action, and timing report when symptoms occur. [Steam timing capture](PLAYING-COOP.md#network-timing)

## Open defects and targeted follow-ups

| Issue | Status |
| --- | --- |
| Steam joining and rejoining | Earlier live sessions confirmed ordinary invites and Public discovery. Simulated tests on `rc-917c792` recovered an interrupted character-creation reply while two guests were joining, and Manage Saves loaded when a profile image stalled. Earlier checks covered passwordless and protected lobbies and a fresh invite after guest lobby membership was lost. Retest simultaneous creation, Manage Saves, and rejoining after a crash or timeout with real Steam accounts. |
| Crashes and unexpected returns to title | `rc-1eb1dd6` fixed a host session ending during the Scientist shop arrival save. An older Unreal map-load allocator crash remains unexplained. Earlier Direct IP tests recovered two distinct guest returns to title without ending the host session and covered host **Resume Last Save**. Repeat guest recovery and a fresh invite after a crash or timeout with real Steam accounts. [Recovery evidence](NATIVE-INTEGRATION.md) |
| Remote avatar visibility and attachment | A guest previously collided with an invisible host and both players saw detached heads. On `rc-698b9ba`, both seats recovered visible heads and tails after deliberate detachment in an isolated Direct IP session. The floating head reproduced in the `rc-3e46084` Observatory screenshot stayed aligned on both seats in the `rc-fa9f3d4` rendered pair. Recheck Steam first join and travel with different head shapes and hats, and look for the previously reported invisible host, tail gaps, gaze, and weapon pose issues. |
| Guest combat and recovery | In Direct IP on `rc-8404fc4`, the guest waited for a restored Crossroads Flayer's deliberately delayed starting health, then both seats agreed on the guest's hits and the enemy's death. On `rc-3609088`, guest hits on a drone and turret still applied when the host could neither trace the flight nor recover its own contact. On `rc-1240b12`, guest kills applied to full-health drone and turret copies on the host. Ordinary warehouse worker combat also passed. On Steam, retest a newly spawned Flayer, the partly open doorway, and melee against props and players. Direct IP recovery checks covered the chooser, cross-map travel, and expired guest reservations. [Verification history](NATIVE-INTEGRATION.md#private-package-without-lua) |
| Guest melee impact | In a paired Direct IP test with `rc-75597ac`, placed and spawned toolboxes moved on the guest before the host received the hit. Each hit applied damage once and retained its stock impact effect after the guest switched weapons. Retest immediate motion, the settled position, and audible impact for a heavy prop and a newly dropped prop on Steam. |
| Shared world state | Door and container animation, warehouse latch and lights, held props, destructible debris and audio, and weather have isolated coverage. On `rc-6ac2376`, a Direct IP guest collected a timed pickup while its room was unloaded on the host and saw both Observatory lamp variants already broken on a first join. On `rc-64d0543`, Observatory Angler Lamps, Observers, and Pyrogeists spawned once on the host and appeared on the guest. The guest acknowledged Angler colors, and the same pair verified Crossroads teleporter movement. Recheck rendered lighting, natural movement, jet contact, Observer offerings, and streamed placements on Steam. |
| Shared media | Muted Direct IP verified both players running the same TV clip and opening the same radio track. On `rc-56053d6` gameplay code, a first-time guest played the clip the host had started before joining. Playback position can differ. Retest audible radio, later selections, and joining with the radio already on. |
| Quests and content mods | Isolated Direct IP guests completed both Black Market cartridge hand-ins on `rc-66cdbb4` and the Scientist's Stone Maze Readings and Prototype Drill turn-ins on `rc-a060064` after fixture setup. On `rc-f5205fe`, a new Direct IP guest saw both previously unlocked tapes and exchanged a blank for Drill Test Results. The exchange survived level travel. Retest natural quest progression, the tape exchange and rejoin, randomized locations, and installed content mods over Steam. Scripts with new reward logic still need coverage. |

<a id="current-playtest-checks"></a>

## Next two-PC Steam retest

Use one campaign for the checks that fit your route. Start with the first four rows. Compare observations on both PCs before repeating a report, and note which player performed the action.

| Route | What to check |
| --- | --- |
| Title and join | Find an open Public lobby and confirm it skips the password field. Try a protected lobby separately. When a third player is available, have two guests create characters together. Check that each guest arrives near the host with a visible avatar. After Save and Quit, verify both names and creators in **Manage Saves**, then reopen the campaign and rejoin with both characters. |
| Party HUD | Check each teammate's portrait, name, and health, including after travel and at night. Cross five metres, go down and revive in both directions, then leave and rejoin. Try the individual switches, HUD sizes, keyboard focus, and hover and click sounds in **Escape → Multiplayer Options**. |
| Rejoin and recovery | Quit and rejoin with the same character. Check worn gear, weapons in slots, and the journal. If a guest crashes, retry with the same character while the host remains in the game. If the guest is still reconnecting, accept a fresh invite to the same lobby and check that it opens at title if reconnect times out. If the host returns to title, try **Resume Last Save** and rejoin the reopened lobby. |
| Observatory | Open and loot a cabinet and locker from either seat. Check the lid animation and pickup sound. Split a stack to the stash, drop a loaded sidearm while it is drawn and let the other player pick it up, and use a Bandage. If you have more than 200 rounds in one stack, drop a portion and compare the remainder and the recipient's count. Try a partial ammo purchase and **Take Ammo** on the loaded Cut Down Rifle in the trade window. Try accepting Fine Vintage from Simmi. |
| Intro warehouse | Shoot under the partly open garage door as a guest. Check damage, death, loot, and collision with the host. Try **R** and hold **R** to reload or change ammo. Both players should agree on magazine and reserve counts after swapping. Check the linked office switch and the boards' debris when broken. |
| Crossroads | Have a guest fight a newly spawned Flayer. Compare when it goes down and check that it stops attacking and blocking both players. Check the warehouse office latch and lockpick result, a vehicle trunk, and guest melee on a physics prop. Dig between the two rocks by the scarecrow and check that the package can be seen, handed off, and opened once. Have the guest destroy the Signal Jammer. Both journals should advance and the payout should apply once. |
| Travel and party wipe | Approach a transition while farther than 15 metres apart, regroup, and cross together. Check the fade and arrival position. Confirm a short press leaves a teammate downed and holding Interact revives them. For a wipe, choose retained gear on both seats in a disposable campaign. Rejoin as the guest around **Continue** or during the map transition. Check the destination and retained gear on both seats. |
| Extended route | At the Black Market, turn in Dead Drop and verify the bag, journals, and payout after rejoining. Have a guest turn in the chemical cartridge or all three requested cartridges at the Broker station and compare inventory, journal, and cash or debt. At the Scientist board, try Stone Maze Readings or Prototype Drill and compare available recordings at the tape station. Exchange one blank for Drill Test Results as a guest, then leave the zone and rejoin to check that the tape persists. At Lab 206, compare the terminal-controlled door on both PCs. At Black Lake, compare mine destruction. If a storm occurs, verify lighting returns to normal after repeated strikes. |

Other isolated fixes awaiting broader Steam play include campfire rest and Insomnia, artifact traits and disguises, faction advantages already earned when a guest joins, Blueprint and package use, throwable and launcher effects, fall damage, late-spawned NPC dialogue and stock, and loot replenishment on revisits. [Full verification history](NATIVE-INTEGRATION.md)

## Resolved in two-PC playtests

Earlier Steam playtests confirmed ordinary invites and Public discovery, the corrected Steam avatar size, cabinet loot, Observatory lamp state and breakage, ragdolls, melee Friendly Fire, busy-trader feedback, NPC stock and barter, mushroom pickup, frog consumption, ladder climbing, flare and pipe bomb throws, and TV, radio, and candle power state. They also confirmed individual death-backpack recovery and that eating restores guest hunger. Report any regression with its build and map.

### Completed cleanup pass

Superseded gameplay paths and old co-op save migrations were removed. Development builds can change save compatibility. [Save reset and supported formats](PLAYING-COOP.md#reset-co-op-campaigns)

## Compatibility with game updates and content mods

Both PCs need matching content mods. Isolated tests covered stock-format quest tables and boards, streamed quest bags, a discovered door into an unlisted stock map, and stock-based firearms. The `rc-609972d` package checks cover mounted-map melee input and streamed NPC barter receipts. In live Steam play, visit a custom destination, test melee and barter there, redeem a mounted quest with an item reward and follow-up, and use a custom throwable with stock detonation. Custom quest formats, prerequisites outside shared flags, and scripts that directly change world actors remain open. [Integration and tested examples](NATIVE-INTEGRATION.md#private-package-without-lua)

## Report a bug

Include the release tag, connection type, map or landmark, and the steps that led to the issue. Describe what the host and guest each saw. For custom content, include the mod name and version. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new)

[Archived backlog and prior build-by-build details](https://github.com/hypnotoadtrance/silverfish-coop/blob/1b1a00d90f149b1ccb2830e75a5d6ef416f436ac/docs/KNOWN-ISSUES.md) · [Integration notes](IN-GAME-INTEGRATION.md)
