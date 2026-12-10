# Known Issues

Use the same release candidate on every PC. Campaigns from before `rc-ad3c9da` require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

## Current priorities

1. **Steam setup and recovery.** Retest the stock-integrated menus, passwordless joining, simultaneous character creation, and rejoin after a guest crash or a host return to title.
2. **Three-player combat and trading.** Retest Friendly Fire, guest reload and damage, and exclusive access to both trader types. Capture the crash report if the host closes during a trade.
3. **Performance.** Compare the same route and party size on Steam, with the party HUD on and off. Isolated Depot and Crossroads tests maintained about 20 heartbeats per second. The 100 ms response target and the cause of reported receive spikes still need separate-PC measurements. [Timing capture](PLAYING-COOP.md#network-timing)

## Open defects and targeted follow-ups

| Area | Latest evidence and remaining check |
| --- | --- |
| Steam and title | Invites and Public discovery worked in player tests. Isolated checks covered open and password-protected joining, delayed metadata and character creation, and safe host recovery. `rc-2bb05ec` verified character selection before a delayed profile picture arrived. `rc-0b62837` recovered a Steam membership interruption during startup in an encrypted loopback. Recheck password prompts, names in Manage Saves, audible menu feedback, and reconnect after a guest crash. |
| Trading and host stability | A three-player Steam session crashed in an animation worker while players traded. The exact actor and asset remain unknown. Isolated multiplayer tests covered exclusive access, lost trade replies, and outfit updates. Recheck simultaneous access and trade while someone changes armor or draws a weapon. |
| Combat | Isolated pairs verified guest kills and room-dependent impacts. `rc-9a64d83` passed a packaged timing check for an impact retry after an earlier delay. Recheck reload, ammo switching, impacts near doorways, and Friendly Fire in all directions on Steam. |
| Avatars and party HUD | Isolated tests verified host and guest appearance, head and tail attachment, and the full five-player HUD. Recheck host gear on both guests, head and eye motion, utility poses, and portraits and markers after rejoin. |
| Progress and travel | Isolated tests covered delayed arrival, stacked High Jump, a stalled destination connection, and party wipe recovery. Recheck characters, retained gear, and journals after travel, rejoin, and party wipe on Steam. |
| Shared world and loot | Isolated tests covered locker and latch state, lamp breakage, placed pickup respawn, streamed prop damage, and media playback. `rc-cab0b5e` verified that a board stayed broken on a guest's first room load while the host's roster was full. Recheck shared state while players are in different rooms, including a vehicle trunk, a moving drop, and the Crossroads buried package. |
| Quests and content mods | Isolated tests covered stock and mounted quest discovery, randomized placements, turn-ins, and mounted-map joining. Retest Simmi and the board, scripted objectives, and a matching content pack on separate PCs. |

[Build-by-build results and limitations](NATIVE-INTEGRATION.md#private-package-without-lua)

<a id="current-playtest-checks"></a>

## Next Steam retest

Use one campaign for the route. Start with Title through Three-player combat if two guests are available. Capture timing on each PC if the session can also cover a busy map.

| Route | What to check |
| --- | --- |
| Title and saves | Join an open Public lobby without seeing a password field. Check hover and click sounds. Have both guests create characters together. **Save and Quit**, refresh the lobby list, check both names and creators in **Manage Saves**, then rehost and rejoin. Try a fresh Invite Only invite and Friends Only **Join Game** as time allows. |
| Party and recovery | Compare portraits, health, and the five-metre marker. Try **Escape → Multiplayer Options** and revive in both directions. After an interruption, rejoin as the same character and compare gear and journal. Check whether a fresh invite works after a guest crash. |
| Three-player trade | Have both guests open the same cash trader and then the same dialogue barter. One should see the busy message and still be able to open another trader. Try a partial stack and **Take Ammo** in trade while another player changes armor. |
| Three-player combat | Enable Friendly Fire and have both guests hit the host and each other with the same melee weapon and firearms. Compare damage and reactions. Check one hit with Friendly Fire disabled in a separate lobby. |
| Observatory and Intro | Compare lid animation, loot and pickup sound, a held physics prop, an equipped-item drop, and a Bandage. In the warehouse, shoot from under the garage door, then check guest reload, shared enemy death, the office switch, and broken planks. |
| Crossroads and travel | Check the 15-metre travel limit, office latch, trench or kill-volume recovery, a guest Flayer kill, the buried artifact by the scarecrow, and the Signal Jammer payout. In a disposable campaign, confirm that party wipe waits for all players and retains each selection. |

## Resolved in two-PC playtests

Ordinary Steam invites and Public discovery, oversized Steam avatars, cabinet loot, Observatory lamp state and breakage, ragdoll motion, busy NPC barter feedback, shared trader stock, mushroom pickup, frog consumption, ladders, flare and pipe bomb throws, TV and radio power, candle state, individual death backpacks, and guest hunger recovery worked in prior playtests. Report regressions with the build and map.

## Compatibility with game updates and content mods

Use matching content mods on all PCs. Try joining while the host is on a mounted map. The guest should see a missing-content message when the map is absent and join with the same character once the map is installed. Custom quest formats and scripts that directly change actors still need coverage. [Compatibility evidence](NATIVE-INTEGRATION.md#private-package-without-lua)

## Report a bug

Include the release tag, connection type, map, action, and what each player saw. Include the content mod and version if applicable. For a crash, save the crash context and matching game log. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Crash and reconnect guidance](PLAYING-COOP.md#rejoin-and-resume)

[Previous backlog and extended test route](https://github.com/hypnotoadtrance/silverfish-coop/blob/d445fd8044d566e3a47cea624a82cab622a9f832/docs/KNOWN-ISSUES.md) · [Integration notes](IN-GAME-INTEGRATION.md)
