# Project Silverfish Co-op

> [!IMPORTANT]
> **Early development preview.** Release candidates are for testing and bug reports. Wait for a stable release for regular play. Expect incomplete gameplay coverage and changes between builds.

**AI disclosure.** Much of this mod was made with AI, including OpenAI Codex. Human maintainers direct the work, playtest builds together, and use that feedback to guide development. As the maintainers understand it, Project Silverfish developer Siris Pendrake opposes generative AI. If you want to respect that position, we encourage you to skip this mod.

Anyone can use, modify, fork, or redistribute the original mod code for any purpose. Third-party components keep their own terms. [BSD Zero Clause License](LICENSE)

An unofficial mod for the **Windows Steam version of Project Silverfish**. Play a campaign together over Steam Networking or Direct IP. The co-op menu opens from the game’s title screen and stores multiplayer campaigns separately from singleplayer saves.

[Download the latest test build](docs/RELEASES.md#latest-test-build) · [Player guide](docs/PLAYING-COOP.md) · [Known issues](docs/KNOWN-ISSUES.md)

![Four co-op guests gather at the Observatory gate](docs/screenshots/observatory-party.png)

*The host’s view of four guests in a staged Direct IP session.*

<a id="install-or-update"></a>

## Install and play

1. Close the game. Everyone in the party needs the same `Silverfish-Coop-RC-*.zip`, a compatible Steam game build, and matching content mods. [Download and release notes](docs/RELEASES.md#latest-test-build)
2. In Steam, choose **Manage → Browse local files**. If you use other mods, [back up the shared loader and settings](bootstrap/README.md#current-steam-installation) before replacing files.
3. Extract the ZIP and merge its `SilverFish` folder into the folder containing `SilverFish.exe`. Replace bundled files when prompted. [Check an older installation](bootstrap/README.md#update-an-older-installation) before launching.
4. Launch through Steam and choose **Multiplayer**. Hosts can create or load a campaign and choose **Steam Networking** or **Direct IP**. Guests can accept an invite, use the Public lobby list, or enter the host’s Direct IP address. [Host, join, and recover a session](docs/PLAYING-COOP.md) · [Remove co-op](bootstrap/README.md#remove-co-op)

## What you can playtest

- **Campaigns and characters.** Create a character using the stock editor, resume a campaign with the same character, and manage multiplayer saves on the host PC.
- **Party HUD.** See teammates’ names, portraits, health, and world markers. Adjust it under **Multiplayer Options** in the pause menu.
- **Co-op gameplay.** Share supported world interactions, loot, merchants, quests, and travel. Downed teammates can be revived. Coverage varies by map, actor, and item.

The screenshots show the mod in staged sessions. The three-player Steam trading crash, separate-PC performance, and custom scripted effects still need playtesting. [Current playtest checklist](docs/KNOWN-ISSUES.md#current-playtest-checks) · [Screenshots](docs/screenshots)

## Report an issue or contribute

For a bug report, include the release tag, connection type, map, steps to reproduce, and what each player saw. Keep passwords, private invitation files, and saves out of public reports. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new)

[Contributing](CONTRIBUTING.md) · [Co-op design](docs/DESIGN.md) · [Integration status](docs/IN-GAME-INTEGRATION.md) · [Build and release](docs/RELEASING.md)
