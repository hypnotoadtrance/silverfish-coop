# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

<a id="current-playtest-checks"></a>

## Retest on rc-b31b410

Start a private co-op campaign with the same build on both PCs. The highest-value checks involve timing that differs over Steam.

1. Have the guest collect two drops of the same ammo in quick succession. Rest or travel right away. Rejoin and verify the reserve increased once by the combined amount.
2. Have the guest break a playing TV and radio. Check that both players lose sound and interaction. In a local recording the TV went dark for both players, but only the shooter saw the cracked glass.
3. Lower binoculars while rising from a crouch. Watch the other player from the side and report a gap between the wrist and the binoculars.

Use a disposable campaign to check **Lost to the Zone**. [Local regression results](MULTIPLAYER-REGRESSION.md)

| Area | What to check |
| --- | --- |
| Party wipe | Trade loot, choose different items to keep, then have the host press Continue first. If the guest button reactivates, record both selections. |
| Inventory | Open a buried package and check for the reward before closing the backpack. |
| World | Try an Insomnia bed as host and drag travel consumables onto the player card. |
| Presentation | Compare aim, lean, downed posture, eating, flashlight direction and the overhead marker while panning. Watch for a steep rifle angle during aim entry or a second flashlight after cycling items. |

## Still open

- A guest reported that buying ammo at Lone Wolf Saloon closed the shop without completing the purchase. Another shop worked.
- Check guest feedback for harvesting, Stim Pills and the Hunger card. Record the stats before and after use.
- A guest reported a missing flame, a mannequin repeatedly standing up and a dead robot still speaking. Check locked-door sounds and enemy explosion warnings on both screens.
- Compare arrival direction after travel and retry the River Dock ending with a guest reconnecting during dialogue.

An earlier three-player crash while trading remains unconfirmed. Please report another occurrence with the trader name and number of players nearby.

## Report a bug

A forced exit can leave only startup information in `run/status.json`. Check the map and session time before sharing it.

Include the release tag, connection type, map, action, and what each player saw. For a crash, attach the crash context and matching log. If a trade was in progress, name the trader and say who had their window open. Include the content mod and version when relevant. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Rejoin and crash guidance](PLAYING-COOP.md#rejoin-and-resume)
