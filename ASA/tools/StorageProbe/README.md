# ASA storage trigger observer

Standalone investigation plugin, separate from `LogoutVaults.dll`. It observes one EOS ID for
15 minutes after an admin starts it. Its stock buff and named item trials are started explicitly
by an admin. It forwards gameplay calls unchanged except use of the probe-issued diagnostic item.

## Build and install

Open `LVStorageProbe.sln` in Visual Studio 2026 and build **Release | x64**. It uses the same shared
`AsaApiDir` as LogoutVaults, or `ASA/extern/AsaApi` as the fallback; vcpkg supplies fmt.
For a V2-only logging test host, build against its matching SDK in a separate output folder and
check that the probe DLL imports `GetLogSinksV2`.
Copy `out/LVStorageProbe/` to `ShooterGame/Binaries/Win64/ArkApi/Plugins/LVStorageProbe/` on the
**live-version ASA test maps** and restart them. This tool has no config or database connection.
It is not included by the production LogoutVaults solution or release packaging.

Check `LVStorageProbe.Status` for **11/11 storage hooks**. For a transfer picker test, also check
**controller trace installed** and **5/5 picker hooks**. The added native receive trace was checked
against the 98.23 test-server cache and executable. Use this version on the matching test build.
Install at startup after the normal test loadout and retain the same plugin load order for all runs.
Other plugins can change inventory inside the observed call chain; record which storage features
are enabled for each run. The observer does not suppress any of them.

## Commands (RCON or in-game admin console)

| Command | Action |
| --- | --- |
| `LVStorageProbe.Start <EOS ID>` | Watch one player for 15 minutes. Repeat on both test maps before a transfer. In your admin console, omit the ID to watch yourself. |
| `LVStorageProbe.Mark <label>` | Label the next scenario in the log, e.g. `normal-death`, `transfer-A-to-B`, `cancel-transfer`. |
| `LVStorageProbe.Status` | Hook count and current watch. |
| `LVStorageProbe.Stop` | Stop logging. |
| `LVStorageProbe.Buff apply` | Load the stock Tek Helmet buff by asset path and apply it to the watched survivor. Report whether the server found it active. |
| `LVStorageProbe.Buff status` | Check whether the buff is active and whether the probe applied it. |
| `LVStorageProbe.Buff remove` | Deactivate the instance added by the probe. |
| `LVStorageProbe.Item give` | Give the watched player one stock seed labeled **Prepare Transfer** and track that instance. |
| `LVStorageProbe.Item give-buff` | Give the watched player one stock Test Buff Item labeled **Prepare Transfer** and track that instance. |
| `LVStorageProbe.Item remove` | Remove the item issued by the probe. |
| `LVStorageProbe.Handoff enable` | Check whether the trial is available on this server. No separate enable step is required in 0.9. |
| `LVStorageProbe.Handoff arm` | Create a marker for the watched survivor from this server. The diagnostic hotbar item can do the same. |
| `LVStorageProbe.Handoff status` | Check whether the watched survivor has a pending marker. The log distinguishes local and incoming markers. |
| `LVStorageProbe.Handoff cancel` | Clear the watched survivor's marker created on this server. |

Records in `ArkApi.log` start with `LVStorageProbe {` and contain JSON. Preserve that full line,
including its server log prefix. `run`, `seq` and `call` pair nested before/after calls on one server;
`utc_ms`, map and EOS ID align logs from two servers. Keep the clocks synchronized. An `after` record
is emitted only if the original returns normally. Expiry stops new observations.

The optional buff trial commands start in version 0.5 on the test map. Start a watch for yourself
while on foot and unequip any Tek Helmet before `Buff apply`. Check `Buff status` before checking
the stock R wheel and mark before selecting any new visor option. The ArkApi log records
`trial_buff` outcomes and any resulting inbound calls. Use `Buff remove` to end the buff trial.
The probe also deactivates its own instance when the watch ends. Equipment-granted buffs are left
alone. A visor action can consume Element, so use disposable test stock for an action that needs it.

The named item trial starts in version 0.6. Confirm `item trial hook installed` in `LVStorageProbe.Status`.
Give the item during a watch, verify the client displays **Prepare Transfer**, and drag it to the
hotbar. Mark `prepare-item-use` before using it near the terminal with the terminal closed. A
`trial_item` record with phase `activated` and matching ID proves the plugin recognized the item.
The probe leaves the diagnostic item intact on use and stages nothing. `Item remove` or watch
cleanup removes the issued instance. Ordinary calls and other items keep their normal behavior.

Version 0.91 also supports the stock Test Buff Item. Issue it with `Item give-buff` and check the
client label. Try its personal-inventory **Use** action first and check `Handoff status` before
travelling. If it arms a marker, cancel the marker and try the hotbar separately. A successful
interception logs `trial_item activated` for the issued item and leaves that item in inventory.
Native consumption would use the item and apply its stock buff. Keep both checks on one test
map, then cancel any pending marker and remove the diagnostic item.

## Marker handoff trial

Version 0.9 detects the two supported test installs when the probe loads. Start a watch to use
the handoff commands. The marker is identified by EOS ID, survivor ID, and source server. It is an
empty directory under `shared/LVStorageProbeHandoffTest`, beside the sibling `test` and `test2`
server installs. Either test server can arm and cancel its own marker. A successful matching
download consumes the other server's marker. Ending a watch leaves pending markers in place.
Backing out of the stock picker requires manual cancellation. The trial stores no items and
applies no buff.

For a local cancellation check, deploy 0.9 to the server where the survivor is logged in. Run
`LVStorageProbe.Start <EOS ID>`. The in-game admin console can
omit the EOS ID to watch yourself. Run `Handoff arm`, `Handoff status`, `Handoff cancel`, and
`Handoff status`, each with the `LVStorageProbe.` prefix. Verify the `armed` and `cancelled` log
entries and that `local_pending` changes from true to false. No travel is needed.

For a transfer, deploy 0.9 to both test servers so both can use the same procedure and access
the same shared directory. Watch the same player on both, then arm on the
source using the command or **Prepare Transfer**. Remove the diagnostic item if used. Travel with
vanilla-transferable gear within the watch window. On the destination, check for a successful
`download_complete_rpc` followed by `handoff_trial` phase `arrived` for the same survivor ID and
source. The destination's `incoming_pending` should be false. Capture both ArkApi logs.

Starting with version 0.2, the optional player-controller hook writes `controller_call` records
to the same ArkApi log. It records function names for the watched controller and does not read
the call parameters. Each function is recorded once between marks. A `controller_trace` limit
record means 128 names were captured in that interval. Start with opening and closing the terminal
as a control and check that controller functions appear before interpreting a quiet picker span.
The trace covers calls reaching the controller's reflected dispatcher on the game thread.

Version 0.4 provides these picker records on the game thread for the watched player:

| Record | What it observes |
| --- | --- |
| `inbound_rpc` | Function and target class for calls reaching the legacy receive hook on the watched connection. Each pair is logged once per marker. No RPC payloads are read. |
| `item_ready_to_upload` | Class, ID and result from the native per-item check, for items whose owner inventory is the watched survivor's inventory. Each item and result is logged once per marker. |
| `server_multi_use` | The target class and selection index sent to `ServerMultiUse`. |
| `container_multi_use_entries` | The first invocation of the native container query per marker. |
| `container_try_multi_use` | The selection index and result of the native container handler. |

The target class comes from `server_multi_use`. The two container callbacks forward the native
interface pointer as supplied by the engine. They only log the query, index and result.

For the picker retest, leave other item-transfer plugins and the companion out of the test. On Server A,
start the watch and mark before opening the terminal by selecting its access option on the wheel.
Check for `inbound_rpc` with `ServerMultiUse` or `ServerActorViewRemoteInventory`, and for the
matching controller and `server_multi_use` records. Mark **before** each press of Travel, Join,
password Accept with one Element, and Back. Use labels only, with no credentials. For a control
with the same route and no Element, leave a normal item in inventory and confirm native upload.
Start the watch on Server B too if capturing arrival. The inbound trace is validated only if its
own terminal control fires. A quiet native wheel query can mean the wheel options were built on
the client. An absent per-item record applies only to the traced native method and owner inventory.
An event with `phase: "limit"` means its distinct-record cap was reached during that interval.

Snapshots identify the observed body and the controller's current body separately, so a respawn
does not hide the old corpse. They include dead/transfer flags; item IDs, classes and quantities in
inventory, equipped and hotbar arrays; and both shoulder slots with pet inventories. `held: false`
on a hotbar entry identifies a slot reference absent from inventory/equipped arrays. A one-second
timer logs changed snapshots only, including disconnect and later respawn/download readiness.
The JSON field `dead` uses the API's `IsDead()` helper, which forwards `IsDeadOrDying()`; true at
death entry does not distinguish dying from completed death. Inventory arrays may include engram
entries, so array lengths are not counts of ordinary recoverable gear.
For unexpected weight after a transfer, compare the player's displayed weight with
`carried_weight`, `replicated_carried_weight` and `weight_limit` in the destination snapshot.
The corresponding `stack_weight` values come from ARK's per-inventory weight calculation for
each held stack. Count each item ID once across inventory and equipment. Weight readings are
collected on the game thread. The probe reads the character status before measuring the stacks.
Weak handles are resolved again after original calls; destroyed bodies/controllers are logged as
absent. Ordinary C++ observation errors are logged and the gameplay call still proceeds. This
observer is not a crash-containment boundary for invalid native offsets.

## First test pass

Use a small, distinguishable set: equipped armor, a hotbar tool, a normal inventory stack, an item
ARK rejects on transfer (e.g. element), and a shoulder pet with one inventory stack. Include the
second shoulder slot if the creature/loadout supports it. Record counts before and after.

1. Mark `normal-death`; die and respawn. Inspect the corpse and new body. Repeat with every
   death recovery turned off on the test map to see the vanilla timing. The probe only observes.
2. Watch the same EOS ID on both maps; mark `transfer-A-to-B`; transfer normally. Check whether
   `drop_restricted` happens before `upload_request` or `upload_character_data`, which body still
   has the items, and when the source's transfer flag changes. Then transfer back.
3. Mark `cancel-transfer`; open transfer selection and cancel. Mark and attempt a rejected transfer
   (for example, a transfer cooldown). For an unavailable destination, record the visible result and
   whether any upload event occurs. A missing event is useful evidence too.
4. On a supported test map, mark the ascension scenario and perform the actual boss/ascension
   sequence. Capture `ascension_item_rpc` and the preceding snapshots. This RPC is a downstream
   marker; it does not yet identify the safe boss/countdown storage trigger.
5. Stop observation on both maps. Keep logs from both maps, scenario notes, map/build/API version,
   and enabled plugins together. Unload/remove LVStorageProbe after the investigation.

## Companion recovery transfer

Check `LVStorageProbe.Status` for **4/4 companion upload hooks**. On the source map, watch the
survivor and mark the attempt while a companion is in recovery. Keep automatic companion recovery
off for this test. The `companion_upload_check` event records each observed Armadoggo or Veilwyn buff
decision in `blocks_upload`. `ready_to_upload` records the survivor's overall readiness result.
If ARK starts and completes an upload, `upload_items_complete` or `upload_data_complete` records its
completion result. Capture the exact client message and compare with a control transfer on the same
route with no companion active or recovering. A hook with no event did not observe a call on that
attempt. `upload_notification` records the server notification text sent to the watched survivor
inside an upload request and uses the same call ID as that request.

## What this settles, and what remains

The pass establishes event ordering and body readiness; it does not validate item removal, storage,
return, failure rollback, or crash recovery. Once the hooks are chosen, implement and test death
recovery first, then transfer/cryopod pet saving, then ascension. Each return test must include using
the returned gear and dying with it, plus an item-ID comparison against corpse/source contents.

`UploadCharacterPlayerDataToArk` is deliberately excluded: the current header's parameter list
differs from its runtime key. The upload request and character-data RPC provide safer initial
markers. Shoulder-slot observation does not establish how to fill a vanilla cryopod; the pet-saving
call path still needs investigation. Never use header or symbol presence alone as runtime proof.
