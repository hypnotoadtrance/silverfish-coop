# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

<a id="current-playtest-checks"></a>

## Retest on rc-a6129d0

Use a fresh Steam Public campaign with the same build on both PCs. We saw the failures below in rc-723450e. The [regression record](MULTIPLAYER-REGRESSION.md) explains which checks we could reproduce locally.

| Area | What to check |
| --- | --- |
| Guest combat | With Friendly Fire on, hit the host with a melee weapon and a gun. Check health on the host. With it off, health should stay unchanged. A guest may still see a blood effect. |
| Crossroads | Have the guest hit a loose prop, break an acid bottle, kill a robot and destroy the jammer. Check for snapback, continued attacks and journal credit on both PCs. |
| World | Alternate who opens wardrobes, chests, fridges, double-wide crates and trunks. Both players should see the open container and share the contents. Try the Farm House music box and compare sound. |
| Hostility | At the Observatory, have the host provoke an NPC with a thrown object. Check that the guest sees the attack and that the NPC can target either player. |
| Animation | Watch each other lean left and right, eat, use medicine, and switch from lockpicks to a gun. Report the item and which view shows any missing or lingering model. Check the sound and blast from a propane explosion. |
| Travel and recovery | Watch for a title flash on normal travel. In a disposable campaign try Lost to the Zone with different selections. Both players should return to play after the second confirmation. |
| Escape | Try rejoining at River Dock while the host speaks to the Boatman. Both players should reach the results and return to the multiplayer menu. The stock screen values each player's remaining gear separately. |

An earlier three-player crash while trading remains unconfirmed. Please report another occurrence with the trader name and number of players nearby.

## Report a bug

A forced exit can leave only startup information in `run/status.json`. Check the map and session time before sharing it.

Include the release tag, connection type, map, action, and what each player saw. For a crash, attach the crash context and matching log. If a trade was in progress, name the trader and say who had their window open. Include the content mod and version when relevant. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Rejoin and crash guidance](PLAYING-COOP.md#rejoin-and-resume)
