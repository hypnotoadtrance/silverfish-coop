# Multiplayer regression record

## December 12, 2026

**[rc-a844d04](https://github.com/hypnotoadtrance/silverfish-coop/releases/tag/v20261213.25653.0-rc.ga844d04)** on Windows. Both game instances use isolated user folders and disposable profiles. Tests use Direct IP on loopback. The Steam tests exercise an adapter and simulated sessions without a second Steam account.

All 2,526 checks across 175 modules passed. The packaged worker ran 2,432 checks with the offline snapshot extension. The other 94 ran in the checkout because they use developer scripts, process and installation fixtures, or separate Steam and datagram test libraries. Counts group whole modules by their primary subject. They measure automated coverage. The last column records separate observations from running two game instances.

| Area | Modules | Checks | Paired observations and remaining risks |
| --- | ---: | ---: | --- |
| Admission and title | 11 | 212 | Fresh host creation and guest join worked. Public discovery, invitations and reconnect after a Steam client crash need two accounts. |
| Saves and travel | 11 | 200 | Validated the primary checkpoint, resume selection, guest identity and appearance, scoped save checksum and unchanged singleplayer saves. Exercise cross-map travel, interrupted rejoin and restored guest slots on a retained campaign. |
| Items and economy | 34 | 598 | Includes loot, stack and gear changes, trading, consumables and shared cash. The stock Milk Bites profile restores food and has zero healing. |
| Install and maintenance | 15 | 205 | Checked clean install, obsolete descriptor rejection, isolated startup and restoration of both replicas. |
| Transport | 11 | 327 | Connected two native seats. Datagram, snapshot and simulated Steam message libraries loaded. Loopback cannot establish internet latency. |
| Combat and hazards | 13 | 219 | Both runs matched guest damage, death after two hits, and the remaining inventory count on both seats. Check Crossroads wildlife and faction hostility separately. |
| Party and player | 23 | 232 | Guest component checks matched host face, eyes, clothing and held rig. Keep high jump, party wipe and voice on the multiplayer checklist. |
| Missions and dialogue | 42 | 345 | Includes contract discovery, placement, journal, reputation and rewards. Crossroads jammer destruction needs a separate observation. |
| World and time | 15 | 188 | Guest changed and restored the Dock radio and circuit. Both seats agreed. Check the office latch, TV playback and physics separately. |

### What the recordings establish

Two combat runs and a separate appearance run used this candidate's gameplay code with [recording and encounter controls](VIDEO-REVIEW.md) added just for the test. The modes, multiplayer, host and new campaign screens showed amber buttons on a dark panel. The controls retained their labels at 640 × 480. The connection status and character picker led into stock character creation. The party strip stayed clear of tutorial prompts and the area banner. In the separate appearance run the guest saw the host's red crest, glowing eyes, armor and held gear at 39–43 seconds. The second combat recording showed the host's view of the worker at 60.4 seconds and both views of the warehouse at 64 seconds. The staged camera could not establish precise corpse or dropped prop alignment.

In each combat run, the worker started at 120 health. Host and guest agreed on 34.95 after the first input and death after the second. A second read confirmed death after two seconds. Both inventory counts went from eight to six. The input fixture supplies the item and stages the contact. It cannot establish free aim or real network latency.

### How to repeat the automated checks

Use the development checkout for the full suite. Run the [isolated pair](VIDEO-REVIEW.md) separately. For a ZIP run, pass the release SHA-256, full commit ID and offline snapshot extension to `tests.verify_packaged_worker`. This selection keeps the developer-only modules in the source run.

```powershell
$sourceOnly = @('test_native_game_datagram', 'test_native_steam_messages',
    'test_bootstrap_coordinator', 'test_compare_network_reports', 'test_runtime')
$modules = Get-ChildItem tests -Filter 'test_*.py' | Where-Object BaseName -NotIn $sourceOnly |
    ForEach-Object { 'tests.' + $_.BaseName }
python -B -m tests.verify_packaged_worker --sha256 $sha256 --revision $revision --snapshot-test-shim $shim $archive $modules
```

The five source modules cover developer utilities, stock staging, child processes and the two native network fixtures. Check the final summary for skipped tests. The source run needs the three offline native extension modules on `PYTHONPATH` and `SILVERFISH_TEST_STEAM_DLL` pointing to the test adapter.

### Separate PC checks

* Use a fresh Steam lobby for identity, portraits, invitations, join latency, reconnect, voice and a third player trading. These require additional accounts and independent audio devices.
* Exercise the [Crossroads route](KNOWN-ISSUES.md#current-playtest-checks). The scripted pair covers a Dock worker and two controls. A boar, latched office door, jammer, Friendly Fire, and modded content have different interactions. Their field reports remain open.
* Run through a transition, a rest and Save and Quit. Reopen the save and inspect all guest slots. The scoped checkpoint check only reads the new campaign and cannot prove a complete multi-map replay.

A test that cannot start, find a target or observe the result is inconclusive. Keep the last successful step and the first disagreement. Recheck the affected path after a change. Recordings are silent and sampled independently of game frames.

See [known issues](KNOWN-ISSUES.md) for the compact group playtest route.
