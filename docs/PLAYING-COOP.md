# Playing Project Silverfish Co-op

Use the Windows Steam version of Project Silverfish and the same co-op release candidate on every PC. Start with the latest download and check its release notes for supported game files, save compatibility, and open playtest items. [Downloads](RELEASES.md#latest-test-build) · [Known issues](KNOWN-ISSUES.md)

## Install and open the Windows trial

1. Close the game. In Steam, open **Project Silverfish → Manage → Browse local files**.
2. Download `Silverfish-Coop-RC-*.zip` and merge its `SilverFish` folder into the game folder next to `SilverFish.exe`. Replace bundled files when prompted. The ZIP includes the UE4SS loader and its settings.
3. If upgrading from an older Lua installation, disable the obsolete co-op modules and move the obsolete startup descriptors before launching. [Upgrade steps](../bootstrap/README.md#update-an-older-installation)
4. Launch through Steam and choose **Multiplayer**. If the menu shows **Update Available**, open its GitHub link to download the newer ZIP.

**Tab** and **Shift+Tab** cycle through enabled menu controls. The arrow keys move by row or column.

## Host from the co-op title

Choose **Multiplayer → Host Game**. **New Game** opens the stock character creator. Give the campaign a name or let the game name it from its location and date. **Load Game** restores the selected multiplayer campaign.

Choose **Steam Networking** or **Direct IP** in the network row. If you choose Steam, the row shows the lobby access level. Turn **Password** on to require a password in either mode. **Friendly Fire** is off by default.

The host saves the campaign when the party rests, changes levels or uses **Save and Quit**. Before rest or travel, the game waits for connected players to finish picking up or dropping items. If it stays in the current area, let everyone finish looting and try again. After an unexpected exit, the host can load the last committed checkpoint. [Recovery steps](#rejoin-and-resume)

### Manage multiplayer saves

On the host PC, open **Multiplayer → Host Game → Manage Saves** and choose a campaign.

- **Manage Characters → Delete Character** removes one guest character from that campaign.
- **Delete Save** removes the campaign, including the host and guest characters.

Both actions show the save name and timestamp, with **Cancel** selected first. Check the creator before deleting a character. Confirmed deletions are permanent. The host’s co-op workspace and the game’s singleplayer save slots are separate.

## Join from the co-op title

For **Direct IP**, choose **Join by Direct IP**, enter the host’s numeric address and UDP port, and select **Connect**. Review the trust prompt when connecting for the first time or when a known host’s identity changes. Enter a password if requested, then select a saved character or choose **New Character**.

The default Direct IP port is UDP **7777**. On a LAN, use the host’s LAN address. Across networks, the guest needs a reachable address and port. The host may need an inbound firewall rule and router port forwarding. On one PC, use `127.0.0.1`.

### Steam relay trial

Launch through Steam on accounts that can run the game concurrently. The host chooses **Steam Networking** and one of three access levels.

| Access | How guests join |
| --- | --- |
| Invite Only | Accept a Steam invitation from the host. |
| Friends Only | Accept an invitation or use **Join Game** from the host’s Steam friends entry. |
| Public | Use **Public Steam Lobbies**, accept an invitation, or use **Join Game** as a friend of the host. |

After the world loads, the host can open the pause menu and choose **Invite Steam Friends**. If the overlay is unavailable, check whether it is enabled for Project Silverfish. Steam relay play uses Steam to carry the connection without manual port forwarding.

The Public lobby list shows the advertised build and flags incompatibilities. Selecting a lobby checks the full build before character selection. Passwordless lobbies go directly to the saved character list. After the host rehosts, refresh the Public list or use a fresh invitation. [Current separate-PC checks](KNOWN-ISSUES.md#current-playtest-checks)

## Party HUD

The upper-left party HUD shows teammates’ names, portraits and health. **DOWN** appears beside the name of a teammate who needs reviving. A yellow triangle marks teammates more than five metres away. Near the screen edge or roster, the name can hide while the triangle stays visible.

Choose **Multiplayer Options** in the pause menu to adjust the HUD size and toggle its elements.

To revive a downed teammate, face them within 2.5 metres and hold **Interact** (default **F**) for five seconds. A gold **REVIVING** bar fills below your reticle. Releasing the key, leaving range or looking away cancels the hold. The bar works with the party roster hidden.

## Leave through the stock Pause menu

As a guest, choose **Quit to Menu** and confirm. On a connected session, the host saves your character and keeps playing.

As host, choose **Save and Quit** when available. If it is disabled, confirm **Quit to Menu**. Co-op saves the campaign before returning the group to the title.

## Rejoin and resume

- For a brief interruption, keep both games open. The guest retries automatically and the host reserves the character for 90 seconds.
- If the guest returns to the title or restarts, rejoin the same campaign and select the same saved character. If Steam closed the old lobby, use a fresh invite or a refreshed Public listing.
- If you finished editing a character and the connection dropped before confirmation, keep the guest game open. Reconnect to the same campaign over the same connection type and choose **Retry Character Creation** if offered.
- If the host reaches the title unexpectedly, choose **Resume Last Save** if offered. You can also reopen the campaign through **Load Game**. Guests should rejoin after the host is ready.

For a failed join or unexpected title return, include the relevant `recent_faults` entry from `run/status.json`. The default workspace is `%LOCALAPPDATA%\SilverfishCoop\Resident`. Host reports are under `campaigns/<campaign>/run`, and guest reports are under `clients/<profile>/run`.

For a crash, keep the newest folder under `%LOCALAPPDATA%\SilverFish\Saved\Crashes` and the matching game log if available. Include the release tag, connection type, map, lobby size, and what was happening. For a trading crash, name the trader and say who had the trade window open. Review attached logs before posting. [Open an issue](https://github.com/hypnotoadtrance/silverfish-coop/issues/new)

### Steam Cloud backups

When a hosted session ends, the mod archives the latest committed checkpoint under `%LOCALAPPDATA%\SilverFish\Saved\SaveGames\SilverfishCoopCloud`. If Steam Cloud is enabled for the game, Steam can sync it across PCs using the same Steam account.

On the other PC, choose **Multiplayer → Host Game → Load Game** with a compatible mod build. The mod imports missing campaigns and newer revisions. Keep these backups private because they include the campaign’s host identity.

### Reset co-op campaigns

Follow these steps on the host PC when a release requires a fresh campaign.

1. Close the game. If Steam Cloud is enabled, wait for it to finish syncing and turn it off in Steam before moving the folders.
2. Move the `campaigns` folder from `%LOCALAPPDATA%\SilverfishCoop\Resident` to a backup outside AppData. If you configured a different workspace, use that workspace’s `campaigns` folder.
3. If present, move `SilverfishCoopCloud` from `%LOCALAPPDATA%\SilverFish\Saved\SaveGames` to the backup as well. Keep the parent `SaveGames` folder. Keep Steam Cloud off while starting fresh if it can still download incompatible backups.
4. Launch the updated game and choose **Multiplayer → Host Game → New Game**.

## Content compatibility

Install the same content mods on every PC. Co-op can discover quests, items, maps, and interactables that use supported stock structures and Blueprint behavior. Custom scripts and novel projectile effects can need additional integration.

For a compatibility report, include the content mod and version, the map or quest, and the first action where the host and guest diverged. [Compatibility checks](KNOWN-ISSUES.md) · [Integration status](IN-GAME-INTEGRATION.md)

## Network timing

For a Steam bandwidth report, enable capture on the host and each guest before the session. Run this in PowerShell.

```powershell
$sfCoopWorkspace = Join-Path $env:LOCALAPPDATA 'SilverfishCoop\Resident'
New-Item -ItemType Directory -Path $sfCoopWorkspace -Force | Out-Null
New-Item -ItemType File -Path (Join-Path $sfCoopWorkspace 'capture-steam-network') -Force | Out-Null
```

Keep the lobby and party size consistent. Capture some idle time, then repeat the same route and interactions. Note the affected player, map, local clock time, and time zone whenever a hitch or spike occurs.

Leave the session normally and collect `steam-network-report.json` from the co-op workspace on each PC. Copy each report before the next capture replaces it. Remove `capture-steam-network` to stop collecting reports.

Compare reports from the same session in a repository checkout. Put the report from the affected PC first. Use `--at` with a timestamp and time zone to select a specific moment. [Report comparison tool](../tools/compare_network_reports.py)

```powershell
python tools/compare_network_reports.py host-report.json guest1-report.json guest2-report.json
```

For a visible hitch, also capture the game process in PresentMon during the same session. Match the CSV to the network report from the same PC. [PresentMon capture and counter reference](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/PLAYING-COOP.md#network-timing)

## Development and testing

### Stage the development build

Use private replicas and copied saves for live tests. See the native build and staging guides for the pinned Windows dependencies, stock content cache, and private startup configuration. [Native build guide](../native/README.md) · [Private replicas](../bootstrap/README.md#private-native-only-replicas) · [CLI staging commands](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/PLAYING-COOP.md#stage-the-development-build)

### Host and join from the development CLI

Use the development CLI on a matched private stage. Keep invitation files private. [Host and join command reference](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/PLAYING-COOP.md#host-and-join-from-the-development-cli)

### Optional stock campaign mode

Use the matched C++ runtime and add-on for stock map testing. [Native build guide](../native/README.md) · [Stock campaign command reference](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/PLAYING-COOP.md#optional-stock-campaign-mode)

### Machine-readable controls

On the PC running the isolated session, use `status` and `events` for observations and `action` for supported operations. Check whether the session view is current before acting. For receipt-backed operations, retry with the same operation ID and arguments. [Control and scenario reference](https://github.com/hypnotoadtrance/silverfish-coop/blob/faa3d8db7efcacb66a7518781ad429b7cd720229/docs/PLAYING-COOP.md#machine-readable-controls)
