# Inspect both sides of a Silverfish playtest

The private Direct IP test records two offscreen game viewports with their HUDs and places them on the same clock. The MP4 has the host on the left and the guest on the right. Use it for visual regressions, including guest appearance, menus and the sequence of a join. Keep performance runs unrecorded.

## Paired review checklist

Start each cycle with a reported failure and a concrete outcome for each player. Record the base revision and fixture options. Reuse earlier evidence only when the inputs and relevant code match.

| Run | Starting state and action | Evidence to compare |
| --- | --- | --- |
| Crossroads | Fresh `--crossroads --robot` pair, then `--wipe --guest-first --review-video` | Match the two ammo grants and retired actors, both friendly-fire hits, jammer, office latch, TV channel, music box, broken glass, hostility, worker health and death. Check that only the first confirmation waits and both recover. |
| Lone Wolf Saloon | Fresh `--scav-bar` build, then `--review-video` | Watch the guest open the stock quantity popup, confirm two rounds and reopen the shop. Compare both balances, total ammo and limited stock with `merchant_purchase` in the result. The fixture positions the guest at the counter, seeds test cash and calls the stock widget methods directly. |
| Device destruction | Same Crossroads build with `--device-pass --review-video` | Confirm both TVs are playing the same program before a real guest hit. Check both broken states, stopped playback, light and interaction components after the hit. Use `--glass-pass --review-video` separately to isolate the warehouse acid bottle when needed. |
| Presentation | Same package with `--animation-pass --review-video`, in a separate fresh pair | Check each observer during aim release, binocular reversal, eating and both rescue roles. Compare frames during transitions with wrist, visibility and cadence measurements. |
| Campaign | Default private package with `--bounty --travel-guard --review-video` | Check the blocked exit, five map visits, both journals, one payment, ending and return to title. |
| Recovery | Copy that private checkpoint with `--resume TOKEN --rejoin-only --interrupt-guest` | Check character, balance and quest after replacing the guest while keeping the host running. |

Repeat from the original campaign checkpoint with `--resume TOKEN --ending-only --interrupt-guest` to replace the guest while the host is talking to the Boatman. Check the saved character, both journals, the party balance, the host's exit choice and the return to the co-op title. Process replacement runs without video.

Assign independent reviewers to state and visuals. Ask each to identify the earliest mismatch, player, expected result and evidence. Check `event_review` alongside final state. A switch rejection can be hidden by a later world update. A failed worker invalidates dependent actions. Investigate an isolated warning before classifying it as a gameplay defect.

Batch substantiated fixes, then replay affected cases. Record the outcome, duration, number of game launches and any limits in [the regression record](MULTIPLAYER-REGRESSION.md). Stop when the selected cases have evidence or a documented blocker. Put remaining human checks in [Known issues](KNOWN-ISSUES.md).

## Record

Use PowerShell in the development checkout under the assessment project's Tools directory. This test depends on the pinned rc-99aabfe build cache, private loader, embedded dependencies, and idle isolated A/B replicas with a stock save baseline. It needs FFmpeg with libx264 and drawtext, ffprobe and the Windows Consolas font. The builder pins the base revision in `tests/build_native_fresh_host.py`, recompiles changed translation units and rejects unrelated changes to the cached native sources. Build once per fixture change. Reuse a matching private package for later takes.

```powershell
# Choose an unused directory when rebuilding. The builder creates a detached
# fixture checkout under ~/.codex/worktrees/<name>/silverfish-coop.
$build = '../SilverfishEncounterReview'
python -B -m tests.build_native_fresh_host --output $build

# For another take with the same build, start here.
$package = Get-Content -LiteralPath "$build/package.json" -Raw | ConvertFrom-Json
$env:PYTHONPATH = (Resolve-Path -LiteralPath "$build/runtime/site-packages").Path
python -B tests/live_native_fresh_host.py --archive $package.file --sha256 $package.sha256 --source $package.source_checkout --review-video
```

Omit `--review-video` for the normal test. With it, only the private fixture issues the fixed Unreal viewport screenshot command. The isolated launcher uses copied profiles, no Steam, no sound and no desktop or microphone capture. The test camera frames the host after the guest has checked its components. Treat this view as staged. Stock arrival and the framing step have separate markers.

## Review host and guest animations

Build once with `--crossroads` in the builder command above. Use `--animation-pass --review-video` on the live command. Omit `--animation-pass` for the separate gameplay run with real contact, damage and weapon changes. Add `--wipe` to that gameplay run to check recovery.

The equipment check now pairs the rifle, pistol, pipe and binocular poses with matching display models on both observers. The rifle steps compare the live barrel axis to the intended sight direction to within a quarter degree. Check the angled camera as well as the front view. A barrel pointed toward a nearby camera can look steep even when it is level.

For the binocular sequence, compare the hand and lens positions at rest, during the raise, across the scan, looking up and down, walking, crouching and lowering. The fixture overrides the observed equipment for these steps and checks the visible mesh changes parent. It also reverses a partial lowering. The bite check plays a stock brown mushroom on each remote rig while leaning and looking up, without consuming inventory. It measures the rendered mesh bounds against both the snout and the posed right wrist during the hold. Check the lift and release visually as well.

The animation run feeds controlled motion samples and one-shot cues to both remote displays. The two cameras use the line between the players so each view stays centered while the other turns. Compare the **Animation** markers with `observer_clips` in the result. Each value comes from the current asset on the live animation instance. A missing clip or a held interaction playing twice fails the check. The stride and fast swim checks compare the live animation position before and after the clip change. The running landing must continue the gait and show an intermediate dip. The pan must settle within a thousandth of a degree of a quarter-degree target. Each sample records observer updates per second, the 95th percentile interval in milliseconds, playback cursor advances per second, intermediate transition samples and asset changes. The two-second **pace** sample pauses both screenshot requests. Expect a repeated frame in the recording during that interval. Use the cursor and timing results to assess cadence. The paired video shows up to five samples per second, with fewer during startup. Inspect the timing data for frame pacing.

At the end of the run, the guest and then the host use Interact to revive a downed teammate. Verify that the rescuer alone sees the meter, that releasing early clears it without reviving, and that a fresh five-second hold fills the bar and brings the teammate back.

The subjects stay in place for the gait and traversal samples. Their actual equipment can differ from the simulated pose. The normal Crossroads run leaves the moving enemy encounter until last so a squad wipe cannot block the earlier door, TV or prop checks. These checks establish rig compatibility and pose selection. Check grip, contact with the ground or ladder, recoil timing, sounds and natural input transitions separately.

## Campaign route

Use the default Dock build above. Append one of these options to the live command. Each run uses two isolated game processes.

- `--campaign` creates both characters and crosses the Dock, Observatory, Crossroads, Observatory and Dock exits in order. At each arrival the runner checks both players, their map, cash and debt and the saved revision.
- `--bounty` runs the same route with the guest accepting and redeeming the Crossroads signal jammer contract. The test reads the real board rows and both journals. The contract must be offered. A missing offer blocks this check.
- `--resume 1234abcd` uses the eight hex digits at the end of a stopped private case name. It copies the scoped checkpoint and Direct IP identities into a new case, selects Load and reconnects with the original guest character. Add `--ending-only` to repeat the ending from a Dock checkpoint. This leaves the rejoining guest’s gear and any automatic Boatman greeting intact. The host drops their remaining backpack and quick-slot items. Use `--rejoin-only` to check the saved balance and any redeemed jammer bounty without replaying the route.

For additional checks with a current private build, use these options.

- Add `--travel-guard` to a fresh route. The host walks into the Dock exit with the guest still over 15 meters away. The runner checks which side of the exit the host reached, both maps, and then retries together.
- Add `--settle-debt` to an ending run. The fixture sets the disposable host’s debt to zero and waits for the guest to agree while preserving cash. Review the political results on both screens. Earning the money to repay the debt remains outside this check.
- Add `--interrupt-guest` to `--resume 1234abcd --rejoin-only` without recording. After both players load, the runner stops the guest process and starts a replacement. It verifies the host generation, a single bound guest, the character, wallet and any redeemed bounty. The recorder requires a single process per view.

The Dock fixture records up to 180 seconds at 300 ms intervals. The five-frame-per-second review stream repeats samples between captures.

The pair starts near each travel gate. The host walks across with movement input, and the game chooses the destination. The fixture positions the party at the board and jammer and supplies encounter equipment. Both journals and the actual shared payout must agree.

Back at River Dock, the fresh route opens each inventory, uses Drop on backpack and quick-slot cards and checks the counts. The host enters the Boatman’s greeting area, selects the exit response, advances the warning and confirms departure. The driver invokes stock widget callbacks and checks the escape screens and return to the multiplayer menu. Review both views for the actual financial and political outcomes. This is a staged in-debt route. It skips long walks between encounters, free aiming and physical mouse input.

## Shared world check

Append `--dock` to the live command to check the fresh campaign after joining. This works with or without recording. Use the same fixture revision on both seats. The scenario starts with the radio off and the warehouse circuit on. It injects guest presses at the captured component boundary. Both devices must change, stay changed beyond the four-second preview and return to baseline. The test checks local device state in both processes and both sides of the guest report.

The test also compares the live warehouse worker’s identity with the host’s resolved target. No attack is performed. Keyboard focus, reach, audio playback, damage and death need separate checks. The camera moves briefly from the host to the radio table. Use the stage markers and `dock` observations in the result file for timing. When comparing an older run, a missing or unreadable baseline makes a state comparison inconclusive.

### Paired combat check

Use `--encounter` in place of `--dock` to include the same checks and then test a guest attack against one stock Dock worker. The fixture supplies a disposable matching inventory slot in both guest records. It triggers the stock input in the guest process and reads the worker's life and health plus the inventory count in both processes. The result requires matching damage and inventory changes and a second death observation after two seconds. The fixture does not set enemy health or death.

The guest keeps its own camera until death. Moving it for the review changes the contact trace. The input fixture can reposition the pawn and restore it within one tick, so the rendered frames can miss the actual hit. Check the `encounter` receipts in `native-fresh-host-result.json` for that step. This route does not test free aim, a handheld controller, wildlife, or Steam transport.

### Crossroads

The ammo test starts with at most one pistol reserve stack. The host drops two seeded nine-round cards using the stock inventory actions. The guest uses the Nearby pickup queue directly. The fixture holds the first reply until the second enters presentation. Compare both saves, the two host claims, ordered guest applications and disappearance of both actors. This deliberately reorders delivery within the private worker. It does not click through the guest menu or reload a magazine.

Add `--crossroads` to the **build** command above and use a new output directory. Run the normal paired command with that package and source checkout. The harness detects the Crossroads fixture automatically. Keep the Dock options off for this run.

The isolated stock creator starts a disposable campaign in Crossroads, skipping travel. The private build supplies three High Jump choices at guest capture, enables Friendly Fire and looks for a wild boar and a neutral freelancer. If either is missing, it asks an unused map spawner to run the corresponding stock squad recipe. The host records whether each target already existed, spawned or was missing. The harness positions the players, stages guest loadouts and injects gameplay actions. It reads the same named office latch, door, TV, jammer and bottle on both sides. For the moving NPCs it waits for the same replicated identity on both seats. The host hostility trigger enters the stock damage handler directly. The test reads both aggression flags and checks for the guest in the host NPC's target list. The host toggles the Farm House music box. Both games must report it running and then stopped. The container check applies opening outcomes to eligible stock actors separately on each side. It checks the observer code without generating loot or simulating a second Interact press.

Add `--robot` alongside `--crossroads` when building to substitute the stock worker squad and a combat knife. Crossroads pairs give the guest weapons different internal IDs in the two inventories. The robot variant also starts the host's copy of the guest magazine one round behind. The moving target uses the same `boar-*` commands in both variants. Check the class name in the actual replies. Use `--no-friendly-fire` on the live command to leave damage disabled for the same melee and rifle checks. The runner matches the shot sequence and player actor against the guest impact log so a miss cannot pass as blocked damage.

Add `--wipe` when running the paired Observatory or Crossroads check to finish with a party wipe. Both players receive the stock item chooser. The test populates preview slots, invokes Continue, verifies that the first player waits and checks the recovered campaign. Add `--guest-first` to reverse the confirmation order. It does not exercise mouse dragging. Use the paired video to verify the transition back into play. For a focused Crossroads check, add `--recovery-pair --no-friendly-fire` to `--wipe`. This checks both guest attacks and recovery before ambient combat can down either player.

Read `crossroads` in `native-fresh-host-result.json` in order. Each step includes the seat, process, action, scope, reply and elapsed time. `jump_height` records peak displacement in centimeters. The test compares living boar health within one point to allow for whole-number replication. Look for at least one reduced, positive sample in `boar_health` to establish a nonfatal hit. A one-hit death only verifies the terminal state. The guest must line up a clear swing on the acid bottle. The test records blocked approaches in `glass_blockers` and changes the approach only while the bottle is untouched. It requires a separate applied melee report and removal on both sides. Check `crossroads_findings` even when later checks pass. A missing actor, an occupied NPC or a blocked swing can make an encounter inconclusive. Compare the baseline, network identity and settled observations before diagnosing a regression. The fixture never sets a target's health, kill state or combat target. Wild NPCs can interfere. The video shows staged views and cannot prove damage attribution, actual keyboard input, audio or exact playback timing.

If an earlier encounter leaves a player down, use `--combat-recovery --wipe --guest-first --no-friendly-fire --review-video` on a fresh Crossroads pair. This runs the ammo transfer, both friendly-fire contacts with damage disabled, the moving enemy and the chooser in sequence. It skips the earlier travel around the map. Keep the original failed run and report which cases were blocked.

### Observatory

Use `--observatory` instead of `--crossroads` when building the private package. Run the paired command without Dock options. The test checks fresh admission, equipment, stacked jump, a staged guest melee hit and the combat target of a map-placed Wanderer. The initial contact is scripted. Use the paired recording to distinguish the hit flash from the brief camera movement when the test positions both players.

## Review and replay

If the game exits during its final PNG write, the encoder records the incomplete filename under `interrupted`, keeps the file and checks coverage using the last complete frame.

Open `review.html` in the printed case directory. Scrub the video, jump to an action, step a frame or replay the final 15 seconds. `native-fresh-host-result.json` contains the automated assertions. `review.mp4.json` contains the test build digest, process IDs, clip digest, markers, source sample times, held and missing frame counts and review notes.

1. Check the case and build. Open the paired MP4 with Video Understanding when appropriate. Review only isolated test footage. The recorder never uploads media. Passing a clip to a model for review can upload it.
2. Sample across the take, then inspect the relevant marker at full resolution. Compare the action, the other seat's visible result and the corresponding log or test assertion. A loaded mesh alone cannot prove the character appeared correctly. Record obstructed or missing views as inconclusive.
3. Keep a timestamped finding and the relevant role. Recheck the same interval after a fix. Mark an unresolved issue protected and release it only after verification.

```powershell
$case = 'path printed by the runner'
python -B -m tests.review_video $case protected --note 'Guest, 39-42s. Face out of frame.'
# Use reviewed for a normal take or resolved to release a protected clip.
python -B -m tests.review_video $case resolved --note 'Compared the replacement take and confirmed framing.'
```

The test targets five samples per second per seat for up to 120 seconds. Timestamps use completed screenshot file times on the same computer. Before the first frame and after a gap of one second the panel reads “No sample.” Earlier markers can have negative offsets in the receipt and seek to the beginning. The video has no audio. Do not infer precise latency, frame pacing, or sound playback from it.

## Failure handling and storage

The external runner stops both replicas before encoding. An exception can still yield a protected clip with one or both views. The original test failure remains in its report. Unencoded frames stay in the case if encoding fails. After correcting the encoder issue, use `python -B -m tests.review_video $case encode` to retry from the timing receipt. Only verified encodes release their temporary PNGs. An abrupt exit of the runner itself can leave incomplete evidence.

Each capture checks the local 10 GB review budget and reserves 2 GB of headroom for the bounded take. Run one pair at a time. On later recorded runs, reviewed or resolved clips at least seven days old expire if their identity and checksum still match. Protected, changed and unreviewed recordings stay put. The compact receipts retain the findings. Keep all media outside Git and the release archive.

## Reuse

When adding a visual scenario, include the private capture fixture in its isolated build and call its tick on the game thread. Use `Review.start()` before launching the rendered replicas with the opt-in flag. Call `mark()` at meaningful action boundaries and `finish()` after teardown, including on failure. Reuse the same two processes for compatible checks. Record the actual role and event names without credentials or full command payloads. Run `python -B -m unittest tests.test_review_video` for the storage and timing checks.
