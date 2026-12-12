# Known Issues

Use the same release candidate on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

## Current priorities

| Area | Status |
| --- | --- |
| Steam setup and recovery | Ordinary Steam invites and Public discovery worked in playtests. The stock-integrated menus, passwordless entry, simultaneous character creation, and restart recovery need a separate-PC retest. Isolated checks verified stock guest restart, invite retries after temporary Steam entry failures, and draft recovery when the host starts shutting down. Loopback checks verified enrollment with the same guest identity after a checkpoint and reclaiming the same character after travel. A timed check confirmed that a queued join can wait through travel, saving, and slot assignment in sequence. |
| Three-player trading | The earlier Steam host crash occurred in an animation worker while players traded. The actor and asset remain unknown. The mod now checks avatar mounts throughout registration and equipment setup. Isolated three-player runs verified contested trades, trader handoff during a disconnect, same-character rejoin, and reload playback during equipment changes. Retest the original crash on separate Steam PCs. |
| Combat and avatar state | Isolated checks verified Friendly Fire in both guest-to-guest directions with the Baseball Bat, Cut Down Rifle, and SG-71 A. The receiving guests logged native hurt cues. Both guests also rendered the host's Contractor Vest and Rusty Pistol in an isolated run. Compare equipment, hurt audio, and the overlay on Steam. |
| Performance | Isolated Depot and Crossroads runs held about 20 network heartbeats per second. A three-seat Observatory run completed a contested trade and guest reconnect with a longest game-thread interval of 32.0 ms on the same PC. The 100 ms response target, receive spikes, and rendered frame pacing still need measurements on separate Steam PCs. Packaged replays reduced full world snapshots on join, baseline reset, and delayed replies, including when a health sample arrives during a retry. Busy replies now pace pending travel reports and allow one retry for a fresh world-change notice. [Timing capture](PLAYING-COOP.md#network-timing) |
| Shared world and progress | Isolated checks verified streamed prop destruction, crate loot, buried loot, Signal Jammer payout, and party wipe recovery. An Observatory rejoin restored the host's journal flags, faction reputation, and party roster and kept the collected frog gone. Isolated Direct IP pairs recovered a Blue Cube use and confirmed refused, cancelled, and completed Crossroads departures after the local reply was lost. A packaged check verified the guest reissues device state when a room returns after a snapshot omission. Compare active quests, rendered outfits, cabinet lid presentation, room reloads, and travel recovery on Steam. |
| Content mods | Isolated checks covered mounted quest handling and stock-derived items and actors. Matching content packs still need a playtest across maps, including Blue Cube recovery after rehosting, shared quest rewards, and props from streamed rooms. |

[Build-by-build results and limitations](NATIVE-INTEGRATION.md#private-package-without-lua)

<a id="current-playtest-checks"></a>

## Next Steam retest

Use one host, two guests, and the same build on all three PCs. Start in Observatory and keep the campaign open into Crossroads. Record the build, map, acting player, and what each seat saw for any failure.

| Route | Check |
| --- | --- |
| Join and recover | Join an open Public lobby without a password prompt. Have both guests finish creating characters, and check their names in Manage Saves after the run. Restart one guest while the host saves or travels. Rejoin the same character on the current map. |
| Trade and combat | Have both guests open the same trader. Check the busy message, close the first window, and verify that the waiting guest can trade. With Friendly Fire enabled, both guests should land a rifle hit and a melee hit. Compare health and hurt feedback. Try an immediate weapon drop or sale after a hit, and Take Ammo after a reload. |
| Shared world and travel | Compare a cabinet lid, its loot, and a lit or broken lamp from both seats. Complete the Crossroads Signal Jammer and compare journal updates. Report an unexpected title return, a stuck wipe screen, or a guest-only death. |
| Performance | Capture network timing on all PCs for one repeatable Crossroads or Depot route. Include movement, a door, and a pickup. If a hitch is visible, include a PresentMon capture when possible. Compare the same moment across seats. [Timing capture](PLAYING-COOP.md#network-timing) |

The [extended scenario reference](https://github.com/hypnotoadtrance/silverfish-coop/blob/d471ba708cf39a241f4a2a3613aac51249199770/docs/KNOWN-ISSUES.md#current-playtest-checks) retains additional cases for a focused rerun after a report. The [stabilization audit](PROJECT-AUDIT.md) records which checks already have evidence.

## Resolved in two-PC playtests

Prior playtests confirmed ordinary Steam invites and Public discovery, Steam avatar sizing, cabinet loot, Observatory lamp state and breakage, ragdoll motion, busy barter feedback, shared trader stock, mushroom pickup and frog consumption, ladders, flare and pipe bomb throws, TV and radio power, candle state, individual death backpacks, and guest hunger recovery. Report regressions with the build and map.

## Compatibility with game updates and content mods

Use matching content mods on all PCs. Try joining while the host is on a mounted map. The guest should get a missing-content message when the map is absent and join with the same character once it is installed. With matching content, test a streamed pickup, a stock-derived door or breakable, and a custom quest from acceptance through reward. If a room contains a quest trigger or photo objective backed by a mounted table, leave the host outside that room during the guest action and confirm the journal advances once. Use hyphenated actor names if the pack supplies them. If the pack supplies a bed with a hyphenated actor name, rest there and verify that scripted return or party recovery uses the exact saved bed or its qualified fallback. Include a bed in a streamed room if the pack supplies one. Include any custom NPCs or acid pools along the route. If the pack has a placed stock electrode or a data-only variant, check its visuals and audio after the guest re-enters while the room is still unloaded on the host. If a streamed field can spawn a Burner, Electrode, Vortex, or Starburst, compare its roll on both PCs as each player leaves and returns to the room. Check that a placed or field-spawned Burner variant shows its fire jet and that it expires on both seats. Check the Starburst charge cue and the blast on both seats. Compare damage and the Vortex animation, and check that a destroyed Electrode stays gone. For a streamed Wandering or Lingering Teleport, compare its position and both effects. Confirm only the triggering player moves. If a stock critter appears in a streamed room, check that a guest can pick it up once and both seats lose its collision. Custom quest formats and scripts that directly change actors still need coverage. [Compatibility evidence](NATIVE-INTEGRATION.md#private-package-without-lua)

## Report a bug

Include the release tag, connection type, map, action, and what each player saw. Include the content mod and version when relevant. For a crash, attach the crash context and matching game log. For the trading crash, also name the active trader and say who had a trade window open. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Crash and reconnect guidance](PLAYING-COOP.md#rejoin-and-resume)

[Previous backlog and extended test route](https://github.com/hypnotoadtrance/silverfish-coop/blob/7d2107d49ba6cffb807093bccfd7dcd663f55cf2/docs/KNOWN-ISSUES.md) · [Integration notes](IN-GAME-INTEGRATION.md)
