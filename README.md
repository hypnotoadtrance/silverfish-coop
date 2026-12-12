# Project Silverfish Co-op

> [!IMPORTANT]
> **Proof of concept in heavy development.** Use release candidates only if you plan to test and report bugs. For regular play, wait for a stable release. Expect incomplete features and changes between builds.
>
> If you find a bug, [open a GitHub issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new) with the release tag, map, reproduction steps, and what each player saw. Maintainers can assign reproducible reports to coding agents for investigation and draft pull requests.

**AI disclosure.** Much of this mod was made with AI, including OpenAI Codex. Human maintainers direct the work, playtest builds together, and use that feedback to guide development. As the mod maintainers understand it, Project Silverfish developer Siris Pendrake opposes generative AI. If you want to respect that position, we encourage you to skip this mod.

Anyone is free to use, modify, fork, and redistribute the original mod code for any purpose. Third-party components retain their own terms. [BSD Zero Clause License](LICENSE)

An unofficial UE4SS mod that adds co-op via Steam invites or Direct IP to the Windows Steam version of Project Silverfish. Open **Multiplayer** from the game’s title screen to host a campaign or join a friend. The mod runs in the existing Steam installation and keeps multiplayer campaigns separate from singleplayer saves.

[Download the latest test build](docs/RELEASES.md#latest-test-build) · [Known Issues](docs/KNOWN-ISSUES.md) · [Player guide](docs/PLAYING-COOP.md) · [18-rule design](docs/DESIGN.md) · [Contribute with a coding agent](CONTRIBUTING.md) · [Build and publish a release](docs/RELEASING.md)

![Four co-op guests gathered in front of the Observatory gate](docs/screenshots/observatory-party.png)

*Four guests with stock characters in a staged Direct IP session, photographed by the host.*

## Install or update

1. Close Project Silverfish on every PC in the party.
2. Check the features and test coverage in the release notes. Download **Silverfish-Coop-RC-*.zip**. Everyone needs the same ZIP and a compatible Steam game build. [Release candidates by publication date](docs/RELEASES.md)
3. In Steam, right-click **Project Silverfish** and choose **Manage → Browse local files**. The game folder contains `SilverFish.exe`.
4. Extract the ZIP and merge its `SilverFish` folder into the game folder. Replace existing bundled files when prompted. This also updates the included UE4SS loader and its settings.
   If you are upgrading from a Lua build to a Lua-free candidate, follow the extra activation steps before launch. [Lua-free upgrade instructions](bootstrap/README.md#foreground-steam-development-package)
5. Launch from Steam and select **Multiplayer**. Use these same steps for future updates.

The first time you open **Multiplayer** after launch, the mod checks GitHub in the background. **Update Available** appears when a newer release is confirmed. Open its release page to download the ZIP.

**Host.** Choose **Host**, then **New Game** to use the stock character creator or **Load Game** to resume a co-op campaign. In **Network**, choose Steam Networking or Direct IP. Direct IP uses a UDP port that defaults to **7777**. Either mode can use **Require password**.

**Join.** Choose **Join by Direct IP** and enter the host’s IP address, port, and password if enabled. Review the trust prompt on the first connection or after a host identity change. Choose a saved character for that campaign or create a new one. Character lists belong to each host campaign.

**Steam networking.** Every player launches the game through Steam. When hosting via Steam, choose **Invite Only**, **Friends Only**, or **Public**. The host can select **Invite Steam Friends** from the pause menu in any of these modes. Friends can also use Steam’s **Join Game** in Friends Only and Public lobbies. The public lobby browser shows the host’s mod version and flags incompatible builds. [Steam setup and playtest coverage](docs/PLAYING-COOP.md#steam-relay-trial)

For LAN play, use the host’s LAN address. For internet play, the guest needs a route to the host’s UDP port. This may require a host firewall exception and router port forwarding. Co-op saves default to `%LOCALAPPDATA%\SilverfishCoop\Resident`. The mod can back up host campaigns through Steam Cloud. Keep a local copy of important campaigns before changing builds. [Co-op backups](docs/PLAYING-COOP.md#steam-cloud-backups)

Development builds can break compatibility with older co-op campaigns. When a release requires a fresh campaign, its notes identify the affected builds and explain how to reset co-op saves. [Co-op save reset](docs/PLAYING-COOP.md#reset-co-op-campaigns)

## Screenshots

These menus were captured in an isolated game running a capture build based on `rc-4e3a112`. The campaign, Steam lobbies, and update notice use sample data. [Source at capture](https://github.com/hypnotoadtrance/silverfish-coop/commit/4e3a1121169af3adc6ca4099b77a0b41cf3349af)

| Title menu | Multiplayer |
| --- | --- |
| ![The title screen opens with Singleplayer, Multiplayer, and Quit](docs/screenshots/title-menu.png) | ![The Multiplayer menu offers Host Game, Join by Direct IP, and Public Steam Lobbies](docs/screenshots/multiplayer-menu.png) |

| New co-op campaign | Host networking |
| --- | --- |
| ![The New Game form has controls for the campaign name, network, password, and friendly fire](docs/screenshots/host-campaign.png) | ![Host Networking offers Direct IP and Steam Networking](docs/screenshots/host-network.png) |

| Join by Direct IP | Public Steam Lobbies |
| --- | --- |
| ![Direct IP form with a local test address and UDP port](docs/screenshots/direct-ip.png) | ![Public Steam Lobbies shows the advertised build beneath each lobby name and marks incompatible builds](docs/screenshots/steam-public-lobbies.png) |

| Manage Saves | Delete confirmation |
| --- | --- |
| ![Manage Saves lists the campaign and the date of its last save](docs/screenshots/manage-saves.png) | ![Delete Character asks for confirmation and warns that deletion is permanent](docs/screenshots/delete-character.png) |

**Cancel** returns to Multiplayer while a join is in progress.

| Joining a Steam lobby | Character selection after joining an open lobby |
| --- | --- |
| ![The Steam join screen shows connection status and a focused Cancel button](docs/screenshots/join-cancel.png) | ![The character picker shows a saved character, New Character, and Back after selecting a passwordless Public lobby](docs/screenshots/join-character.png) |

When a newer build is available, the Multiplayer menu offers a link to its GitHub release.

![The Co-op Update notice offers Open on GitHub and Back](docs/screenshots/update-notice.png)

### Party HUD and Multiplayer Options

Captured in isolated Direct IP sessions. The roster shows Juniper at the Observatory, and the pause menu shows **Multiplayer Options** alongside the stock actions. [Party HUD controls](docs/PLAYING-COOP.md#party-hud)

| Party roster and teammate marker ([rc-0a42684](https://github.com/hypnotoadtrance/silverfish-coop/commit/0a42684d2043e15c6a942a4e7be7affb15886f24)) | Multiplayer Options in the pause menu ([rc-1f9c0be](https://github.com/hypnotoadtrance/silverfish-coop/commit/1f9c0be234153ddb0426c0cee3b602ce96f7bde3)) |
| --- | --- |
| ![Teammate name, portrait, and health at the top left, with a marker above the teammate outdoors](docs/screenshots/observatory-party-hud.png) | ![The stock pause menu beside an amber panel with party HUD controls](docs/screenshots/party-hud-options.png) |

In another `rc-fdbfb02` session, Mira’s view in Depot shows the other four connected players.

![A five-player Depot game with four teammate names, portraits, and health bars on the guest’s HUD](docs/screenshots/depot-five-seat-roster.png)

![Four co-op guests at the Observatory](docs/screenshots/observatory-party-angle.png)

## What the mod covers

| Area | Current scope |
| --- | --- |
| Sessions | In-game Steam and Direct IP hosting, optional passwords, encrypted transport, and hot join. Direct IP recovery preserves the character after a short interruption. One host and up to four guests have connected in loopback tests. Most gameplay checks use two players. |
| Party HUD | A local roster shows connected teammates' names, portraits, and health. Yellow world markers appear beyond five metres. **Escape → Multiplayer Options** adjusts the size and individual elements. |
| Saves and characters | Co-op campaigns store the host’s world and each player’s character, inventory, and stash. New players can use the stock character creator and rejoin the same campaign with an existing character. Singleplayer has its own save scope. |
| Shared world | Players roll supported container loot locally. The host settles shared pickups and drops and keeps door state, party money, campaign flags, and travel in sync. Covered zone exits enforce the host-only and party-distance rules. Verified traps and hazards use host-side damage and each player's health is reported separately. |
| Campaign gameplay | Supported paths cover downing, revives, party wipes, stock backpack and stash actions, merchant transactions, and selected NPC conversations and quest objectives. Observatory and Scientist counters, Sewer Thing barter, and qualified ordinary NPC barter use host-owned stock. Exact coverage varies by map and interaction. |
| Test and automation controls | Local commands expose session and gameplay status, events, and supported actions as JSON. They support human playtest operators and AI-assisted testing. |

[Verified native scenarios](docs/NATIVE-INTEGRATION.md) · [Current integration and known gaps](docs/IN-GAME-INTEGRATION.md) · [Machine-readable controls](docs/PLAYING-COOP.md#machine-readable-controls)

## Limitations and known issues

See the [Known Issues backlog](docs/KNOWN-ISSUES.md) for open reports, the [Steam retest route](docs/KNOWN-ISSUES.md#current-playtest-checks) for the next grouped session, and the [stabilization audit](docs/PROJECT-AUDIT.md) for the current evidence and completion criteria.

- **Campaign coverage.** Co-op is still in development. Some quests and dialogue triggers, faction updates, inventory actions, NPC behaviors, map exits, and scripted events lack complete multiplayer coverage.
- **Visual and physical state.** Muted tests have covered guest-carried physics props, red flares, boar ragdoll dragging, and selected enemies and anomalies. Coverage varies by actor, weapon, item, and map. Release notes list the checks for each ZIP.
- **Responsiveness.** Some interactions wait for the host to commit a change. Earlier Steam playtests reported interaction delay and Crossroads stutter. Both players reported smooth play on `rc-4152687`. Live Steam traffic and interaction timing with a larger party still need measurement.
- **Networking.** Steam joining and Public lobby discovery work in the group's playtests. Automated tests cover skipping the password field for open lobbies and retrying Public search after leaving the list. Verify the updated password flow and rejoining after a guest crash on two Steam accounts. Direct IP depends on the guest being able to reach the host.
- **Compatibility.** Each ZIP targets a qualified Windows Steam build and includes a pinned UE4SS version. Co-op reads live quest data and discovers items, bounty boards, doors, and exits that use supported stock behavior. Shared item paths can resolve Blueprints from other mounted packages, and stock-style boards can work in visible streamed sublevels. Install the same content mods on every machine. Custom quest scripts and new interaction behavior may need additional integration. A game update or another UE4SS mod can introduce conflicts. Very long installation paths can prevent a bundled Windows DLL from loading.

When [reporting a problem](https://github.com/hypnotoadtrance/silverfish-coop/issues/new), include the release tag, map, steps to reproduce, what each player expected and saw, and whether the connection was LAN or internet. Keep passwords, private invitation files, and save data out of issue reports.

## Development

Use the [development setup in the player guide](docs/PLAYING-COOP.md#stage-the-development-build), the [native build guide](native/README.md), and the [release workflow](docs/RELEASING.md). Run focused tests for incremental changes and save the full suite for major releases. Keep game files, extracted assets, saves, credentials, and build outputs out of Git. Compiled ZIPs are attached to tagged GitHub releases.
