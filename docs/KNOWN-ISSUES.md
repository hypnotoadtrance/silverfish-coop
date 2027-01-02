# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

<a id="current-playtest-checks"></a>

## Retest on rc-add5742

Use the same build on each PC. A guest previously saw the Lone Wolf Saloon shop close without delivering ammo. The private Direct IP pair now passes a split purchase there. Please check both inputs over Steam.

1. Have the guest middle-click an ammo stack and buy two rounds. Repeat through **Buy**. After each confirmation, check that the window stays open and both players see one charge. Reopen the shop and check the remaining stock and backpack.
2. While the guest is shopping, have a second player try the same counter. Look for the busy message. Try again after the guest closes the shop.
3. Rest, reconnect and verify the guest kept exactly the rounds purchased. Report the ammo name, quantity, input method, balance and number of players if anything differs.

Use a disposable campaign to check **Lost to the Zone**. [Local regression results](MULTIPLAYER-REGRESSION.md)

| Area | What to check |
| --- | --- |
| Party wipe | Trade loot, choose different items to keep, then have the host press Continue first. If the guest button reactivates, record both selections. |
| Inventory | Open a buried package and check for the reward before closing the backpack. |
| World | Try an Insomnia bed as host and drag travel consumables onto the player card. |
| Presentation | Compare aim, lean, downed posture, eating, flashlight direction and the overhead marker while panning. Watch for a steep rifle angle during aim entry or a second flashlight after cycling items. |

## Still open

- Check rapid pickups of matching ammo followed by immediate rest or travel. The combined amount should survive a rejoin.
- Both players lost TV playback and interaction in a local test, but only the shooter saw the broken glass. Check radio destruction too.
- Watch for a wrist gap while a teammate lowers binoculars and stands from a crouch.
- Check guest feedback for harvesting, Stim Pills and the Hunger card. Record the stats before and after use.
- A guest reported a missing flame, a mannequin repeatedly standing up and a dead robot still speaking. Check locked-door sounds and enemy explosion warnings on both screens.
- Compare arrival direction after travel and retry the River Dock ending with a guest reconnecting during dialogue.

An earlier three-player crash while trading remains unconfirmed. Please report another occurrence with the trader name and number of players nearby.

## Report a bug

A forced exit can leave only startup information in `run/status.json`. Check the map and session time before sharing it.

Include the release tag, connection type, map, action, and what each player saw. For a crash, attach the crash context and matching log. If a trade was in progress, name the trader and say who had their window open. Include the content mod and version when relevant. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Rejoin and crash guidance](PLAYING-COOP.md#rejoin-and-resume)
