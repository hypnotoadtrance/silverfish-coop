# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

<a id="current-playtest-checks"></a>

## rc-15f71b7 playtest

A fresh two-player campaign confirmed that both players could see each other's appearance and gear. The guest could also unlatch and open the upstairs Crossroads warehouse office door. Host kills and host-broken acid bottles appeared on the guest's screen.

| Priority | Still open |
| --- | --- |
| Session blocker | **Lost to the Zone** can stall after both players select items and press Continue. The last session required a forced exit. |
| Guest combat | With Friendly Fire enabled, the guest saw hit effects but the host took no damage from the guest's knife or gun. Guest-killed Crossroads robots and the guest-destroyed Signal Jammer remained active on the host. |
| NPC hostility | Observatory residents became hostile after a host-thrown object hit an NPC. The guest did not see the same response. |
| Physics and effects | The guest could hit office acid bottles without breaking them. A propane canister destroyed in midair by the host disappeared silently for the guest. |
| Appearance | Scrolling from lockpick to gun could leave a floating lockpick. |

## Next checks

Use normal controls and keep track of which player performed each action. Check the guest's first jumps with three High Jump stacks, guest radio and TV activation, melee alignment, and a guest-killed boar. Test the wipe last on a disposable campaign. Note which Continue buttons stay disabled and how many items each player chose.

A three-player trading crash, concurrent character creation, and rejoining after a guest restart still need coverage. [Regression record](MULTIPLAYER-REGRESSION.md) · [Timing capture](PLAYING-COOP.md#network-timing)

## Report a bug

A forced exit can leave only startup information in `run/status.json`. Check the map and session time before sharing it.

Include the release tag, connection type, map, action, and what each player saw. For a crash, attach the crash context and matching log. If a trade was in progress, name the trader and say who had their window open. Include the content mod and version when relevant. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Rejoin and crash guidance](PLAYING-COOP.md#rejoin-and-resume)
