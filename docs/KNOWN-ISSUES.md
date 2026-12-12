# Known issues

Use the same test build on every PC. Campaigns from before **rc-ad3c9da** require a fresh co-op save. [Latest test build](RELEASES.md#latest-test-build) · [Co-op save reset](PLAYING-COOP.md#reset-co-op-campaigns)

| Area | What still needs verification |
| --- | --- |
| Steam trade crash | An earlier three-player Steam session crashed in an Unreal animation worker while players were trading. The specific actor or asset is still unknown. The current build fixes a separate barter cancellation race. |
| Steam joining and recovery | Ordinary invites and Public discovery have worked in playtests. Retest passwordless entry, concurrent character creation, and reconnecting the same character after a guest restart. |
| Combat and presentation | Compare host gear, guest damage, hurt audio, and the damage overlay on separate PCs. Compatible content-defined ammunition now shares the resident reload and Take Ammo path. Novel scripted projectile effects still need gameplay verification. |
| Shared world | Check quest progress, props in streamed rooms, and travel recovery on Steam. Use matching content packs on every PC. Custom quest formats and scripts that directly change actors have partial coverage. |
| Performance | Interaction delays, receive spikes, and visible frame pacing still need separate-PC measurements. [Timing capture](PLAYING-COOP.md#network-timing) |

<a id="current-playtest-checks"></a>

## Next Steam retest

Use **rc-faa3d8d** with one host and two guests. Start at the Observatory.

1. Join an open Public lobby and create both guest characters. Compare their names in Manage Saves after the session.
2. Have both guests approach the same trader. Check the busy message and handoff when the first guest closes the window. Check that closing a pending trade leaves both inventories correct.
3. Restart one guest, reconnect with the same character, then use **Save and Quit** and reopen the campaign. Verify the returning guest and the trader stock.
4. If the session is stable, continue into Crossroads. Compare quest progress and shared props. Try a guest reload and **Take Ammo**. Capture timing if a hitch occurs.

The current build passed 894 packaged-worker checks and one private native title startup. [Verification record](PROJECT-AUDIT.md) · [Extended scenarios from the previous handoff](https://github.com/hypnotoadtrance/silverfish-coop/blob/6f2091bf61cc318945614b921644e8c09516f336/docs/KNOWN-ISSUES.md#current-playtest-checks)

## Report a bug

Include the release tag, connection type, map, action, and what each player saw. For a crash, attach the crash context and matching log. If a trade was in progress, name the trader and say who had their window open. Include the content mod and version when relevant. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) · [Rejoin and crash guidance](PLAYING-COOP.md#rejoin-and-resume)
