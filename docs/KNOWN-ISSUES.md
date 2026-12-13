# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

<a id="current-playtest-checks"></a>

## Next Steam retest

Use **rc-15f71b7** with one host and one guest. Start a fresh Public campaign in the Observatory and use a single trip to Crossroads. Enable Friendly Fire before checking player hits.

1. **Join and first jump.** Create a guest with three High Jump stacks. Check the guest's first jumps for rubberbanding. Have the host equip gear and a weapon, then move and attack. The guest should see the host's customized appearance, worn gear, held weapon, and animations.
2. **TV and melee.** Have the guest toggle a radio and TV. Wait five seconds, compare power and playback on both PCs, then toggle back. Check melee alignment, hit feedback, and Friendly Fire in both directions.
3. **Crossroads.** Have the guest unlatch and open the upstairs warehouse office door. Check that bottle impacts and breakage agree between seats. Confirm a guest-killed boar dies on both PCs and a guest-destroyed Signal Jammer stays destroyed. Compare melee NPC attack animations from both seats and record which player the NPC targets.

If a third player joins, test concurrent character creation and trader handoff. The earlier three-player trading crash remains open. A separate reconnect check can cover a guest restart, return to the same character, and **Save and Quit**. Performance and novel scripted projectile effects also still need live coverage. [Timing capture](PLAYING-COOP.md#network-timing)

The isolated Direct IP pair verified matching three-stack jumps, the warehouse office latch and door, guest TV power and clip selection, guest melee damage to the host, bottle breakage, jammer removal, boar death and a freelancer targeting the host after taking damage. The harness supplies inputs and stages positions. Use the route above to check real controls, attack feedback and separate-PC Steam play. [Regression record](MULTIPLAYER-REGRESSION.md) · [Extended scenarios from the previous handoff](https://github.com/hypnotoadtrance/silverfish-coop/blob/6f2091bf61cc318945614b921644e8c09516f336/docs/KNOWN-ISSUES.md#current-playtest-checks)

## rc-faa3d8d playtest

A two-player Steam Public session on December 12 reached character creation and joined successfully. The host saw the guest's appearance and animations. Both players confirmed inventory and trading UI, lamp activation, and container lockpicking. Host-to-guest TV power and show selection worked, as did host-to-guest radio power.

| Area | Report |
| --- | --- |
| Host avatar | The guest saw a default appearance and no worn items, held weapons, or animations from the host. |
| High Jump | The guest selected three stacks. Early jumps appeared to snap down on their own screen despite looking higher to the host. The host checkpoint retained all three stacks. The guest reported normal jumping later in the session. |
| Guest combat | Melee registered below the guest's cursor. Ordinary props and Friendly Fire lacked hit feedback. A large acid bottle moved locally and snapped back. A boar died locally and remained alive on the host until the host killed it. |
| Shared world | Guest TV activation did not reach the host. The latched upstairs Crossroads Warehouse office door opened briefly and snapped closed for the guest. The guest's attack did not sync the Signal Jammer's destruction. |
| NPC hostility | After the host attacked friendly Crossroads NPCs, they downed the host. The guest reported that those NPCs still appeared friendly from their own seat. |

Milk Bites have no direct healing effect in the stock item profile. They restore food by default. [Stock item profile](../native/guest_meal_profiles.hpp)

## Report a bug

Include the release tag, connection type, map, action, and what each player saw. For a crash, attach the crash context and matching log. If a trade was in progress, name the trader and say who had their window open. Include the content mod and version when relevant. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Rejoin and crash guidance](PLAYING-COOP.md#rejoin-and-resume)
