# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

<a id="current-playtest-checks"></a>

## Retest on rc-723450e

In isolated Direct IP testing on rc-5158598, a guest could still see blood effects from hitting a teammate with Friendly Fire off. Neither player lost health. A guest also briefly saw the title during cross-map wipe recovery.

The last separate-PC playtest confirmed that appearance, equipment and the Crossroads office latch worked. Use a disposable campaign for the wipe check.

| Area | What to check |
| --- | --- |
| Escape | Try rejoining at River Dock while the host speaks to the Boatman. Both players should reach the results and return to the multiplayer menu. Drop spare gear first for matching totals. The stock screen values remaining gear separately for each player. |
| Guest combat | With Friendly Fire enabled, watch the host’s health after guest hits. On Crossroads, both players should see the same dead robot, broken office bottle and destroyed jammer. These actions disagreed in rc-15f71b7. |
| Lost to the Zone | Select different items, then have the host confirm first. Both players should return to play after the guest confirms. Both confirmation orders passed over local Direct IP. Please check the original stall over Steam. |
| Observatory | Check that both players see the same NPCs become hostile after a thrown object hits one of them. The test covers one NPC’s response to damage. |
| Animation | Take turns watching each other switch from lockpicks to a pistol and rifle, aim from a crouch, reload and throw a flare. Report any lingering item, raised muzzle during level aim, missing gesture or awkward grip with the item name and which player was watching. |
| Recovery | Watch a teammate crawl, revive them, then check that their weapon comes back after they stand. |
| Effects | Check that an airborne propane explosion has sound and a visible blast for the guest. |

An earlier three-player crash while trading remains unconfirmed. Please report another occurrence with the trader name and number of players nearby.

## Report a bug

A forced exit can leave only startup information in `run/status.json`. Check the map and session time before sharing it.

Include the release tag, connection type, map, action, and what each player saw. For a crash, attach the crash context and matching log. If a trade was in progress, name the trader and say who had their window open. Include the content mod and version when relevant. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Rejoin and crash guidance](PLAYING-COOP.md#rejoin-and-resume)
