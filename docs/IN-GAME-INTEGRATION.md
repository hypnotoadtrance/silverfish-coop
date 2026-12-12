# In-game co-op integration

The Windows Steam package adds co-op to the stock title and runs in the existing game process. The native add-ons implement the game-thread integration. An embedded Python worker coordinates the session and handles networking and persistence. [Install and update](../bootstrap/README.md#current-steam-installation) · [Latest test build](RELEASES.md#latest-test-build)

## Title, party, and saves

- **Host and Join** share admission, campaign identity, and character ownership across Steam Networking and Direct IP. A campaign can be started through the stock character creator or restored from the co-op save selector. [Play guide](PLAYING-COOP.md) · [Title and save routing](DESIGN.md#steam-title-and-save-routing)
- **Co-op pause and party controls** use the stock pause surface. The session can keep running while a player uses its controls. Multiplayer Options expose the local party display settings. [Party HUD design](DESIGN.md#party-hud-and-menu-review)
- **Private campaign saves** route each character to its own scope and preserve the player's shared game settings. Save and Quit drains outstanding personal reports before the checkpoint. The title exposes campaign and character deletion through Manage Saves. [Save rules](DESIGN.md#locked-rules)

## Current boundary

The acting seat runs stock gameplay and reports the result. The host settles contested shared outcomes and owns campaign persistence. Commands and readbacks cross a bounded process-local bridge. Legacy fixtures can use the raw file bridge. [Gameplay path audit](DESIGN.md#gameplay-path-audit) · [Native bridge](../native/local_bridge.cpp)

Checkpoints and guest identity writes share a serialized worker. The campaign exposes its last committed revision while the worker writes. The save writer checks the same size limits as the title before rotating either generation. [Campaign store](../tools/silverfish/campaign.py) · [Checkpoint regressions](../tests/test_campaign.py)

Pending inventory and combat results preserve action dependencies. An unrelated blocked report can yield during retry backoff. A barter window that closes before submission cancels the exchange. An already submitted trade can recover its original receipt. [Personal report queue](../tools/silverfish/native_inventory_layout.py) · [Guest barter](../tools/silverfish/native_resident_barter_guest.py)

## Verification

The current candidate's checks distinguish packaged worker tests, an isolated title launch, and separate-PC gameplay. Use the known issues list for the next playtest. [Native verification](NATIVE-INTEGRATION.md) · [Next Steam retest](KNOWN-ISSUES.md#current-playtest-checks)

Earlier reports, test commands, and milestone notes remain available at the commit used to build `rc-faa3d8d`. [Archived integration history](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/IN-GAME-INTEGRATION.md)
