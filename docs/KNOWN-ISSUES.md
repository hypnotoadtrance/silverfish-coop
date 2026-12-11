# Known Issues

Use the same release candidate on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

## Current priorities

| Area | Status |
| --- | --- |
| Steam setup and recovery | Ordinary Steam invites and Public discovery worked in playtests. The stock-integrated menus, passwordless entry, simultaneous character creation, and restart recovery need a separate-PC retest. Isolated checks verified the stock guest restart, finished drafts after rehosting, and invite retries after temporary Steam entry failures. Transport checks now verify that guests stay connected through a busy host response or an unfinished request. |
| Three-player trading | The earlier Steam host crash occurred in an animation worker while players traded. The actor and asset remain unknown. Isolated runs verified contested trade, trader handoff during a guest disconnect, same-character rejoin, and reload playback during equipment changes. A timing guard now checks the stock animation attachment before enabling playback. |
| Combat and avatar state | Isolated checks verified Friendly Fire in both guest-to-guest directions with the Baseball Bat, Cut Down Rifle, and SG-71 A. The receiving guests logged native hurt cues. Both guests also rendered the host's Contractor Vest and Rusty Pistol in an isolated run. Compare equipment, hurt audio, and the overlay on Steam. |
| Performance | Isolated Depot and Crossroads runs held about 20 network heartbeats per second. A three-seat Observatory run completed a contested trade and guest reconnect with a longest game-thread interval of 32.9 ms. The 100 ms response target, receive spikes, and rendered frame pacing still need measurements on separate Steam PCs. Packaged replays reduced full world snapshots on join, baseline reset, and delayed replies, including when a health sample arrives during a retry. Busy replies now pace pending travel reports and allow one retry for a fresh world-change notice. [Timing capture](PLAYING-COOP.md#network-timing) |
| Shared world and progress | Isolated checks verified streamed prop destruction, crate loot, buried loot, Signal Jammer payout, and party wipe recovery. An Observatory rejoin restored the host's journal flags, faction reputation, and party roster and kept the collected frog gone. Compare active quests, rendered outfits, cabinet lid presentation, and recovery on Steam. |
| Content mods | Isolated checks covered mounted quest handling and stock-derived items and actors. Matching content packs still need a playtest across maps, including Blue Cube recovery after rehosting, shared quest rewards, and props from streamed rooms. |

[Build-by-build results and limitations](NATIVE-INTEGRATION.md#private-package-without-lua)

<a id="current-playtest-checks"></a>

## Next Steam retest

Use one campaign with a host and two guests where possible. Keep the campaign open from Observatory to Crossroads. If time is limited, start with title, trade, and combat.

| Route | What to check |
| --- | --- |
| Title and saves | Join an open Public lobby without a password prompt. Try a protected lobby during a brief reconnect. Check menu sounds and both guest names and creators in **Manage Saves**. Have both guests finish character creation as the host saves or travels. If the lobby closes as a guest finishes editing, rehost the same campaign and try **Retry Character Creation**. Try an Invite Only invite and Friends Only **Join Game** if time allows. Accept an invite to a different lobby while playing, then return to the title and check that the new lobby opens. |
| Observatory trade | Try the same cash trader and dialogue barter from both guests. The second player should get the busy message and be able to use a different trader. Check partial stacks and **Take Ammo** while the other guest changes armor or reloads. Disconnect one guest with a window open. Check that the other guest can take over while the old seat is retiring, then rejoin and reopen the trader when free. Confirm one stock and wallet change per trade. |
| Combat and restart | With Friendly Fire enabled, both guests should be able to hit the host and each other with the same firearm and melee weapon. Compare ammo, damage, reactions, and local hurt feedback. Try a launcher impact while another guest fires or breaks a bottle. Compare the effects and whether either guest feels a pause. Check a weapon once with Friendly Fire disabled. Restart one guest while the host stays in the map, rejoin the same character, and repeat a shot, manual reload, stack merge, and consumable use. The isolated Direct IP run passed these stock actions. |
| Party recovery | Compare portraits, health, the five-metre marker, and **Escape → Multiplayer Options**. Check head and eye motion and equipped utility poses on both guests. Rejoin the same visit and confirm that existing outfits and party cards reappear on the returning seat. Check that a stowed flashlight or a switched-off helmet light clears after a brief connection interruption. Revive in both directions, including after a downed guest rejoins. In a disposable campaign, close a guest's game while they hold a prop. The prop should fall, and the same character should recover their inventory and gear when they return. Try rehosting after a host exit during a guest's first load. |
| Observatory and Intro | Compare container lids, loot, pickup sounds, cash popups, and equipped-item drops. Have two players claim one drop and check that only one receives it. Rejoin the same map and verify that a collected placed item stays gone and that a partly looted cabinet still shows the same lid and remaining contents. Compare Bandage effects, a one-hour rest, and a lamp or radio toggle after reconnect. In the warehouse, try shooting under the garage door, opening the office latch, and breaking a plank or bottle. Check enemy damage and deaths, shatter cues, and whether the destruction persists for a late joiner returning to the room. |
| Crossroads and travel | Check the 15-metre travel limit, recovery after falling out of bounds, a guest Flayer kill, and whether a dead Bandit's old interaction point clears. Dig up and open the artifact package by the scarecrow, then compare it across rejoin or rehost. Complete Signal Jammer. Check journals, faction reputation, each guest's earned XP, and shared cash and debt before and after rejoining the same visit. If a Missing Contact package handoff overlaps a reconnect, check that the recipient gets one copy. In a disposable campaign, confirm party wipe waits for everyone and retains each selection. |
| Performance | On Depot or Crossroads, record the same route, party size, and actions with the party HUD on and off. Capture on every PC and note the local time of a hitch, delayed action, or traffic spike. [Timing capture](PLAYING-COOP.md#network-timing) |

## Resolved in two-PC playtests

Prior playtests confirmed ordinary Steam invites and Public discovery, Steam avatar sizing, cabinet loot, Observatory lamp state and breakage, ragdoll motion, busy barter feedback, shared trader stock, mushroom pickup and frog consumption, ladders, flare and pipe bomb throws, TV and radio power, candle state, individual death backpacks, and guest hunger recovery. Report regressions with the build and map.

## Compatibility with game updates and content mods

Use matching content mods on all PCs. Try joining while the host is on a mounted map. The guest should get a missing-content message when the map is absent and join with the same character once it is installed. With matching content, test a streamed pickup, a stock-derived door or breakable, and a custom quest from acceptance through reward. Use hyphenated actor names if the pack supplies them. If the pack supplies a bed with a hyphenated actor name, rest there and verify that scripted return or party recovery uses the exact saved bed or its qualified fallback. Include a bed in a streamed room if the pack supplies one. Include any custom NPCs, acid pools, or electrodes the route crosses. If a stock critter appears in a streamed room, check that a guest can pick it up once and both seats lose its collision. Custom quest formats and scripts that directly change actors still need coverage. [Compatibility evidence](NATIVE-INTEGRATION.md#private-package-without-lua)

## Report a bug

Include the release tag, connection type, map, action, and what each player saw. Include the content mod and version when relevant. For a crash, attach the crash context and matching game log. For the trading crash, also name the active trader and say who had a trade window open. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Crash and reconnect guidance](PLAYING-COOP.md#rejoin-and-resume)

[Previous backlog and extended test route](https://github.com/hypnotoadtrance/silverfish-coop/blob/7d2107d49ba6cffb807093bccfd7dcd663f55cf2/docs/KNOWN-ISSUES.md) · [Integration notes](IN-GAME-INTEGRATION.md)
