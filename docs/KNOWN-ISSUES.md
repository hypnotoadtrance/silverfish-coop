# Known Issues

Use the same release candidate on every PC. Campaigns from before `rc-ad3c9da` require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

## Current priorities

1. **Steam setup and recovery.** Retest the stock-integrated menus, passwordless joining, simultaneous character creation, and rejoin after a guest crash or a host return to title.
2. **Three-player combat and trading.** Retest Friendly Fire, guest reload and damage, and exclusive access to both trader types. Capture the crash report if the host closes during a trade.
3. **Performance.** Compare the same route and party size on Steam, with the party HUD on and off. Isolated Depot and Crossroads tests maintained about 20 heartbeats per second. The 100 ms response target and reported receive spikes still need separate-PC measurements. Enable the traffic report on each PC to compare the same interval across the party. [Timing capture](PLAYING-COOP.md#network-timing)

## Open defects and targeted follow-ups

| Area | Latest evidence and remaining check |
| --- | --- |
| Steam and title | Invites and Public discovery worked in player tests. Isolated checks covered both password modes, delayed character creation and portraits, and restoring the same character after a host interruption. Direct IP recovered the same character and equipment after an abrupt guest exit. Simulated Steam recovered missed departure callbacks and, on `rc-185f7b8`, ended an initial join early when Steam confirmed lobby closure. `rc-896e4ba` also verified Steam removal during lobby entry and a fresh join afterward. Recheck password prompts, names in Manage Saves, audible menu feedback, and rejoin after a guest crash on Steam. |
| Trading and host stability | A three-player Steam session crashed in an animation worker while players traded. The exact actor and asset remain unknown. `rc-d3118ab` verified linked-layer handling and passed a three-seat Direct IP test of contested trades, armor changes, weapon remounting, and saved-character rejoin. `rc-4ffcfbe` verified that pending requests from the previous guest binding do not block a new trade window. `rc-f2a8bde` verified release of cash and barter reservations while the disconnected pawn still exists. Recheck trader handoffs and simultaneous access while someone changes armor or draws a weapon. |
| Combat | `rc-e7e20da` gives each guest a separate shot history so other players' firing cannot displace a delayed impact. Isolated Direct IP verified guest reload, delayed projectile impacts across rooms, and moving-target Friendly Fire. `rc-5e3be0c` verified bounded melee recovery in a compiled fixture and one recovered stock melee hit in an offscreen Direct IP pair. Recheck these on Steam, including a launcher impact during another guest's sustained fire. With a matching content pack, compare guest hit and death state on a custom NPC. |
| Avatars and party HUD | Isolated tests verified host and guest appearance, head and tail attachment, and the full five-player HUD. Recheck host gear on both guests, head and eye motion, utility poses, and portraits and markers after rejoin. |
| Progress and travel | Isolated tests covered delayed arrival, stacked High Jump, and party wipe recovery. On `rc-910555c`, a refreshed destination route survived its original deadline and the next guest entered after the bounded retry expired. Recheck slow arrivals, characters, retained gear, and journals after travel, rejoin, and party wipe on Steam. |
| Shared world and loot | Isolated tests covered locker and latch state, lamp breakage, pickup respawn, and media playback. `rc-05ddd53` verified guest fire particles, one stock blast receipt, and the standing tank wreck after guest re-entry. `rc-11740fd` covered streamed canister fire state in a compiled fixture. `rc-d30859d` verified smaller updates and recovery after dropped canister snapshots. In the next split-room Steam test, compare visible and audible fire, the blast, and remaining props after returning. `rc-e740497` verified the original drop receipt after a guest pawn leaves. Check that the Crossroads buried package stays collected after a Steam rejoin, along with the vehicle trunk and moving drop on the same route. On that route, compare a timed pickup in a streamed room before and after it replenishes. |
| Quests and content mods | Isolated tests covered stock and mounted quests, randomized pickups, turn-ins, and mounted-map joining. `rc-6a16fd3` kept a mounted quest visible when the host sent progress without preview text. `rc-1a77d5d` passed a simulated census of 256 quest pickups and an isolated Direct IP claim while the host room was unloaded. `rc-955fd5e` also verified that a newer placement snapshot wins between renewal batches. Retest Simmi, the board, and a shared quest pickup while another player is outside the room. With a matching content pack, check that a quest stays visible and its step updates while the guest is outside the quest room. |

[Build-by-build results and limitations](NATIVE-INTEGRATION.md#private-package-without-lua)

<a id="current-playtest-checks"></a>

## Next Steam retest

Use one campaign for the route. Start with Title through Three-player combat if two guests are available. Capture timing on each PC if the session can also cover a busy map.

| Route | What to check |
| --- | --- |
| Title and saves | Join an open Public lobby without seeing a password field. Try a protected lobby and check that any reconnect returns to the password field. Check hover and click sounds. Have both guests create characters together. **Save and Quit**, refresh the lobby list, check both names and creators in **Manage Saves**, then rehost and rejoin. Try a fresh Invite Only invite and Friends Only **Join Game** as time allows. |
| Party and recovery | Compare portraits, health, and the five-metre marker. Try **Escape → Multiplayer Options** and revive in both directions. After an interruption, rejoin as the same character and compare gear and journal. Check whether a fresh invite works after a guest crash. In a disposable campaign, end the host process during a guest's first load and check for the recovery message and a fresh invite after rehosting. |
| Three-player trade | Have both guests open the same cash trader and then the same dialogue barter. One should see the busy message and still be able to open another trader. Close a confirmed cash trade, open barter with another NPC, and have the second guest reuse the first counter after settlement. Try a partial stack and **Take Ammo** while another player changes armor. Have one guest disconnect with the window open. While their avatar is still present, have the host or another guest open that trader. After rejoining, take turns using the same counter. Check that a large barter listing loads while the other guest picks up items. |
| Three-player combat | Enable Friendly Fire and have both guests hit the host and each other with the same melee weapon and firearms. Compare damage and reactions. Have one guest fire a launcher from a distance while another fires a fast weapon. As the host approaches a streamed room, compare host and guest damage and deaths after a guest shotgun shot or melee hit there. Check one hit with Friendly Fire disabled in a separate lobby. |
| Observatory and Intro | Compare lid animation, loot and pickup sound, a held physics prop, an equipped-item drop, and a Bandage. Pick up cash while another guest loots quickly and check that each observer gets one cash notice. In the warehouse, shoot from under the garage door, then check guest reload, shared enemy death, the office switch, and broken planks. Take turns breaking ordinary and acid bottles and compare the shatter sound and particles. |
| Crossroads and travel | Check the 15-metre travel limit, office latch, trench or kill-volume recovery, a guest Flayer kill, the buried artifact by the scarecrow, and the Signal Jammer payout. After the guest picks up the buried package, reconnect and verify it remains in inventory and absent from the shared world. In a disposable campaign, confirm that party wipe waits for all players and retains each selection. |

## Resolved in two-PC playtests

Ordinary Steam invites and Public discovery, oversized Steam avatars, cabinet loot, Observatory lamp state and breakage, ragdoll motion, busy NPC barter feedback, shared trader stock, mushroom pickup, frog consumption, ladders, flare and pipe bomb throws, TV and radio power, candle state, individual death backpacks, and guest hunger recovery worked in prior playtests. Report regressions with the build and map.

## Compatibility with game updates and content mods

Use matching content mods on all PCs. Try joining while the host is on a mounted map. The guest should see a missing-content message when the map is absent and join with the same character once the map is installed. Custom quest formats and scripts that directly change actors still need coverage. [Compatibility evidence](NATIVE-INTEGRATION.md#private-package-without-lua)

## Report a bug

Include the release tag, connection type, map, action, and what each player saw. Include the content mod and version if applicable. For a crash, save the crash context and matching game log. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Crash and reconnect guidance](PLAYING-COOP.md#rejoin-and-resume)

[Previous backlog and extended test route](https://github.com/hypnotoadtrance/silverfish-coop/blob/d445fd8044d566e3a47cea624a82cab622a9f832/docs/KNOWN-ISSUES.md) · [Integration notes](IN-GAME-INTEGRATION.md)
