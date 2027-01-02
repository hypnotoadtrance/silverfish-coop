# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

<a id="current-playtest-checks"></a>

## Retest on rc-a30bbd9

Start a private co-op campaign with the same build on both PCs. The highest-value checks involve timing that differs over Steam.

1. Have the guest reload, then collect two stacks of the same ammo in quick succession. Check the reserve increase, travel and compare counts again.
2. Unlatch the upstairs office in the Crossroads warehouse and immediately open the door. Both players should see it stay open. Close and relock it.
3. Watch a teammate stop aiming a rifle while walking or crouching. Reverse a binocular lift, then lower the binoculars while standing up from a crouch. Report a disappearing gun or a gap between hands and lenses.

Use a disposable campaign to check **Lost to the Zone**. [Local regression results](MULTIPLAYER-REGRESSION.md)

| Area | What to check |
| --- | --- |
| Party wipe | Trade loot, choose different items to keep, then have the host press Continue first. If the guest button reactivates, record both selections. |
| Inventory | Open a buried package and check for the reward before closing the backpack. |
| World | Break a playing TV and radio. Check sound and interaction on both sides. Try an Insomnia bed as host and drag travel consumables onto the player card. |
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
