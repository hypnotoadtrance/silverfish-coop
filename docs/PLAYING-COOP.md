# Playing Project Silverfish Co-op

Host via Steam Networking or Direct IP on Windows. The installed mod opens co-op from the game’s title screen. The development CLI can also start a two-player session on the stock `PlaytestMap_01`. The matched C++ stage adds supported stock campaign areas, interactions, and separate native character saves. The largest loopback party joined with one host and four guests. [Current native coverage](NATIVE-INTEGRATION.md)

## Install and open the Windows trial

Close the game on every PC in the party. Every player installs the same `Silverfish-Coop-RC-*.zip`. In Steam, choose **Manage → Browse local files** and extract the co-op ZIP into the folder containing `SilverFish.exe`. Use the same ZIP for a first install or an update. Merge its `SilverFish` folder and replace files if asked. The ZIP includes the pinned UE4SS loader and replaces its settings INI during an update. For an upgrade from a Lua build, follow the [Lua-free activation steps](../bootstrap/README.md#foreground-steam-development-package). Start Project Silverfish through Steam and choose **Multiplayer**. [Release candidates by publication date](RELEASES.md) · [Current Steam installation](../bootstrap/README.md#current-steam-installation)

Trial setup defaults to listening on all IPv4 interfaces on UDP port 7777. The host can select an interface address and port in **Host** settings. For LAN play, use the host PC's LAN address and allow inbound UDP on the chosen port. Across networks, use an address the guest can reach on that port. Use `127.0.0.1` when both players run on the same PC.

In the co-op menus, **Tab** and **Shift+Tab** cycle through enabled controls. The arrow keys move by row or column. When hosting, turn on **Require password** to include its field in navigation.

## Stage the development build

Open PowerShell in the mod repository. Use Python 3.11 or later, a Steam installation of Project Silverfish, and the extracted [UE4SS v4.0.0 release](https://github.com/UE4SS-RE/RE-UE4SS/releases/tag/v4.0.0). Point the launcher at the release folder that contains `dwmapi.dll` and `ue4ss`.

```powershell
python -m venv .venv
$sfPython = (Resolve-Path '.\.venv\Scripts\python.exe').Path
& $sfPython -m pip install -r requirements.txt

$sfWork = 'C:\Path\To\Silverfish-Coop-Work'
$sfGame = 'C:\Program Files (x86)\Steam\steamapps\common\Project Silverfish'
$sfUe4ss = 'C:\Path\To\Extracted\UE4SS_v4.0.0'
$sfCli = @('-m', 'tools.silverfish', '--work', $sfWork)
& $sfPython @sfCli stage --source $sfGame --ue4ss $sfUe4ss
```

Use a new workspace for each fresh stage. To load the game's signatures, extract `zCustomGameConfigs.zip` from the same UE4SS release and pass `--signatures` with its `Project Silverfish\UE4SS_Signatures` directory. Use the same game build and mod revision on every PC. On one Windows volume, staging can reuse a private stock cache through `--stock-cache`. The cache contains `SilverFish-Windows.ucas` at its root and can contain the stock radio tracks and TV clips under their original `SilverFish/Content` paths. Staging checks the cached files against the selected game build before creating hard links. Co-op profiles live under the workspace, and the original Steam launch continues to use the single-player save directory.

Set `$sfPython` and `$sfCli` again when opening a new terminal. The workspace path is local to each PC. On one PC both terminals can use the same stage with separate campaign and guest profiles.

## Host from the co-op title

Choose **Multiplayer** on the first screen, then **Host Game**. **New Game** opens the stock character creator. Enter an optional save name to make the campaign easier to find later, or leave it blank to identify it by location and date. If a name is already in use, **New Game** adds a number to the new campaign name and keeps the existing save. **Load Game** lists your campaigns and their last-saved times. The selected save restores its character and world. Use **Network** to select the connection method. The Direct IP form starts with the configured UDP port and listening address. Select **Require password** to enable the password field for either method. **Friendly fire** is off by default. Check it when starting or loading a campaign to allow damage attributed to another player for that hosting session. Self-inflicted damage follows the normal game rules. Up to four guests can join.

Host container pickups take effect immediately. The live campaign writes a checkpoint at normal save boundaries such as resting, Save and Quit, or a level transition. A brief connection loss reserves the guest’s character in memory. If the host game closes unexpectedly before a save, the campaign resumes at the last saved checkpoint.

The host uses the stock sleep screen at a compatible bed to advance time for the party and save the campaign. The last bed becomes the party’s rest destination. Beds that use stock sleep behavior can live in the persistent level or a streamed sublevel. Install matching content on every PC. If the saved bed’s sublevel is unavailable when the party returns, the game uses the map’s stock spawn. The host gives guests a short window to finish actions already in progress before committing rest.

Inventory drops fall from the game's stock release point. After an eligible drop settles, either player can grab and
move it. Release the item before someone tries to pick it up. The Nearby card for a shared drop shows the original
magazine or stack count. Pickup preserves the original item and its loaded ammo.

A downed teammate is marked with an exclamation point. Get close, look at them, and hold **Interact** for five seconds to revive them. Release Interact, look away, or move out of range to cancel the hold.

### Manage multiplayer saves

Open **Multiplayer → Host Game → Manage Saves** on the host PC. Select a campaign to open its details.

- **Manage Characters** lists the guest characters for that campaign. Confirm **Delete Character** to erase the selected guest's progress and remove that character from their Join list. Manage Characters refreshes and stays open.
- Steam character rows show the recorded creator’s Steam name. The profile picture appears when Steam supplies it. You can select a character while the picture loads. A returning guest’s existing characters gain that attribution after a successful Steam connection and the next campaign save. Character names already stored in the campaign keep their saved values.
- Confirm **Delete Save** to erase the campaign and its characters. The host character belongs to the campaign and is deleted with it.
- Both confirmations start on **Cancel**. Confirmed deletions are permanent. The mod keeps a deletion record to prevent older Steam Cloud backups from bringing the data back. When another PC imports a newer backup that deletes a guest character, it removes that character from its recovery checkpoint and clears the guest save files referenced only by the deleted character. Singleplayer slots are stored separately.

## Join from the co-op title

Choose **Multiplayer** and **Join by Direct IP**. Enter the host's numeric IP and UDP port, then choose **Connect**. Enter a password if the host requires one. Select a saved character or choose **New Character**. Confirm the selected character to join.

If the Join form rejects an entry, it puts focus on the field that needs correction.

The game asks you to confirm trust on a first connection or when a known host’s identity changes. Once accepted, the connection remains encrypted. The default resident co-op workspace is `%LOCALAPPDATA%\SilverfishCoop\Resident`. Each loaded host campaign has its own character list.

### Steam relay trial

1. Install the same Steam-enabled co-op ZIP on every PC and launch through Steam on accounts that can run Silverfish concurrently.
2. On the host, choose **Steam Networking** in the campaign’s **Network** settings. **Invite Only** requires a Steam invite. **Friends Only** also lets the host’s friends use **Join Game** in Steam. **Public** adds the lobby to **Public Steam Lobbies** on the Multiplayer menu and also supports **Join Game** for friends. [Steam lobby types](https://partner.steamgames.com/doc/api/ISteamMatchmaking#ELobbyType)
3. Once the campaign is ready, open the pause menu and select **Invite Steam Friends** to open the Steam overlay. If the menu changes to **Steam Friends Can Join**, friends can use **Join Game** in Steam. If it shows **Steam Invites Unavailable**, enable the overlay and try the button again. Guests can also use **Public Steam Lobbies** when the lobby is Public. After the host leaves a Public lobby, choose **Refresh** to update the list. If the host reopens the campaign, use the new Public listing or a fresh invite.
4. On the guest, accept the invite, use **Join Game**, or select a lobby from the public list. Steam starts connecting automatically. Enter the host password for a protected lobby. An open lobby goes straight to character selection. If you accept an invite for a different lobby while playing, return to the title to follow it. If Steam briefly loses lobby membership during the lookup, the mod can reopen the same lobby. Choose **Try again** if Steam needs more time.

The public list shows the mod build below each host name and marks incompatible lobbies. You can select a lobby marked **Build details pending**. The game checks its full build before opening character selection or asking for a password. Selecting an incompatible lobby explains the mismatch. **Back** from character confirmation returns focus to the selected character. **Back** from the character list leaves the selected lobby and restores the previous Public list. Select a lobby again to check that it is still available, or use **Refresh** to find newly opened lobbies. A changed host identity requires you to select the refreshed row again. If a lobby closes while you are creating a character, follow a fresh invite or refresh the Public list to find the reopened lobby. Both Steam and Direct IP require the same packaged release and compatible game files and protocol.

If the lobby closes just after you finish editing, keep the guest game open so you can [recover the finished draft](#rejoin-and-resume).

If Steam temporarily fails to open an accepted invitation, choose **Try again** on the Join via Steam page. You can reuse the original invitation until it expires. A fresh Steam invitation supersedes it.

Steam relay carries the connection without a publicly reachable UDP port. The host remains the authority for the same campaign and character roster. During play, a guest can retry the same lobby if Steam repeatedly omits the host from its member list. When the host closes or rehosts the campaign, use the new Public listing or a fresh invite. Direct IP remains available through the title menu.

The group confirms Steam joining and Public lobby discovery in its playtests. Automated tests also cover the lobby modes, Steam's Join Game callback, and skipping the password prompt for an open lobby. Verify the updated password flow and rejoining after a guest crash in the next two-PC Steam playtest. If Steam is unavailable, check the `steam-coop-status.json` file in the current game bridge for the initialization result.

If a guest returns to the main menu during a join, wait for **Multiplayer** to reappear before retrying. If the menu stays unavailable or map entry keeps stalling, check `status.json` under the latest guest `run` folder in `%LOCALAPPDATA%\SilverfishCoop\Resident\clients`. In `recent_faults`, find the latest `native_game_join_timeout` entry. Include its `diagnostic` text and say whether the host could see the guest's pawn. Headless sessions write this event to `events.jsonl` in the same folder.

### Network timing

The network worker targets a 20 Hz heartbeat on active Steam and Direct IP connections. It also checks host world changes every 50 ms. Requests and action cues can still send as soon as they are ready. Unreal applies gameplay changes on its game thread, so low frame rates can still delay when an update appears in the world.

For a Steam bandwidth playtest, enable the report on the host and guests. With three or four players, capture idle time and ordinary looting and combat in Crossroads or Depot. Before hosting or joining, run this in PowerShell.

```powershell
$sfCoopWorkspace = Join-Path $env:LOCALAPPDATA 'SilverfishCoop\Resident'
New-Item -ItemType Directory -Path $sfCoopWorkspace -Force | Out-Null
New-Item -ItemType File -Path (Join-Path $sfCoopWorkspace 'capture-steam-network') -Force | Out-Null
```

For a Depot comparison, turn on capture on the host and each guest before launching. Keep the same lobby and party size for both passes. Stand together for 30 seconds, then walk the same route and repeat the same door, container, and pickup interactions. Repeat with the party HUD switched off. Note the local clock time and time zone when each pass starts and when anyone sees a spike or a delayed action. Include whose HUD was off if the settings differed across PCs. This gives the report timestamps enough context to compare the same activity on each machine.

After leaving the session normally, attach `steam-network-report.json` from that folder to the issue and mention the map and what the party was doing when the spike occurred. Keep a copy before the next measured session replaces it. Remove `capture-steam-network` to stop collecting reports. The report counts this mod's Steam messages, including its tunnel headers. It gives average and peak rates by map and lobby size. The peak intervals include sampled heartbeat RTT, Unreal payload and snapshot byte counts, queue delays, receive polls, and tunnel messages that could not reach the local game link. Steam reports count polls that return no messages and total elapsed time in the SDK receive call, so the same interval shows how busy the SDK was. Steam relay overhead and other apps' traffic contribute separately to the Windows adapter total. The report contains no player identities, lobby IDs, addresses, or packet contents. `capture_errors` counts failed measurement reads or collector setup by source when the report is partial. An `adapters_timeout` leaves the Windows adapter reading blank for that window. Steam traffic, frame timing, and interaction samples can still be available.

To match the same interval across PCs, save each report under a distinct filename and run the comparison from a repository checkout with Python installed. Pass the report from the PC that saw the spike first. By default the command selects its highest hardware adapter receive rate among full one-second windows when available. Use `--peak wifi` or `--peak ethernet` on newer reports to select the matching adapter type from Task Manager. Use `--peak steam`, `--peak sdk`, or `--peak quic` to select a co-op traffic measurement. `--peak frame`, `--peak heartbeat`, and `--peak interaction` include short windows so the last hitch or delayed response can still be selected. Pass `--at` with a timestamp such as `2026-12-11T16:30:00-07:00` to inspect a specific moment. [Report comparison tool](../tools/compare_network_reports.py)

Each adapter type reports the busiest matching hardware interface in that window. A blank means the capture lacked a comparable sample for that type. These rates include other programs and Steam relay overhead, so compare them with the mod's Steam and QUIC counters in the same window.

```powershell
python tools/compare_network_reports.py host-report.json guest1-report.json guest2-report.json
```

Use reports from the same session and PCs with synchronized clocks. The output includes the matching map and lobby size, the overlap in milliseconds, and the original sample from each PC. Samples can start at different times, so compare the overlap before drawing conclusions. Missing measurements stay blank, and each receive rate uses the duration of that PC's sample.

For a visible hitch, you can record display pacing alongside the co-op report using the PresentMon 2.6.1 console tool. During the same session, run the following from the folder containing the executable. Increase the 60-second recording if you need more time to pass through the affected area. [Official PresentMon release](https://github.com/GameTechDev/PresentMon/releases/tag/v2.6.1)

```powershell
.\PresentMon-2.6.1-x64.exe --process_name SilverFish-Win64-Shipping.exe --v2_metrics --qpc_time_ms --no_track_input --no_console_stats --timed 60 --terminate_after_timed --output_file guest-present.csv
```

Pair each CSV with the network report from the same PC and session. Use the recorded hitch time to select the interval. The comparison reports CPU frame time, GPU busy time, and how long frames stayed on screen for each swap chain. A frame displayed across the beginning of the interval counts toward display pacing. A missing display sample stays blank. [PresentMon capture metrics](https://github.com/GameTechDev/PresentMon/blob/v2.6.1/README-ConsoleApplication.md)

```powershell
python tools/compare_network_reports.py guest-report.json host-report.json --presentmon guest-report.json guest-present.csv --at 2026-12-11T16:30:00-07:00
```

Without a recorded hitch time, select the longest-displayed frame that started during a known gameplay interval with `--peak display`. Put the affected player's report first and pair it with their CSV. The comparison prints that frame's display times and selects each peer's window containing the same on-screen start.

```powershell
python tools/compare_network_reports.py guest-report.json host-report.json --presentmon guest-report.json guest-present.csv --peak display
```

Within the same totals and peaks, the `single_datagram_*` and `bundled_datagrams_*` counters cover packets carrying one or several DATAGRAM frames without reliable streams. Compare `packet_bytes` with `payload_bytes` in the same group to see how much of the packet carries framing, ACKs, or other control data. These counters are subsets of the datagram packet totals.

The `quic_packet_mix` totals and peak intervals also group Unreal datagrams by their original payload size. The queued counts cover datagrams admitted to the outgoing relay queue, including any later eviction. The decoded counts cover complete incoming datagrams after decompression and reassembly. If a spike occurs, reports from both the host and an affected guest help compare the original packet sizes with Steam traffic and Windows adapter usage in the same interval.

The guest's `gameplay_heartbeat` summary counts each acknowledged gameplay heartbeat, reports the highest round-trip time, and counts replies above 100 ms. Its `slowest_gameplay_heartbeat_interval` includes the same window's traffic and frame timing. The summary covers gameplay replies and excludes character catalogue pings. Windows that cross a visit boundary stay in the unassigned group.

When the native timing reader is available, the same report counts slow game-thread frames and preserves network activity from the window containing the longest frame. It distinguishes time in the local command handler, the bracket up to Unreal's post-tick callback, and the title and session callback itself. Builds that include a frame histogram list the inclusive upper bound of each bucket in `frame_interval_upper_us`, followed by an overflow count in `interval_counts`. The P95 and P99 upper bounds come from the combined counts for each map and lobby size. If a percentile falls in the overflow bucket, its bound is null. Frame timings are collected in memory. Display presentation and GPU time need their own measurement.

The report can also show `resident_session_total_us`, `avatar_projection_total_us`, and `party_hud_total_us` with their call counts. The same three measurements can appear in the longest frame. Avatar projection covers remote bodies, equipment, and motion. Party HUD timing covers portraits, cards, and marker updates on the game thread. Both timings can fall inside the resident session measurement, so use them to see where that frame spent its time.

The `interaction_timing` section measures the request and reply for container opens, pickups, doors, switches, lockpicks, and combat reports. On the guest, `guest_round_trip` ends when the reply reaches the gameplay worker, before local inventory or visual updates. On the host, `host_queue_wait` measures admission to dispatch and `host_settlement` measures dispatch to the completed reply. The histogram includes each listed upper bound in microseconds, followed by one overflow bucket. The 100,000 µs boundary is the 100 ms request target. The report counts busy, refused, and incomplete requests separately. The Unix timestamp of each longest measured interval can be compared with the traffic and frame peaks. The host groups requests by action category across all guests.

On either PC, `local_bridge_queue_wait` measures how long selected stock commands waited behind other commands. `local_bridge_reply_wait` measures the time from submission to a readable game receipt, including the wait for the game thread and the worker wake-up. These tables separate container, pickup, inventory, door, switch, and lockpick work. `completed` counts stages that reached their boundary. `local_bridge_busy` counts commands deferred before joining the queue. Compare the local maxima in the same one-second timeline as the network and frame timings. Each maximum can come from a different command. Native receipts measure local processing up to the receipt. Visible animation, native input previews, and display presentation may have different timing.

The guest's `guest_wire_round_trip` groups admitted requests by their encoded size after compression. It reports snapshots separately and separates interactions whose request, reply, or both exceed 1 KiB. Each group includes timing buckets, total request and reply bytes, and incomplete request counts. Incomplete interactions account for any reply bytes received before the request ended. Use these groups to compare large interaction delays with snapshot delays and check whether both rose in the same session.

The guest's `snapshot_triggers` counts snapshots started by the regular poll, an early local update, or an early host notice. Compare these counts in the receive peaks and the matching timeline columns to see whether a spike coincided with more frequent requests or larger replies.

The report samples live QUIC counters in the same pass as Steam and adapter counters. `link_activity` includes queued and delivered Unreal payload sizes, encoded snapshot sizes, and relay queue drops. When the link is replaced, the window spanning both links has no comparable QUIC byte delta. The `interaction_replies_compressed` and `interaction_reply_bytes_saved` counters show how often the host compressed a large gameplay reply and how many application bytes it saved. The `interaction_requests_compressed` and `interaction_request_bytes_saved` counters report the same measurements for gameplay requests from the guest. The `loot_motion_*` counters measure the separate stream for falling and carried loot. They include the mod's motion headers and exclude the enclosing QUIC and Steam headers. The separate `steam_activity` counts sends the Steam SDK rejected, full receive batches, and times the receive loop reached its drain limit. `mean_steam_receive_queue_us` measures time from the SDK's local receive timestamp to the worker reading the message. The SDK queue counters include the number sampled and the number waiting longer than 5, 10, and 20 ms. These values measure local queueing after Steam receives a message. [Steam networking clock](https://partner.steamgames.com/doc/api/ISteamNetworkingUtils#GetLocalTimestamp) The `by_peer` counts at each peak show whether traffic came from one peer or several. Peer numbers are assigned in order of first measured traffic and are local to that report. If the first 16 slots fill, later peers contribute to `other`. Use the Steam message totals for accepted send and receive bytes. Intervals crossing a map, visit, or party-size change appear in the unassigned group.

The `quic_packet_mix` section counts QUIC packets and bytes in both directions for acknowledgments, other control packets, stream data, datagrams, and packets carrying both stream data and datagrams. The `*_frame_bytes` counters show the contribution of each kind of datagram, including compact Unreal datagrams, Unreal fragments, avatar poses, falling or carried loot, dropped item poses, and heartbeat messages. These counts include the mod's frame header. The `game_packets_compressed` and `game_fragments_saved_by_compression` counters describe Unreal packets as they enter the relay queue. The reliable stream counters measure stream payload bytes in both directions. Outbound bytes are broken down into snapshots, gameplay requests and replies, and session messages. The retransmission counters are a subset of those outbound bytes. Compare the QUIC packet breakdown with the Steam message totals at each peak. Use the peak's Unix timestamps in milliseconds to line up reports from both PCs with the adapter spike.

The `peak_sdk_receive_interval` records the busiest sampled interval at the SDK receive boundary. Compare its `steam_activity.sdk_receive_bytes` with `received_bytes` in the same interval to see how many bytes passed the tunnel's checks. `receive_unforwarded_bytes` counts bytes that passed those checks whose local route could not receive them. The SDK count covers data drained from the co-op channel during the interval, including messages discarded before validation. It excludes Steam relay headers and other adapter traffic.

Starting with `rc-21092d5`, reports count messages and bytes discarded at each boundary in the same peak interval. `sdk_receive_filtered_*` covers positive-size messages the SDK binding could not hand to the tunnel. `receive_filtered_size_*`, `receive_filtered_peer_*`, `receive_filtered_header_*`, and `receive_filtered_lobby_*` cover the tunnel's size, allowed peer, header, and lobby checks. Use `receive_unforwarded_*` to track failures after a message passed those checks. A later failure forwarding a queued message can appear in a different interval from its receipt. The timeline records these byte counts beside the SDK and accepted co-op totals for each window. Compare `sdk_receive_queue_over_20ms` with `sdk_receive_queue_samples` to see how often the worker read a message more than 20 ms after the SDK received it. The `receive_drain_budget_hits` column counts when the worker reached its drain limit. A missing reading stays blank.

The `peak_adapter_receive_interval` keeps the busiest hardware adapter's receive window alongside the Steam SDK, accepted co-op, QUIC, and game-thread measurements. `adapter_activity` gives the combined bytes from hardware interfaces that had valid readings at both ends of the window, plus the busiest interface's receive bytes. Adapter totals include relay overhead and other programs' traffic. Compare `busiest_receive_bytes`, `steam_activity.sdk_receive_bytes`, and `received_bytes` in that same interval. The report includes aggregate counts only. [Windows interface counters](https://learn.microsoft.com/en-us/windows/win32/api/netioapi/ns-netioapi-mib_if_row2)

The timeline also measures the work done in each pass of the co-op Steam relay. `relay_lobby_work_ns` covers callbacks and lobby maintenance. `relay_receive_work_ns` includes reading SDK messages and copying them into the worker. `relay_forward_work_ns` covers tunnel checks and handing accepted packets to the local socket. The three values are elapsed totals in nanoseconds for that sample window. `relay_turns_over_5ms` counts passes where those phases together took more than 5 ms. These readings exclude waits between passes. Compare them with the SDK queue age and heartbeat round trip in the same window to locate a delay.

The host's `snapshot_journal_deltas_encoded` and guest's `snapshot_journal_deltas_decoded` count snapshot replies carrying a journal patch. The host's `snapshot_journal_delta_encoded_bytes` measures those entire encoded replies, including any other gameplay changes they carried.

The guest's `slowest_guest_wire_intervals` keeps the sample in which the slowest completed reply in each size class arrived. Each includes the encoded request and reply sizes, their round trip, and the available traffic and frame readings for that window. If a reply took longer than the window, also inspect the preceding intervals. Match timestamps on the host and guest to see which end saw large game packets, queue delays, or a slow frame.

The `sample_timeline` keeps up to 7,200 recent intervals. Read each row in the order listed in `columns`. Match overlapping Unix timestamps from each PC to compare accepted Steam traffic, SDK and adapter reads, QUIC traffic, the longest game-thread frame, and gameplay heartbeat timing. The timeline also includes sampled mod work on that frame and counts of delayed QUIC timers and relay queue entries. For shared actions, the guest columns count received replies and replies above 100 ms and show the longest round trip in that interval. On the host, the columns show the maximum dispatch wait and the maximum time to complete a dispatched request. Compare those measurements with the heartbeat and frame timing for overlapping windows. Host maxima can describe different requests when more than one guest is active. Compare `keepalive_probes_queued` with `gameplay_heartbeat_replies` on the guest during a stable visit. The same window shows replies over 100 ms, pulses replaced before sending, and expired relay frames. A reply can cross a sampling boundary. Unreal packet counts include totals and counts over 1 KiB for the queued and decoded packets. An unavailable reading is null. In long captures, `omitted_intervals` counts earlier rows removed from the timeline. The detailed peaks and totals include those earlier measurements.

Each timeline row also includes sent and received Unreal frame bytes, snapshot bytes, acknowledgment-only QUIC packet bytes, and reliable stream payload bytes. Unreal frame bytes include the mod's datagram headers. The outgoing snapshot and interaction retransmission columns are part of the sent stream bytes. Compare the same timestamp across PCs to see which types of traffic rose even when only one PC recorded a peak. The link counters report frames discarded after a game route closes separately from congestion evictions and queue expiry. These columns measure different layers, so their values can overlap.

`dispatch_us` measures the whole pre-tick dispatch bracket on the longest frame. `bridge_command_us` covers command execution in that bracket, and `placed_respawn_probe_us` is the part spent reading stock pickup respawns. The probe time is included in the command time. `title_hook_us` comes from the post-tick phase. The corresponding `bridge_command_total_us` and `placed_respawn_probe_total_us` columns add the work over all captured frames in the interval. Compare these readings with `engine_bracket_us`, guest round trips, and the traffic columns from the same interval.

If a Steam message counter fails, the report keeps other sources for that interval. `steam_covered_seconds` is the time used for the accepted message totals and average rates. If a later read recovers, `steam_traffic_across_gaps` records the bytes and elapsed time across the missing intervals. Those bytes cannot be assigned to a particular timeline row or one-second peak. `capture_errors` counts the failed reads by source.

### Steam Cloud backups

When a hosted session ends, the mod archives its latest committed checkpoint under `%LOCALAPPDATA%\SilverFish\Saved\SaveGames\SilverfishCoopCloud`. The backup includes the world, host and guest characters, and the campaign’s private host identity so returning guests can use their existing characters. Keep the backup files within the host’s Steam account. Steam Auto-Cloud uploads these files on exit and downloads them on launch when Steam Cloud is enabled for Project Silverfish. The mod reads downloaded backups when you open the Host campaign picker. The same Steam account and a compatible mod build are required on the other PC.

Use **Multiplayer → Host Game → Load Game** on the other PC. The mod restores missing campaigns and newer revisions. An equal or older revision leaves the local campaign in place. Live multiplayer saves keep their own storage and Singleplayer continues to use the original save slots. Guests keep their progress with the host’s campaign.

### Reset co-op campaigns

Follow these steps on the host PC when a release explicitly requires a fresh campaign. Moving these folders out of AppData clears the host's co-op campaign list. The old campaigns and their characters remain in the folders you moved.

1. Close Project Silverfish. If Steam Cloud is enabled for the game, wait for the current sync to finish and turn it off in the game's Steam properties before moving the folders.
2. In File Explorer, open `%LOCALAPPDATA%\SilverfishCoop\Resident`. Move the `campaigns` folder to a backup location outside AppData. If you configured a different co-op workspace, use that workspace's `campaigns` folder.
3. If present, move only `%LOCALAPPDATA%\SilverFish\Saved\SaveGames\SilverfishCoopCloud` to the backup location. Leave the parent `SaveGames` folder and its singleplayer saves in place. Keep Steam Cloud off while you start fresh if your Steam account still has backups from incompatible builds, since those could be downloaded and imported again.
4. Launch the updated game and choose **Multiplayer → Host → New Game**. Guests can create characters when they join the new campaign.

## Host and join from the development CLI

On the host, bind to the host machine's LAN address and choose the UDP port the guest will use. Replace the example address with the address of your host.

```powershell
& $sfPython @sfCli host --campaign expedition --bind 192.168.1.25 --port 7777
```

For two processes on one PC, omit `--bind` to use `127.0.0.1`. On separate PCs, the guest needs to reach the chosen UDP endpoint. The host's firewall may need to allow that port. Across networks, the chosen endpoint may also require router configuration. Only the launcher port carries remote traffic. Unreal connects to the launcher over loopback.

In a second host terminal, confirm that the campaign reports `state: hosting`. Issue one invitation per guest.

```powershell
& $sfPython @sfCli status --campaign expedition
& $sfPython @sfCli invite --campaign expedition --name 'Guest' --character 'Scout'
```

Share the returned `invite_file` privately. It carries the guest credential and the certificate used to authenticate the host. Use `invite --address <reachable-host-address>` when the guest uses a different address from the bind address. The invitation's endpoint uses the port from the running host.

On the guest PC, use the invitation in a dedicated terminal. The guest profile name is local. The invitation holds the default character.

```powershell
$sfInvite = 'C:\Path\To\Received.invite.json'
& $sfPython @sfCli join --profile scout --invite $sfInvite
```

To select or create another character owned by the same guest, use the catalog before launching the guest game. Pass the chosen character ID with `join --character <id>`.

```powershell
& $sfPython @sfCli characters --invite $sfInvite
& $sfPython @sfCli create-character --invite $sfInvite --name 'Pathfinder'
```

Check guest status from another terminal. A ready gameplay session reports `state: connected`, `link_connected: true`, and `game.state: connected` on the guest. In windowed play, use the ordinary game controls to move. Use `--headless` on both launch commands for unattended diagnostics.

## Rejoin and resume

If character creation was interrupted after you finished editing, keep the guest game open and reconnect to the same campaign over the same connection type. Select **Retry Character Creation** to submit the draft or confirm the character the host already saved. The title highlights that character when the host confirms it. Closing the guest game clears any unconfirmed draft.

If a Steam lobby lookup times out, return to the Public list or accept a fresh invite. Starting with `rc-992539c`, an unanswered lobby request stops blocking new attempts after 24 seconds.

If Steam closes the lobby while the host is still playing, the mod tries to publish a replacement with the same access settings. Guests can find a replacement Public lobby or accept a fresh invite and choose their existing character.

If a running guest loses Steam lobby membership and the same lobby is still available, the mod can rejoin it in place and keep the existing game connection. If the guest unexpectedly reaches the title while the host keeps playing, the mod tries to reconnect them to the same character. After three distinct returns within 90 seconds in the same map visit, or about 90 seconds without recovering, the guest can rejoin from **Multiplayer**. A confirmed closure of the Steam relay returns an active guest to **Multiplayer** as soon as the game releases the session. An eligible invite accepted during the interruption remains available at title. During a first join, three accepted attempts that return to title also reopen **Multiplayer**, including when the destination never finishes loading.

If the Steam lobby confirms that the host has left, the guest releases that lobby. Accept a fresh invite or select the new Public lobby after the host reopens the campaign.

If the host reaches the title unexpectedly and the co-op menu offers **Resume Last Save**, select it to reopen the campaign with the previous host settings. If the first attempt fails, stalls, or is cancelled during startup, the shortcut can reappear once the game returns to the title and releases the campaign. A Windows file lock also keeps the shortcut available so you can retry the same checkpoint. Direct IP guests can use the same address and port. Steam opens a new lobby with the previous access settings. Guests can accept a fresh invite while returning to the menu, or find the new Public lobby, then choose their saved character. If the game closes or the shortcut is unavailable, relaunch if needed, then choose **Host Game** and **Load Game**. Changes after the last save may be lost.

Leave both games running during a brief network interruption. The guest retries automatically. The host reserves the character for 90 seconds. The reserved pawn still counts for party travel and other active-player checks. Reconnecting within that window restores control of the same pawn if Unreal still has the connection. If the guest cannot reconnect for about 90 seconds after detecting the lost link, the game returns to the co-op menu so they can join again when the host is available.

If the guest game closes unexpectedly, reopen co-op and select the same character. You can open the character list while the host still sees the old gameplay connection. Joining waits for the host to detect the lost link, retain the character's inventory, and confirm Unreal has cleared the old connection. The returning guest joins close to the host with the available character state. Local automation reports `state: waiting_for_host` and `wait_reason: native_runtime_retiring` while Unreal clears the old seat.

In the resident trial, use **Load Game** to reopen the same save and have the guest select the same character. The host resumes in its saved zone. For development CLI sessions, reuse the invitation and native flags, and keep the campaign's `save` directory together with its stock save generations.

The invitation fingerprint covers the game build, co-op runtime, and mod release. A legacy Lua stage also includes its scripts. After both PCs update to the same mod revision, the host can run `action --campaign expedition refresh-invite --target GUEST_ID` to refresh the existing invitation. The guest and selected character IDs stay the same.

After an unexpected return to title, open the role's `run/status.json` inside the co-op workspace. For a bug report, copy `recent_faults` along with your mod build and what you were doing. Those entries record worker names, exception types, and code locations. The host uses `campaigns/<campaign>/run`, and guests use `clients/<profile>/run`.

If Steam closes the host's lobby while the campaign is still running, the mod can publish a replacement. Use a fresh Steam invite or the new Public listing, then choose the same character.

If the game closes to desktop, copy the newest report folder from `%LOCALAPPDATA%\SilverFish\Saved\Crashes` before relaunching. Include its `CrashContext.runtime-xml` and `UEMinidump.dmp`, the matching log under `Saved\Logs` if present, and `SilverFish\Binaries\Win64\ue4ss\UE4SS.log` from the game installation if its timestamp matches the session. Include the mod build, map, number of connected players, and the actions in progress. For trading, note which NPCs had open menus and whether anyone had just changed equipment.

Use the guest's `stop` action to close that guest instance. Use the host's `checkpoint` and `stop` actions for a saved shutdown.

## Party HUD

The party HUD shows the other connected characters in the top-left corner. Each row shows the character name, a face preview, and current health. A yellow triangle and name appear over visible teammates more than five metres away. The name has a dark shadow to stay readable over bright scenery.

Choose **Multiplayer Options** in the Pause menu’s main action list to change the HUD size or toggle the HUD, party list, portraits, names, health bars, and world markers. These settings apply to your own screen for the current game run.

## Leave through the stock Pause menu

In a connected co-op guest session, use **Quit to Menu** and confirm. The host saves that character before the guest returns to a fresh co-op title. The host keeps playing. If the connection drops while the Pause menu is still available, **Quit to Menu** ends the local session and returns to title. Rejoining then uses the state available on the host.

To end the shared session as host, use **Save and Quit** when the stock game enables it. If that button is disabled, choose **Quit to Menu** and confirm. Either action saves the host and connected guest characters before returning everyone to the co-op title.

In sessions opened from the in-game co-op title, automation can use `action --profile NAME leave-session` for an acknowledged guest save and departure, or `action --campaign NAME leave-session` to save and end the host's session. A successful response reports the checkpoint revision. Watch the role's status for `state: stopped` and a `stop_reason` of `guest_left` or `host_session_ended`.

## Content compatibility

Install matching content mods on every machine. Co-op discovers compatible content from the loaded game, including when it lives in another mounted package. Content authors can use these built-in paths without editing the co-op mod.

- **Quests.** Use the stock quest row and active journal. A compatible bounty board can supply a complete live offer under a unique quest ID. Stock progress flags, ordinary backpack deposits, and stock cash, XP, and item rewards use the shared contract path. Follow-ups can come from compatible loaded quest tables. Isolated tests covered a mounted quest with two follow-ups, including one that reused a stock quest ID.
- **Items and interactables.** Derive from a supported stock Blueprint and keep its stock interaction functions. Co-op uses the exact cooked class for items and the loaded actor for placed interactables. A Blueprint that adds a new gameplay effect can use a shared adapter for that effect across all assets that use it.
- **Melee weapons.** Inherit the stock melee primary and contact functions. Use the stock melee animation Blueprint's hit notification and stock attack rows so the guest can share each contact. Crowbars and shovels use their tool interactions.
- **Streamed pickups.** Qualified pickups use the parent map, streamed level, and exact actor identity. The co-op campaign records which copy was collected. Isolated tests covered stock timed replenishment, a scripted quest bag, and shared cash in streamed levels. Test custom pickup callbacks with both players.
- **Ordinary containers.** The experimental path resolves data-only children of supported stock crates and cabinets through their inherited Blueprint functions. Keep the stock loot spawners and place the actor in the map or a streamed sublevel. In an isolated Direct IP trial, a host-spawned stock Toolbox and Small Cabinet kept their original loot after the guest reloaded the streamed level. Custom placements still need live playtesting.
- **Maps and exits.** Use the stock player and save classes and provide a working spawn or arrival marker. Stock overlap exits and transition doors supply the destination World package and entrance tag. Every player needs the destination in their local Asset Registry. Stock melee and NPC barter use the admitted world package, including packages under a content mod mount.

For a compatibility report, include the content mod and version, the map or quest ID, and the first step where the host and guest diverged. Use `--fixtures` only in a dedicated playtest campaign. [Compatibility and verified scenarios](KNOWN-ISSUES.md#compatibility-with-game-updates-and-content-mods)

## Optional stock campaign mode

Use the [native build instructions](../native/README.md) for a matched UE4SS runtime and C++ add-on. Stage both DLLs on each PC with `--cpp-runtime` and `--cpp-addon` in a separate workspace. This example starts an authored-map session on the matched stage.

```powershell
$sfCrossRoads = '/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P'
& $sfPython @sfCli host --campaign crossings --bind 192.168.1.25 --port 7777 --native-events --native-guest --native-zones --native-zone-walls --start-zone $sfCrossRoads
```

Use the same invitation workflow and the campaign name `crossings`. The invitation carries the host's native travel, wall, and supported interaction settings. Keep the native feature flags for subsequent launches and omit the initial `--start-zone` when resuming after travel.

On a matched C++ stage, `menu` opens a staged copy of the stock title. On the host, run `& $sfPython @sfCli menu --campaign expedition --port 7777` and choose **Multiplayer** and **Host**. The host can also supply `--bind` for a LAN session. On a guest PC, run `& $sfPython @sfCli menu --profile scout --invite $sfInvite` and choose **Multiplayer** and **Join**. The selected campaign or guest profile comes from the command line in this development path. [In-game integration](IN-GAME-INTEGRATION.md)

Invitations from a current matched native stage also enable the guest's stock inventory, primary, and reload controls. For an older invitation, refresh it from the updated host or use the explicit guest flags below.

| Option | Scope |
| --- | --- |
| `--native-start-preset wanderer` | Starts a fresh stock Wanderer campaign at the Observatory using Mercy rules. Add `--native-world-seed N` for a fixed initial seed from 1 to 999999. Omit `--start-zone` and the extraction switches when creating this preset. Omit the preset and seed when resuming. |
| `--native-difficulty Respawn_WtPenalty` or `--native-difficulty Decimation` | Selects stock extraction rules when creating a Wanderer campaign. Both enable owner-only backpack drops. `Respawn_WtPenalty` allows five retained items and enables stock loot replenishment. `Decimation` sets the retention limit to zero and disables replenishment. The campaign restores the chosen rules on restart. |
| `--native-expanded-zones` | Opts into the wider catalog of exact authored routes. Use it with `--native-zones` on a current matched stage. Supported routes still enforce host authority and the 15-meter party check. |
| `--max-guests N` | Accepts one to four guests on the native guest and zone scopes. The default is one guest. Loopback testing covered four guests at once. |
| `--native-guest-regen` | Enables the qualified stock passive regeneration path for a detached guest save. Use on a current matched native stage. |
| `--native-guest-mre` | Enables guest use of stock MREs, Canned Peaches, Canned Beans, and Brown Mushroom. Use the item from the game's Backpack context menu. Local guest actions `native-guest-mre`, `native-guest-canned-peaches`, `native-guest-canned-beans`, and `native-guest-brown-mushroom` accept the backpack item's `--target GUID`. |
| `--native-guest-held-fire` | Enables experimental hold and release for the standard SMG on a current matched native stage. The invitation enables the matching guest control. |
| `--native-authored-enemy-loot` | Enables shared stock shotgun-shell loot for the qualified CQC encounters. Look at the shell stack and press Interact. Automation can inspect nearby item actors in `game.native_world_loot_items` and use `native-enemy-loot-claim --target GUID` with the GUID shown in `gameplay.native_enemy_loot_rolls`. |
| `--native-extraction-keep N` | Starts a separate fresh authored native campaign with stock extraction mode and `N` retained inventory rows. Add `--native-extraction-backpacks` and optionally `--native-extraction-lose-slot`. The host save retains those settings, so omit these switches when resuming. |
| `--native-shop-view` | Enables the stock trade screen for guests at qualified cash merchants. On a staged native build, join with `--native-guest-inventory-view` to give the guest screen its isolated backpack. |
| Guest `--native-guest-inventory-view` | Enables the stock backpack on a matched native stage. Use its normal controls to equip, use, split, merge, or drop items. |
| Guest `--native-guest-primary-input --native-guest-reload-input` | Enables qualified stock primary and reload controls explicitly. The standard firearm path handles one shot per press. Dead Bridge also has a scoped Old Pipe equip and primary path. |

In the supported stock wipe picker, Page Up and Page Down move the selection, Space toggles an entire row, and Home twice submits the selection. An empty selection is allowed. Backpack recovery uses the local action shown below.

At a qualified stock container, press Interact to open it. Look at an item inside and press Interact to take it. The same item disappears for everyone when the host commits the pickup. Supported player drops appear on the ground and use the same Interact control. Nearby physical pickups appear in `game.native_world_loot_items`. When the host visits a container from an older co-op save, the mod restores its item positions from the container's stock spawn points and keeps the original roll.

When the host enables stock loot replenishment, the game can expire temporary container records during its daily update. A container can refill after the party returns to the level. The mod clears the previous roll and captures one new shared roll the next time someone opens it. Permanent containers keep their saved state.

Use Interact at the existing rest-site box to open your private stash. As a guest, select an item under **Stash** to withdraw it or under **Backpack** to deposit it. The item moves as a whole stack. The host's combined-stash setting determines whether your own items follow you between rest sites.

At a supported cash merchant, use Interact to open the stock shop. Buy offers or sell backpack items through the stock controls. The displayed price covers the whole item or stack. Items sold to the merchant appear under Buy Back.

At the Observatory workbench, equip your Hazard Suit and bring a Computer Board. Use Interact to review the supported recipe and Interact again to exchange the Board for one Electron Scrap.

The Scientist's cash counter offers the stock camera through the guest's stock shop screen. Buying one adds a separate camera to the guest's inventory. Equip it from the stock backpack, then select its quick slot.

At ShopKeep, use Interact at the reception and choose the cash-shop response to open the stock shop screen.

At Borough, ask Mama about trade. Near her trade post, a guest can run `native-borough-mama-trade --target COPPER_WIRE_GUID` to exchange one owned Copper Wire for an exact stock stack of 25 armor-piercing rounds. The trade requires that guest's own conversation and Copper Wire.

At Borough's board, use Interact to open the stock bounty board. Choose a contract and use the stock Accept or Turn In button.

At the Observatory Castaway, guests can use Interact to open the stock story dialogue. Use Up and Down to select a response, then press Interact to confirm it. Each guest has a separate conversation.

At the Stone Maze station, face the station and press Interact to review the exact blank tape offered from your backpack. Press Interact again to exchange it. Back at the Scientist's board, select Stone Maze Readings and use the same review and confirmation sequence.

## Machine-readable controls

Use the title profile to read available actions and the current `handoff_generation`. The installed stock entry uses the `bootstrap` profile. Start or cancel against that exact generation.

```powershell
& $sfPython @sfCli status --title-profile bootstrap
& $sfPython @sfCli title-select --title-profile bootstrap --role host --handoff-generation $sfTitleGeneration
& $sfPython @sfCli title-cancel --title-profile bootstrap --handoff-generation $sfTitleGeneration
& $sfPython @sfCli events --title-profile bootstrap --tail 20
```

A local selection uses the configured Host or Join settings. The acceptance response identifies the attempt. Track the same attempt through `ready` or `stopped`, then read the selected campaign or guest profile for gameplay. A starting attempt also publishes its generation under `attempt.generation` for cancellation. Private invitation data stays out of title status and events.

The native guest backpack also supports `native-inventory-sort` with an `--operation-id`. Look for `gameplay.native_inventory_sort_capability` equal to 1 on the connected guest. The action returns the verified row count and either `sorted` or `already_sorted`. Request a new `native-inventory-list` page to read the resulting order.

The shared crate roll appears under `gameplay.native_loot_rolls` for the current map. Use the selected row's exact `guid` and crate key as `GUID@CRATE` with `native-loot-claim --target`. Supply an `--operation-id` of 32 lowercase hexadecimal characters and reuse it for the same action on retry. A stock cash claim returns `native_loot_claim.wallet_credit` with `amount`, `before`, and `after`. Read `gameplay.shared_wallet` for the current balance, including later changes.

Run the commands below on the PC with the targeted launcher. Use `--campaign` for the host and `--profile` for the guest.

```powershell
& $sfPython @sfCli status --campaign expedition
& $sfPython @sfCli status --profile scout
& $sfPython @sfCli events --campaign expedition --tail 20
& $sfPython @sfCli action --campaign expedition checkpoint
& $sfPython @sfCli action --profile scout drop-link
& $sfPython @sfCli action --profile scout reconnect
& $sfPython @sfCli action --profile scout stop
& $sfPython @sfCli action --campaign expedition stop
```

- `status` reports the launcher state, `link_connected`, and an Unreal snapshot under `game`. Check `active`, `stale`, and both connection layers before acting. On the guest, check `gameplay_fresh` before treating the host's replicated party state as current. `game.pawns` includes positions and health where measurable. A `null` health value indicates an unavailable or shared stock field.
- `game.native_loose_pickups` reports nearby level items with their stock class, location, and pickup target. Use Interact or pass the reported target to `native-loose-pickup-claim --target`. The host settles the transfer in memory. It reaches disk at the next campaign save.
- `gameplay.native_stock_enemy_loot` lists nearby shared enemy drops by item GUID. `game.native_world_loot_items` shows the physical actors present in the local world. Use the stock Interact action or `native-stock-enemy-loot-claim --target GUID`. The host checks reach and sight and returns the same receipt if the original operation ID is replayed.
- `game.native_downed_markers` reports the visible markers in the current zone epoch, keyed by character ID. `game.player_local_input` reports the exact local pawn's verified input mappings and stock inventory state.
- `game.native_zone_regroup` on the host identifies the nearest blocked exit and lists each out-of-range character's role, name, and distance in meters.
- `events` returns an object with an `events` array. Use `generation` to distinguish launcher runs, `time_unix` for event time, and `command_id` where provided to match a result to its action.
- `routes --campaign expedition` or `routes --profile scout` lists the current map's cooked exits by exact actor, entrance, destination, and arrival marker. The response includes the current `zone_epoch` and leaves the route list empty if the session view is stale or disconnected. Check the expanded-zones host setting, the stock door's requirements, and the live party-distance report before crossing.
- `action` replies include an `id` and `ok` when the controller replies. Failed commands also return an error and a nonzero exit status. A missing response may mean the action was already applied. For receipt-backed transactions, retry with the same 32-character lowercase hex `--operation-id` and identical arguments. Inspect the current state before retrying other mutations.
- `drop-link` suspends automatic retries until the guest requests `reconnect`. Use it to test the 90-second reservation. Actions remain scoped to the local launcher through its workspace.

For a bounded movement test, use `action --profile scout walk --x 0 --y 1 --milliseconds 300`, then read the guest and host pawn positions again.
Add `--continuous` to supply stock movement input on each available game frame. The command uses the same world direction and duration bounds.

The authored campaign supports local reads for the current native scope. Use the quoted item IDs and the live position for any subsequent interaction.

```powershell
& $sfPython @sfCli action --profile scout native-inventory-list
& $sfPython @sfCli action --profile scout native-quest-list --target stock
& $sfPython @sfCli action --profile scout native-bounty-board-list
& $sfPython @sfCli action --profile scout native-wire-quest-preflight
& $sfPython @sfCli action --profile scout native-finite-shop-list
& $sfPython @sfCli action --profile scout native-loot-inspect
```

Inventory and quest listings expose `next_offset`. To page the guest inventory, pass the offset in `--target`. The host version of `native-inventory-list` uses `--target` for the enrolled role and `--amount` for the offset. For stock quests, use a target such as `stock@8`. For a confirmed merchant quote, use `native-finite-shop-buy --target GUID@PRICE` or `native-finite-shop-sell --target GUID@PRICE`. Use `native-finite-shop-sale-quote --target GUID` before confirming a sale. During a qualified stock wipe, use `native-wipe-items` and `keep --keep GUID=1` for whole-row selection. The owner's `gameplay.native_backpacks` lists exact recovery IDs and death positions for `native-wipe-recover --target BACKPACK_ID`.

For a private rest-site stash, read the stock box IDs from the host's `game.native_stash_sites`. While within reach of the box, use `native-stash-list --target STASH_ID` to list the requesting character's items. To page the list, pass `--target "STASH_ID|OFFSET"`. Use `native-stash-move --target "STASH_ID|deposit|ITEM_GUID"` or `native-stash-move --target "STASH_ID|withdraw|ITEM_GUID"` to move the entire stock row. Supply an `--operation-id` to safely retry the same transfer after an interrupted connection. The host's combined-stash setting applies to each character separately.

Shared drops cover the campaign maps supported by native co-op. The host can Ctrl-click a shareable item in the stock backpack or choose **Drop** from its context menu. The backpack refreshes after the drop is committed. A nearby party member can look at the drop and press Interact to collect it. The mod reads drop eligibility from the loaded item class and inventory row. A Blueprint from a content mod can use this path when it inherits the supported stock item behavior. Install the same content mods on every seat. A drop keeps the full stack or the weapon's loaded magazine, along with the item's original identity.

`gameplay.native_guest_stack_drops` lists shared drops in the current zone. Use `native-host-stack-drop --target 'GUID|COUNT'` on the host or `native-guest-stack-drop --target 'GUID|COUNT'` on a guest, reading the GUID and quantity from the corresponding backpack listing. Use `GUID|1` for the Light Pistol. A nearby guest can collect a drop with `native-guest-stack-reclaim --target DROP_ID`. The host can use `native-host-stack-reclaim --target DROP_ID`. A successful pickup records the recipient as `claimed_by` and preserves the original dropper as `owner`.

At the Observatory workbench, `native-crafting-bench-preflight` returns the guest's eligible `board_guid`. Use `native-crafting-bench --target GUID` to exchange that Board. The receipt's `receive.guid` identifies the resulting stack and `receive.quantity` is the amount added by the exchange.

For a guest ammo split with an explicit count, use `native-inventory-split --target 'GUID|AMOUNT|EXPECTED'`. Read `EXPECTED` from the selected backpack row's current quantity. A successful split returns the original GUID, the new GUID, and both quantities. Reuse the same operation ID to look up that committed result after reconnect. The current split scope covers ordinary 9 mm Ball, .45 Ball, and 12 Gauge Buckshot.

At Borough's Copper Stop board, `native-wire-quest-preflight` reports the current step and checks for the interacting player's or host's exact Copper Wire. Use `native-quest-start --target Clt_Wire` and `native-quest-turnin --target Clt_Wire` within the board's stock interaction range. Eligible guests who are offline receive their queued personal rewards when they return to the campaign.

For Missing Contact, accept the contract at the Black Market board and have the host dig up and collect the sealed package in CrossRoads. To give it to a guest, stand within three meters of them in CrossRoads or Black Market and open the host's Journal. Choose **Give the sealed package**, select the recipient, then choose **Give package**. The recipient redeems it with Interact at the Black Market board.

For scripted handoff, use `native-missing-contact-handoff --target CHARACTER_ID` from the host's local controls. The guest can check custody with `native-missing-contact-preflight` and redeem with `native-quest-turnin --target Note_Farmhouse` at the Black Market board.

Within reach of the Borough or Scientist board, `native-bounty-board-list` shows the actual offers the host qualifies for. Pass `next_offset` as `--target` to read the next page. The `co_op` field identifies the supported contracts.

Within reach of the Observatory Castaway, use `native-dialogue-open --target castaway`. The response returns the stock row, choices, and a confirmation token. Use `native-dialogue-choose --target TOKEN@ORDINAL` with an ordinal from that response. Read the next response for its current token and available choices.

Use `native-dialogue-open --target mosby` at the Scientist to explore Mosby's stock topics. Once the party has asked about anomalies and drill data, his dialogue can issue Stone Maze Readings for the host campaign. Each guest keeps their own conversation and the party shares the unlocked topics.

Collect the Scientist's authored blank data tape and take it to the Stone Maze download station. Use `native-mosby-tape-preflight --target BLANK_GUID` to inspect the stock offer, then `native-mosby-tape-convert --target BLANK_GUID` to exchange it for the exact filled tape. At the Scientist board, `native-mosby-readings-preflight` confirms the owned tape and `native-quest-turnin --target Clt_Tape_StoneMaze_01` redeems it.

For Pump Room, take a blank data tape to the Utility Tunnels download station. Use Interact twice to review and confirm the conversion. Black Market offers `Clt_EatherPumpTape` at 8 host XP. The guest who owns the filled tape can redeem it there through stock Interact.

Black Market offers `Jmr_Lake` at zero host XP. Accept it at the board, travel together to Lake, and destroy the authored jammer with stock weapons. Return to Black Market and redeem the shared contract through Interact.

At Borough's board, use the stock controls to select Copper Stop, Find a Computer Board, or Dead Bridge Turret Photos when offered. Use the Scientist's board to turn in Find a Computer Board as the player carrying it.

The Dead Bridge photography contract unlocks on Borough's board at 4 host XP. Equip a stock camera and center a turret before pressing primary input. Either player can take either photo. For scripted actions, use `native-turret-photo-capture --target turret-13` or `--target turret-15` while framing the matching turret. The host verifies the shot in the game and records each turret once. Return to Borough and use `native-quest-turnin --target Photo_DB_Turrets` for the shared cash and personal XP.

The raw run directories are `campaigns/<campaign>/run` and `clients/<profile>/run` under the chosen workspace. Keep their credentials, invitation files, saves, and generated stage outside commits. The CLI emits telemetry without requiring tools to read the invitation contents.
