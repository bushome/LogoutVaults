# LogoutVaults (ASA)

ARK: Survival Ascended plugin for [AsaApi](https://github.com/bushome/AsaApi). Moves a player's
inventory into MariaDB when they leave and returns it the next time they join any map of the cluster.

Logout vaults and item serialization are implemented and have been deployed on the live ASA cluster.
Travel staging, death recovery, boss and mission holds and shoulder pets are off by default; turn them on one at a
time and try them on a test server first.
The separate [storage trigger observer](tools/StorageProbe/README.md) supports test-server investigation
of their hook order without changing the production plugin.

## Build

Visual Studio 2026 (v145 toolset), Release | x64. `LogoutVaults.sln` builds against AsaApi from
`extern\AsaApi` (a git submodule), or from a shared checkout when `AsaApiDir` is set (e.g. by a
`Directory.Build.props` above the repo). `AsaApi.lib` must exist in `<AsaApi>\out_lib\`: build
`AsaApi.sln` (Release, x64) or copy it from the Lib folder of the AsaApi release zip. vcpkg (bundled
with Visual Studio) installs `fmt` and `libmariadb` from `vcpkg.json` on the first build.

The build output is `out\LogoutVaults\` (DLL, PDB, PluginInfo.json, configs, notices); that folder is
the release.

Build against the headers and import library from the intended server host. Legacy AsaApi builds
import `GetLogSinks`. For a V2-only test host, set `AsaApiDir` to its matching SDK and build to
a separate output folder. Check the DLL with `dumpbin /imports` for `GetLogSinksV2` before installing.

## Install

The packaged `PluginInfo.json` sets `PreventUnloading`. Install on a host that honors this flag
and restart the server to replace the DLL. `LogoutVaults.Reload` still reloads the configuration.
If shutdown invokes the unload entry point, it waits for the active database job and queued jobs
to finish before the DLL can be released. Changing database settings with `LogoutVaults.Reload`
also waits for the old worker. MariaDB uses five-second connect, read, and write timeouts per
operation. Those timeouts do not cap the total wait for a queue of jobs or a job with several queries.

**VC++ runtime:** built with the v145 toolset (Visual Studio 2026) and `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR`,
the same as AsaApi, so it also runs on servers with an older Visual C++ runtime. If the server crashes
inside `std::mutex` or reports a missing `msvcp140.dll` entry point after installing, update the VC++
runtime DLLs in `ShooterGame\Binaries\Win64` (the latest files are in
[ASABinaries](https://github.com/bushome/ASABinaries)) or install the current Visual C++ Redistributable (x64).

1. Create the database and a user for it (`logoutvaults` by default). The plugin creates its tables.
2. Copy `out\LogoutVaults\` to `ShooterGame\Binaries\Win64\ArkApi\Plugins\LogoutVaults\` on every map.
3. Edit `config.json`: database login and a **unique `ServerName` per map**. Restart the map or run
   `LogoutVaults.Reload`.
4. Only one vault plugin may run: remove the previous one first (see *Switching over*).

The plugin waits until the map has finished loading before it touches the database. If the database is
unreachable, logouts still work: the items are kept in journal files under
`ArkApi\Plugins\LogoutVaults\journal\` and written to the database once it answers again.
If it was unreachable at map start, the tables and the previous run's journals are retried every minute.
A player who joins during an outage is told once that waiting items are safe. The items of both the last vault
and a logout during the outage are returned within about a minute after the database is back, without a relog.

## How it works

| When | What happens |
| --- | --- |
| Player leaves | Inventory, hotbar and equipped items (except `Blocked` / `Initial` ones and, with `VaultSkins` off, skins and cosmetics) are serialized, written to a journal file, removed from the character and stored as a `pending_save` vault. A character in a cluster transfer, dead or without the `RequiredPermission` group is not vaulted. |
| Map saves the world | Every vault written before the save becomes `open`: the save no longer holds those items. Saves are noticed through the `SaveWorld` hook and through the save file's write time (autosaves and shutdown saves included); a logout counts as saved once the save file was written at least 60 s after it. |
| ARK refuses to deploy a pet on arrival (class not allowed on the map, shoulder taken, no room) | The pet stays in the vault and is not tied to that map: it comes out on the next map that allows it. A pet whose class is not allowed is tried again on the same map only with the vault command or after a restart. |
| Map stops before saving | On the next start its `pending_save` vaults become `rolled_back` unless the save file was written after them, because the save it restarted from still has the items on the character. Nothing is handed out twice. The save time is read when the plugin loads, before the game opens the file, and is shown in the log's `running as` line. Only vaults of the same map are judged; `LogoutVaults.Reopen` undoes a rollback. |
| Player joins (any map) | `RestoreDelaySeconds` after the character is ready, every `open` vault of the player is returned, oldest first, equipped items first. Vaults still `pending_save` on another map are reported to the player and picked up by the `RecheckSeconds` re-check once that map has saved. A vault returns only to the character it came from: the same EOS ID and the same player data ID (survivor). Vaults written before 2026-12-10 have no character recorded and return to any character of that player. |
| Map saves after a return | The returned items count as returned once a world save contains them. If the map stops before that, they go back into the vault and return at the next login. Until then no other map returns that vault. |
| Worn item refused | An item stored from an equipment slot that can't be worn on this map (e.g. blocked by CraftControl) is put in the inventory instead, and the log names it. |
| Item refused | Stays `pending` in its vault with the reason (`last_error`); retried on the next join or with `/vault`. A vault closes (`restored`) only when every item is back. |
| Hourly | Returned / dismissed / rolled-back / expired vaults older than `RestoredRetentionDays` are deleted; open vaults older than `OpenVaultMaxAgeDays` (if set) expire. |

While a map returns a vault it holds a lease on it (this server session + `LeaseSeconds`), so two maps
never return the same vault. A crashed map's lease simply runs out. A vault with returned items that no world
save contains yet stays with that map until it saves or starts again. If that map never runs again, free the
vault with `LogoutVaults.Reopen`. Update every map that shares the database together: older builds ignore this.

**Shutdowns:** `StoreOnShutdown` is off by default. Players still online when a map shuts down are not
vaulted, because their items are in the shutdown save. Kick players before the final save (or let the
server manager do it) if you want them vaulted. Whether shutdown logouts happen before or after the final
save is to be verified on the test server before turning `StoreOnShutdown` on.

## Travel structure

Set `TravelStructureBlueprint` to the owning structure's Blueprint reference. For a stock Tek
Transmitter, use the following value.

```json
"TravelStructureBlueprint": "Blueprint'/Game/PrimalEarth/Structures/StorageBox_TekTransmitter.StorageBox_TekTransmitter'"
```

An empty value disables new staging. The match is by full class path, so every instance of the
configured Blueprint becomes a travel structure. Choose a class reserved for travel on that map.
The structure must open a real remote inventory through ARK. A modded pad with its own UI needs
to be verified against that hook. Use the placed actor's Blueprint, including the mod's mount
path where applicable.

On a matching inventory open, LogoutVaults journals and removes the survivor's blocked-for-upload
items. The player then uses the stock transfer picker. Ordinary gear uses ARK's transfer, and the
usual vault item exclusions and permission still apply to staging. Other structure classes keep
their stock behavior.

Install the same ASA build on both test maps against one database, with a distinct `ServerName`
on each. Update every map sharing the database before enabling staging. The destination can
leave its travel structure path empty. LogoutVaults returns staged
items to the same survivor after the successful native download and a confirmed source save.
Close the signalling inventory and stay on the source to cancel. The plugin allows a three-second
grace for travel to begin, and can return the stage on the source after two minutes if a close
event is missed. Items retained across an interrupted source save are held for admin review.

If the destination cannot load a staged item's class, the item stays pending and the player
is told which source server can return it. The same survivor can collect it there while other
stacks continue to restore on the destination. A generic item rejection or full inventory
uses the normal retry path. The open-vault retention setting also applies to pending travel items.

For the first live check, use one Element and one normal item. Verify the Element stays available
at an ordinary obelisk, then open the configured travel structure. Verify staging and cancel
return on the source. Reopen, use stock travel, and verify the Element returns once the source save
is confirmed. Verify the destination can save and rejoin with the returned Element.

For the faster travel trial, set `TravelSaveOnArrival` to `true` on both maps. After native travel
and the destination's claim, the source collects requests for two seconds and attempts at most
one additional primary world save every 30 seconds. A normal save can clear the stage first.
The destination checks every two seconds while the travel vault waits for a source save, then
returns to the normal retry interval. The save is written in the background, like the game's own
autosave, and a confirmed save releases the staged items without the file watcher's 60-second
margin. Confirmation follows the same save, for up to 60 seconds, until ARK
records its completion and the primary file changes, even if `SaveWorld` has already returned.
Delivery is recorded after a destination save.
Check `LogoutVaults.Status` and the source's travel save duration in ArkApi.log. Measure the
save pause on a representative full-size world before enabling this on live maps.

To investigate inventory or weight during a trip, set `Diagnostics.VerboseTravelLogging` to
`true` on both maps and run `LogoutVaults.Reload` on each. Filter ArkApi.log for `travel trace`
and the player's EOS ID. The trace records terminal and upload staging, native download, and
inventory before and after the vault return, with a follow-up weight reading on the next timer
tick. It also records a failed vault lookup after arrival. Each snapshot includes item IDs,
classes, quantities, stack weights, hotbar references, and the survivor's current and replicated
carried weight and weight limit. `held: false` on a hotbar entry means it has no corresponding
server inventory or equipment entry. The trace uses the existing hooks and does not force a
weight refresh. Set the switch back to `false` and reload to stop logging these snapshots.

## Shoulder pets at logout

Enable `StoreShoulderPetsOnLogout` to vault owned pets in either shoulder slot when a survivor
logs out. This follows `StoreOnLogout` and `StoreOnShutdown`. ARK still handles Armadoggo and
Veilwyn in companion mode. Capture skips survivors with an active travel stage or boss hold
and skips logouts during a world save.

Pet pods stay in a separate vault for the same survivor on the same server. Cargo moved to the
survivor goes into the ordinary inventory vault. At login, LogoutVaults returns each creature
to its original slot. An occupied slot or refused deployment leaves the pet pending until a
retry. A world save confirms the return. `LogoutVaults.Status` shows whether capture is enabled.

## Pet preparation at travel terminals

`TravelPreparePets` enables preparation for creatures the survivor owns in either shoulder
slot, and for Armadoggo and Veilwyn in companion mode. Preparation starts when ARK grants
access to a stock tribute inventory at an obelisk, transmitter, mission or city terminal, or
supply drop. Capture follows ARK's stock cryopod checks. The vault stores the pet in a filled
vanilla cryopod. After arrival
and the source save, LogoutVaults deploys the pet on the destination and restores its original
shoulder slot or companion mode. It removes the empty staging pod after deployment. If ARK
refuses the deployment, recovery stays pending. A pet that is deployed but not accepted in its original place
is tried again for two minutes, then the player is told to pick it up.
The configured travel structure still controls staging of unrelated restricted items.

ARK can block server transfer while an incapacitated Veilwyn is in Companion Mode recovery.
This happened after Nameless incapacitated a Veilwyn at an obelisk. Running
`admincheat RespawnYoungIceFox` in the affected survivor's console on the source server
let the test transfer proceed. This workaround requires admin access.

To test automatic recovery, enable `TravelPreparePets` and `TravelRecoverIncapacitatedCompanions`
on the source server with `Diagnostics.TravelPetTraceOnly` off. Opening the terminal attempts
to bring the Armadoggo or Veilwyn out and stage the pet for travel. If ARK leaves the companion in
recovery after the attempt, the plugin restores its prior timer. Test each species and check for `recovered incapacitated Armadoggo` or
`recovered incapacitated Veilwyn`. Confirm the same creature returns once on the destination.
Also check cancellation and reopening the terminal. If only the earlier
`TravelRecoverIncapacitatedVeilwyn` setting is present, it still enables Veilwyn recovery only.

On 2026-12-06, a survivor transferred with an incapacitated Veilwyn, and the pet arrived on the
destination server. In a Genesis-to-Extinction transfer, the Armadoggo returned in Companion Mode.

The recovery itself is kept. The plugin remembers when it started and stores that time with the pet.
About five seconds after the companion is out again, on the destination or on the source after the
terminal was closed, it goes back into recovery with the time that is really left. Time spent
travelling or logged out counts, as in ARK itself. The survivor gets a chat message with the
remaining minutes, and the log shows `is recovering again, ... s left`. A companion that could not
be staged goes back the same way. A server restart while the companion is out at a terminal and not
yet stored loses the remembered time.

ARK drops what a companion wears and carries in a bag where it went down. In a test on 2026-12-26 that
included an equipped Companion Rucksack. The companion therefore comes out at the terminal with nothing on.

Live testing showed one Armadoggo and one Veilwyn out together after both recovered. A survivor
can also have an active Armadoggo while a Veilwyn recovers, or an active Veilwyn while an
Armadoggo recovers. When both are incapacitated, ARK keeps two recovery buffs on the same
survivor. A cooldown-preserving transfer needs to keep each companion's timer independently.
Test both companions active, both active/recovering combinations, and both companions recovering
on different timers.

For the cooldown-preserving implementation, first locate the stock transfer block. On the
test source map, turn off `TravelPreparePets` and `TravelRecoverIncapacitatedCompanions`.
Use [StorageProbe](tools/StorageProbe/README.md) to watch the survivor. Mark `companion-recovering`
and attempt the transfer during recovery. Save the exact client message and check the source
log for `upload_request` or `upload_character_data`. Use the same terminal and destination for a
control marked `companion-clear`, with no companion active or recovering. If the control reaches
the upload hook and the recovery trial does not, inspect the earlier transfer checks before
changing the upload handler. If both reach the hook, trace where the server rejects the recovery
trial and verify which recovery data survives a normal upload.

The Extinction recovery trial at 07:25 reached `upload_request` and staged items. The server sent
`ClientServerNotification` before the request returned. The survivor stayed on Extinction and
the captured log had no upload completion event. The TestingServer 1 control at 09:32, marked
`companion-clear`, recorded `upload_items_complete` with `result: 1` and succeeded. Both pets
were out of Companion Mode and stayed on Extinction. In the subsequent single-companion trial,
travel was blocked with only the Veilwyn recovering and the Armadoggo out of Companion Mode.
At 09:40, both upload requests in that trial returned with the same survivor body on Extinction
and no upload completion or companion verdict in the captured log. The probe now also captures
the text of notifications sent during the upload request to identify the rejection.

Outside a boss fight, closing the inventory without travelling returns the same pet to its
original shoulder slot or companion mode on the source. If deployment or attachment is refused,
the recovery remains pending and retries with the same creature identity. During boss activation,
the pet stays in the vault through the countdown and fight. A surviving participant must return
from the arena. A participant killed in the arena must respawn outside it. An unresolved encounter
after a restart keeps its hold. A `.lvboss` file is the local record of that hold.

For the first live check, set `TravelPreparePets` and `Diagnostics.TravelPetTraceOnly` to `true`
on both test maps and check `LogoutVaults.Status`. The trace observes candidates and the boss
lifecycle while the configured blocked-item storage continues to run. Use an Island obelisk to
trace a denied summon, a successful run with a return, and a death and respawn. The log names the
craft request, countdown, entry, return teleport or death, and readiness for pet recovery.

After the traces agree with the game, set `Diagnostics.TravelPetTraceOnly` to `false` on the test
maps. Start with disposable Armadoggo and Cosmo trials. Verify that each captured pod contains the
same creature, cargo is accounted for, cancellation restores the previous attachment, and save
and rejoin produce one copy. Then cover Veilwyn, Drakeling, both shoulder slots, other stock
terminal families, an occupied slot, a blocked cryopod release, and a reconnect during a fight.

## Leaving a boss fight another way

A survivor who leaves an obelisk arena or the Tek Cave alive without the game's own return teleport (a mod
teleporter, for example) gets the held pets back after 30 s outside the arena or cave. This is skipped for
5 minutes after a boss defeat, so an ascension can't drop the pets. The log line is
`left the boss arena without the return teleport` or `left the Tek Cave without dying or ascending`.
Someone who leaves the Overseer arena this way still needs `LogoutVaults.Pending` / `Release`.

## Tek Cave pet hold

On The Island, enable `TravelPreparePets` and `StoreOnAscension` before starting the server.
The plugin samples both Tek Cave player volumes while the door is open. It prepares each
survivor's shoulder pets and active companion once per countdown. At door closure, it releases
the hold for survivors outside both volumes. Pets held for a survivor who dies in the cave or
Overseer arena become eligible after that survivor respawns. After confirmed ascension upload,
the same survivor can recover the pets on either cluster map after downloading, choosing a spawn
point, and loading in. Cross-map recovery waits for the source map's save.

For the first run, enable `Diagnostics.TravelPetTraceOnly` and check `LogoutVaults.Status`.
Have one survivor stay inside and another enter and step back out. Check `ArkApi.log` for
the Tek Cave volume entries and the inside/outside results at door closure. Then repeat with
disposable pets and trace-only disabled. Verify pet IDs and original attachments at door
closure, on respawn in a separate run, and after an Overseer ascension download. If the server
restarts with a fight unresolved, pets already in a Tek Cave vault remain held.
For an interrupted run, `LogoutVaults.Pending <EOS id>` identifies the Tek Cave hold.
After confirming the encounter has ended, use `LogoutVaults.Release <vault id>` on the source
server to release that saved vault to its original survivor.

Live checks from the December 5–6, 2026 test session confirmed pet return after door closure for
a survivor outside the cave, and after respawn for a survivor who died inside. After Overseer
ascension, a same-map download returned the pets through `/vault` once the tester claimed the
nearby beach transmitter and cleared the enemy-structure restriction. A separate ascended survivor
download from The Island (`TestingServer`) to Scorched Earth (`TestingServer2`) returned both
items and pets automatically on spawn.

The regular boss-arena hold also supports ascension. When LogoutVaults recognizes an ascension
upload, it keeps staged pets vaulted until successful upload or confirmed ascension download makes
them eligible for recovery. Normal travel still waits for the boss hold to clear.

During the first Scorched Earth Manticore test, the game opened the local spawn-point picker and the
plugin displayed `Your prepared pet is waiting for boss-fight recovery`. The regular travel gate
has since been bypassed for recognized ascension uploads. On the December 6, 2026 live retest, ARK
showed the Download button, and the pets returned on spawn. An admin can use
`LogoutVaults.Pending <EOS id>` to identify a stranded **Boss arena hold** and
`LogoutVaults.Release <vault id>` to release the saved journal on its source map.

## King Titan

King Titan (Extinction) has its own tribute and arena classes, `PrimalItem_BossTributeEX` and
`BossArenaManager_FZ`. The summon doesn't teleport anyone, and the fight takes place in the open world.
Shoulder pets help in this fight, so LogoutVaults does not hold them at the summon:
- Pets prepared at the terminal come back when it closes.
- Pets stay with the survivors during the fight. A survivor who dies is covered by death recovery
  (`DeathRecovery.ShoulderPetGroups`).

The kill starts the 120-second ascension timer and sets `AscensionDelayStartTime`. King Titan sends no
`ClientNotifyDefeatedDino`, so the plugin watches for that value instead (`King Titan defeated,
ascension pending`). For each living survivor within `TeleportActorsGatherRadius` (46,000 units) of
`BossArenaCenterLoc`, it then:
- pods the shoulder pets, which stay in the inventory as filled cryopods;
- records a boss defeat, so the forced upload that follows is stored as ascension.

That upload vaults the items and pods. After the download, on any map, LogoutVaults returns them and
puts the pets back on the shoulders. Pods stay in the inventory until the upload. A vault created
earlier could be returned on the same map during the timer.

Requires `TravelPreparePets` and `StoreOnAscension`. `LogoutVaults.Status` on Extinction shows
`King Titan tracking`. Watch for `King Titan defeated, ascension pending`, then
`… is in the King Titan arena at ascension: N shoulder pet(s) podded`, then `stored … at ascension`.
If ARK refuses cryopods during the ascension timer, the line reports 0 pets, and the refusal is logged
with the pet.

## Genesis 1 Master Controller and Lost Colony

Both final fights are missions: the Genesis 1 Final Test through HLN-A (`/Game/Genesis/Missions/VRBattle/`) and
Lost Colony's Red-Handed (`/Game/LostColony/Missions/Bossfight/`). Both end in ascension.

**Mission pet hold (Master Controller, Moeder and Lost Colony):** shoulder pets count against the mission's creature cap
(20 for both Genesis 1 fights; the cap comes from the teleport's `TameSizes` table, and the mission property reads -1).
Moeder (`/Game/Genesis/Missions/EelBossFight/`) does not end in ascension. Shoulder pets are vaulted when the survivor
is added to the mission (`AMissionType.AddPlayerToMission`), before any teleport:
- The survivor gets a chat message with the count.
- `TeleportCharacterForMission` is a second trigger, and a survivor is only held once.
- Companions are left to the game.

Held pets come back in these cases:
- after the return teleport (`ReverseTeleportCharacter`), unless the boss was just killed;
- once the survivor has been out of every mission for 30 s (an aborted countdown, or a failure without a return);
- after respawn, for a survivor who died during the mission;
- after the ascension download, on any map. Any forced upload by a held survivor is stored as ascension, items included;
- 2 hours after entry, as a last fallback.

**Genesis 1 kill backup:** when the final stage (`MissionType_VRBattle_FinalStage`) sets `BossWasKilled?`, the
plugin also pods any shoulder pets still carried by survivors on the mission, and records the defeat.

Status lines: `LogoutVaults.Status` shows `Mission pet hold`, and on Genesis also `Master Controller tracking`.

Log lines:
1. `entered boss mission … shoulder pets held in journal …`
2. One of:
   - `returned from the mission; held pets ready`
   - `is no longer on a mission; held pets ready`
   - `Mission pets … ready after respawn`
   - `forced character upload … during an ascension mission: ascension`

Mission limits from the DevKit:
- Genesis 1: 10 survivors, no per-player creature cap on the mission, 900 s per stage.
- Lost Colony: 10 survivors, 20 creatures per survivor, 3600 s.
- Both: flyers, Meks, vehicles and cryopod deploy are blocked.

## Maps that block downloads

LogoutVaults follows each map's own download settings (`PreventDownloadItems`, `PreventDownloadDinos`, read from the
game mode at startup). They apply to every vault type: logout, travel, death, ascension and pet holds.
- **Item downloads blocked:** the map returns only vaults created on that map. Vaults from other maps stay open and
  return on the next map that allows downloads. Example: a survivor who uploads on The Island and goes to a map with
  item downloads off gets nothing from The Island there.
- **Creature downloads blocked:** vaults from other maps that still hold pet pods are not returned there.
- **Not bound to the blocked map:** a travel or ascension vault arriving on a blocked map is not tied to it, so it
  stays available elsewhere.

- **Players are told:** on joining a blocked map with such a vault waiting, the player gets `Messages.BlockedHere`
  once, naming the map(s) the vault came from; `/vault` on that map repeats it.

`LogoutVaults.Status` shows `Vaults from other maps: …`, and startup logs `this map blocks downloads (…)`.

After the Manticore retest, ordinary cluster travel to Aberration (`TestingServer2`) also
delivered both pets and items on spawn. The subsequent Rockwell fight on Aberration ended
with both pets and items returned.

## Death recovery

With `DeathRecovery.Enabled`, LogoutVaults hooks `AShooterCharacter::Die` and, before
ARK moves the inventory to the corpse, stores the categories the player's Permissions groups allow:
equipped armor (`EquippedGroups`), hotbar (`HotbarGroups`) and the rest of the inventory (`InventoryGroups`). Shoulder pets (`ShoulderPetGroups`) are podded at death like at logout and put back on the same shoulders after respawn, including a pet the game took off the shoulder up to 15 s before the death; companions are left to the game, which redeploys them itself.
`Default` matches everyone. Everything else, and anything matching `Excluded`, stays on the corpse.

The saved items are a survivor-bound vault on this map with no waiting time. They return `RestoreDelaySeconds`
after the player has a living body again (respawn), through the normal return path: equipped items re-equip,
hotbar items go back unslotted and the game re-slots them, the item-ID duplicate guard applies, refused items stay
pending. If ARK cancels the death, the items come back at once. A crash before the map saves rolls the vault back
like an unsaved logout vault (the loaded save still has the living character with the items); death journals are
marked `"Death": true` so startup recovery does not hold them as interrupted travel.

`CooldownSeconds`: a death this soon after the previous save keeps nothing (all on the corpse).

`VoidKeepsEverything` (default true): on Dragontopia, a death over the void keeps equipped armor, hotbar,
inventory and shoulder pets for every player, whatever their groups, and the cooldown doesn't count. ARK leaves a floating bag there
(`InventoryDrop_Balloon`) that is built as a supply crate: the death cache lifetime doesn't apply to it. The plugin
recognizes such a death by the `Buff_VoidDetected` buff or that bag class on the character. `Excluded` items still stay
behind. The log line then says `at death over the void`.

Turn off any other death-saving plugin on the same maps before enabling this, or both act on the same death.

## Item serialization

`src/ItemCodec.h` serializes `FItemNetInfo` with the engine's memory writer/reader and
`FObjectAndNameAsStringProxyArchive`, resolved through AsaApi offsets. New rows use a 16-byte header:
`LVT1` magic, licensee version, UE4 file version and UE5 file version. Object references are path strings.
Imported rows with magic `0x01BEDEAD` pass through the save-archive object-reference converter before
decoding. `LogoutVaults.Status` reports codec availability and engine versions; missing codec symbols
prevent new stores.

Recorded ASA logout round trips include ordinary gear, Dino Depot balls, vanilla cryopods, bee hives,
filled fish baskets and Cybers Structures dino pods. Returned hotbar/inventory items use plain add rather than `AddToSlot`;
equipped gear uses the equip flag. New return paths must be tested by using the gear and dying with it.

## Importing vaults

`LogoutVaults.Import` copies open vaults from other vault tables on the same MariaDB server (names under
`Import` in config.json, off while `Database` is empty):

| Source vault | Imported as |
| --- | --- |
| Logout vault, not yet returned, player has not logged out since | `open`: returned at the player's next join |
| Logout vault, not yet returned, player logged out again later | `held`: review with `LogoutVaults.Held` / `Show`, then `Release` or `Dismiss` |
| Chat vault, not yet taken | `held` |
| Already returned | not imported |

Serialized items are copied byte for byte (`UNHEX`); class + quantity items keep that form. The import
is idempotent (source vault ids are recorded), and the source tables are not changed.

1. Back up the source tables (`mysqldump --single-transaction --hex-blob ...`).
2. Stop the cluster, remove any other plugin that stores inventories at logout, install LogoutVaults.
3. Start one map and run `LogoutVaults.Import` (dry run: counts only), then `LogoutVaults.Import run`.
4. Start the other maps.

## Admin commands (RCON and admin console)

| Command | What it does |
| --- | --- |
| `LogoutVaults.Reload` | Reloads config.json. A database change reconnects; `ServerName` applies after a restart. |
| `LogoutVaults.Status` | Vault counts by state, serialization and travel staging status, unsaved journals, unrecorded restore results. |
| `LogoutVaults.Held` | Lists held vaults (id, player, date, map, items, note). |
| `LogoutVaults.Show <id>` | Lists a vault's items: slot, class, quantity, state, custom name (e.g. the creature in a Dino Depot ball), last error. |
| `LogoutVaults.Release <id>` | Held vault becomes open: returned at the player's next join (within seconds if they are online on this map). |
| `LogoutVaults.Dismiss <id>` | Held or open vault is closed without returning it (kept for `RestoredRetentionDays`). |
| `LogoutVaults.Reopen <id>` | Rolled-back, expired or already returned vault becomes open again, or a vault held by a map that no longer runs is freed. All items of a returned vault are given again: only use it when the player really lost them. |
| `LogoutVaults.Pending <EOS id>` | Vaults still waiting for that player. |
| `LogoutVaults.Deliver <EOS id>` | Run on the map the player is on, with a living character. Travel vaults of that character that wait for another map return here instead. For a character that didn't arrive through a transfer, such as a profile put back from a backup. |
| `LogoutVaults.Import` / `LogoutVaults.Import run` | Dry run / import from the tables named under `Import`. |

## Player command

| Command | What it does |
| --- | --- |
| `/vault` | Returns waiting items now (e.g. after making room), or says why nothing came back. Name set by `VaultCommand`. |

## Config (`config.json`)

`config.commented.json` holds the same values with an explanation for every setting.

| Setting | Default | Meaning |
| --- | --- | --- |
| `Database.Host` / `Port` / `User` / `Password` / `Name` / `Ssl` | 127.0.0.1 / 3306 / - / - / logoutvaults / false | MariaDB connection, one database per cluster. |
| `ServerName` | (map name) | Unique per map; recorded with each vault, never used for matching. |
| `SaveFile` | (found) | The map's `.ark` save file; empty = the newest `<Map>.ark` / `<Map>_WP.ark` under `Saved\SavedArks`. Its write time is how every kind of save (autosave, shutdown save, `saveworld`) is noticed. |
| `StoreOnLogout` | true | Vault players when they leave. |
| `StoreOnShutdown` | false | Also vault players still online at shutdown (see *Shutdowns*). |
| `StoreShoulderPetsOnLogout` | false | Vault both shoulder pets for the same survivor and server at login. |
| `TravelStructureBlueprint` | empty | Full actor Blueprint path of the structure class that starts travel staging. |
| `TravelSaveOnArrival` | false | Batch source world saves for confirmed travel and check waiting arrivals every two seconds. Enable on both participating maps for the trial. |
| `TravelDropToBag` | [] | Class names (contains match) never taken along when travelling, e.g. dyes and custom skins. Each matching stack that is not equipped goes into one item-cache bag at the player's feet when travel is confirmed (or the travel structure is opened); the bag lasts `TravelDropBagSeconds` (900). If no bag can be made, each stack is dropped on its own as before when the travel structure is opened or the player confirms travel. |
| `TravelDiscard` | [] | Class names (contains match) removed from the survivor when travelling, never dropped. Only for items the game re-grants by itself (paid cosmetic packs such as `PrimalItemCostume_AAA`, Ark: The Animated Series): dropping those would leave free copies. Checked before `TravelDropToBag`. |
| `TravelDropUnlevelledChibis` | false | With `TravelDropToBag`'s behaviour, also drop chibi skins (not equipped) that have no level and no XP. Levelled chibis are kept. |
| `ChibiNaming.SuppressNamePrompt` | false | Chibis ask for a name on every equip while unnamed (each transfer or vault return). When true, that dialog is skipped for chibis only. `Command` (default `/chibiname <name>`) names the equipped chibi at any time; without a name it shows the current one. `MaxLength` 24. |
| `TravelPrompt.Enabled` | false | At any stock travel terminal, a player carrying items the client will not transfer gets an explanation (AsaApiUtils notification if the mod is loaded, otherwise chat) and then the stock "Transfer Survivor" Accept/Cancel prompt (fixed game wording). Accept stages those items like the travel structure; Cancel changes nothing. Once per terminal open; `ReaskSeconds` suppresses repeats; `Command` (default `/travel`) asks again at an open terminal. `NotificationPosition` (Left/Center/Right, default Right), `NotificationScale` and `NotificationSeconds` style the AsaApiUtils line; the mod's widget does the actual placement and the text is also sent as a chat line. `PromptDelaySeconds` (3) shows the explanation first and opens the prompt that much later, only if the terminal is still open. |
| `StoreOnAscension` | false | Ascension (any map's final boss) makes the game force-upload the character to ARK data; its inventory and shoulder pets are lost. LogoutVaults hooks that forced upload (`TryToForceUploadCharacter`), stores inventory, equipped items and shoulder pets first, and returns them when the downloaded character spawns, on any map (on another map once the source map has saved). |
| `TravelUploadAll` | false | When the player confirms travel (the stock upload request; not sent by supply crates, city terminals or charge nodes), vault everything still on the character before ARK uploads it. It returns on arrival after the source save, or on the source map when the travel window passes if the transfer fails. Enable with `TravelSaveOnArrival` on every map. |
| `TravelPreparePets` | false | Prepare owned shoulder pets and Armadoggo or Veilwyn in companion mode at stock travel inventories. |
| `TravelRecoverIncapacitatedCompanions` | false | With active travel pet preparation, bring a recovering Armadoggo or Veilwyn along when the survivor opens a stock travel inventory. It goes on recovering on the destination, or here if the survivor doesn't travel. |
| `Diagnostics.TravelPetTraceOnly` | false | Observe pet candidates and boss signals before automatic preparation is enabled. |
| `Diagnostics.VerboseTravelLogging` | false | Log transfer inventory and weight snapshots to ArkApi.log. Applies on reload. |
| `VaultSkins` | false | Skins and cosmetics stay on the character. The game gives unlocked cosmetics back at login, so vaulting them duplicates them; skins already in a vault are skipped when it is returned. |
| `AccessoryGearToKeep` | Sulfur Jetpack | Real gear worn in an accessory slot (part of the class name). The game counts it as a cosmetic but does not give it back, so with `VaultSkins` off it is still vaulted and returned like armor. Don't add items players get back by themselves: they would be duplicated. |
| `RequiredPermission` | "" | Permissions group needed to be vaulted; empty = everyone. With a group set and Permissions missing, nobody is vaulted. |
| `Blocked` | list | Never vaulted; an entry matches when it appears in the item's class name. An entry containing `/` is a content folder and matches every class under it, e.g. `/Game/Packs/AAA/` (applies to all item lists). |
| `Initial` | list | Starter items, not vaulted. |
| `RestoredRetentionDays` | 7 | Returned vaults kept this long for recovery, then purged (0 = keep). |
| `OpenVaultMaxAgeDays` | 0 | Vaults never returned expire after this many days (0 = never). |
| `LeaseSeconds` | 120 | How long a map holds a vault while returning it. |
| `RestoreDelaySeconds` | 5 | Wait after the character is ready before returning items. |
| `RecheckSeconds` | 60 | Look again for vaults of online players. |
| `MaxItemsPerTick` | 25 | Most items returned per frame per player. |
| `RestoreBudgetMs` | 8.0 | Game-thread time per frame for returning items; at least one item (or one pet) per frame. Filled cryopods cost about 15–25 ms each to add. |
| `VaultCommand` | /vault | Player chat command. |
| `Diagnostics.SlowMs` | 50.0 | Every store and returned vault is logged with its game-thread time; a store, or one second's restore work for a player, taking longer than this is logged as a warning. |
| `Import.Database` / `VaultTable` / `ItemTable` | empty | Vault tables for `LogoutVaults.Import` to copy from. |
| `Messages.*` | | Player messages; `{items}`, `{failed}`, `{reason}`, `{command}`, `{map}` are filled in. |

## Tribe decay

`sql/decay-trigger.sql` (repository root) is an optional trigger for the tribe-decay database that
removes a player's vaults once their tribe has decayed out.

## Removing an item class from stored vaults

Banning an item (ini overrides, or a cleanup of the world save) doesn't affect copies waiting in a
vault. Items are stored with their class in `lv_item.class_path`, in the form
`Blueprint'/Game/.../PrimalItem_X.PrimalItem_X'`, so an admin can find and remove them with SQL.
Match on the path part (`/Game/...`, or the mod's folder) with `LIKE`, so the `Blueprint'...'`
wrapper doesn't matter.

1. Back up the tables first (`mysqldump --single-transaction --hex-blob <db> lv_vault lv_item`).
2. Look at what matches. Only items that haven't been returned yet, in vaults still waiting to return:

   ```sql
   SELECT v.id AS vault, v.player_key, v.state, v.server_name, i.id AS item, i.slot, i.quantity, i.class_path
   FROM lv_item i JOIN lv_vault v ON v.id = i.vault_id
   WHERE i.state = 'pending' AND v.state IN ('pending_save', 'open', 'held')
     AND i.class_path LIKE '%/Game/Mods/Example/PrimalItem_Example.PrimalItem_Example%';
   ```

3. Delete them. Skip vaults a server is returning right now (an unexpired lease):

   ```sql
   DELETE i FROM lv_item i JOIN lv_vault v ON v.id = i.vault_id
   WHERE i.state = 'pending' AND v.state IN ('pending_save', 'open', 'held')
     AND (v.lease_until IS NULL OR v.lease_until < UNIX_TIMESTAMP())
     AND i.class_path LIKE '%/Game/Mods/Example/PrimalItem_Example.PrimalItem_Example%';
   ```

   Run step 2 again. Anything left was being returned at that moment; repeat the delete a minute later.

Related rows (travel pet metadata, travel source markers) go with the item (`ON DELETE CASCADE`).
A vault left with no pending items closes the next time its player joins, as an emptied vault does.
Items inside a serialized container (a cryopod's creature inventory, a Dino Depot ball) are not
separate rows and are not matched; only the item's own class is.

## Troubleshooting

- **Item serialization unavailable:** inspect `LogoutVaults.Status` and ArkApi.log for missing codec
  symbols or struct lookup failures. New stores are disabled while the codec is unavailable.
- **Player says items did not come back:** `LogoutVaults.Pending <EOS id>`, then `LogoutVaults.Show <id>`
  for the `last_error` of each item. `pending_save` means the map it came from has not saved yet.
- **"journal not written"**: the plugin folder is not writable; the items stayed on the character.
- **Database errors:** logged once until the database answers again; journals and restore results are
  written to the database afterwards. `LogoutVaults.Status` shows what is still waiting.

## Tests

`tests/logic_tests.cpp` tests `src/VaultLogic.h` (settings, class matching, restore order, blob header
and property scanner, journals, import classification, retention) with no game or Windows needed:

```
cl /std:c++20 /EHsc /utf-8 /I extern\AsaApi\AsaApi\Core\Public /I src tests\logic_tests.cpp
logic_tests.exe configs\config.json --shipped
logic_tests.exe configs\config.commented.json --shipped
```

## Files

| File | Purpose |
| --- | --- |
| `src/Main.cpp` | Hooks (logout, world save), timer, store / restore, journals, admin and chat commands |
| `src/VaultLogic.h` | Game-free logic, identical in ASA and ASE |
| `src/ItemCodec.h` | Engine-backed item serialization and imported-row decoding |
| `src/Database.h` | MariaDB connection, background worker, game-thread queue |
| `src/Schema.h` | Table definitions (also in `sql/schema.sql`) |
| `src/PermissionsApi.h` | Runtime lookup of the Permissions plugin's `GetPlayerGroups` |
| `configs/` | `config.json`, `config.commented.json`, `PluginInfo.json` |
| `tests/logic_tests.cpp` | Stand-alone tests |
