# LogoutVaults (ASE)

ARK: Survival Evolved plugin for [AseApi](https://github.com/bushome/AseApi-Aquatica). Moves a player's
inventory into MariaDB when they leave and returns it the next time they join any map of the cluster.

> **First release.** Storing at logout, returning at login, transfers between two maps and death recovery passed
> on test servers on 2026-12-29, for the Aquatica and the pre-Aquatica builds (transfers on Aquatica only).

## Build

Visual Studio 2026 (v145 toolset), Release | x64. `LogoutVaults.sln` builds against AseApi from
`extern\AseApi` (a git submodule), or from a shared checkout when `AseApiDir` is set (e.g. by a
`Directory.Build.props` above the repo). `ArkApi.lib` ships in the AseApi repo (`out_lib\`), no build
needed. vcpkg (bundled with Visual Studio) installs `libmariadb` from `vcpkg.json` on the first build;
AseApi bundles the fmt copy its headers use.

The build output is `out\LogoutVaults\` (DLL, PDB, PluginInfo.json, configs, notices); that folder is
the release.

Build against the headers and import library from the intended server host. Legacy AseApi builds
import `GetLogSinks`. For a V2-only test host, set `AseApiDir` to its matching SDK and build to
a separate output folder. Check the DLL with `dumpbin /imports` for `GetLogSinksV2` before installing.

### Aquatica and pre-Aquatica servers

The two ASE server lines use different AseApi builds, so each needs its own build of this plugin.
`build-preaquatica.bat <AseApi checkout for pre-Aquatica>` builds against that checkout into
`out-preaquatica\LogoutVaults\` and leaves `out\` alone.

Items are only stored on server builds whose archive layout was checked: 361.7 (Aquatica) and 358.24
(pre-Aquatica). On any other build the plugin stores nothing and logs the build's PDB id. An item stored on
a newer engine version is not decoded on an older one; it stays in its vault. Give the two lines separate
databases until items have been tested in both directions.

## Install

The packaged `PluginInfo.json` sets `PreventUnloading`. Install on a host that honors this flag
and restart the server to replace the DLL. `LogoutVaults.Reload` still reloads the configuration.

**VC++ runtime:** built with the v145 toolset (Visual Studio 2026) and `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR`,
so it also runs on servers with an older Visual C++ runtime. If the server crashes inside `std::mutex` or
reports a missing `msvcp140.dll` entry point after installing, update the VC++ runtime DLLs in
`ShooterGame\Binaries\Win64` (the latest files are in [ASEBinaries](https://github.com/bushome/ASEBinaries))
or install the current Visual C++ Redistributable (x64).

1. Create the database and a user for it (`logoutvaults` by default). The plugin creates its tables.
2. Copy `out\LogoutVaults\` to `ShooterGame\Binaries\Win64\ArkApi\Plugins\LogoutVaults\` on every map.
3. Edit `config.json`: database login and a **unique `ServerName` per map**. Restart the map or run
   `LogoutVaults.Reload`.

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
| Map stops before saving | On the next start its `pending_save` vaults become `rolled_back` unless the save file was written after them, because the save it restarted from still has the items on the character. Nothing is handed out twice. The save time is read when the plugin loads, before the game opens the file, and is shown in the log's `running as` line. Only vaults of the same map are judged; `LogoutVaults.Reopen` undoes a rollback. |
| Player joins (any map) | `RestoreDelaySeconds` after the character is ready, every `open` vault of the player is returned, oldest first, equipped items first. Vaults still `pending_save` on another map are reported to the player and picked up by the `RecheckSeconds` re-check once that map has saved. |
| Map saves after a return | The returned items count as returned once a world save contains them. If the map stops before that, they go back into the vault and return at the next login. Until then no other map returns that vault. |
| Worn item refused | An item stored from an equipment slot that can't be worn on this map (e.g. blocked by CraftControl) is put in the inventory instead, and the log names it. |
| Item refused | Stays `pending` in its vault with the reason (`last_error`); retried on the next join or with `/vault`. A vault closes (`restored`) only when every item is back. |
| Hourly | Returned / dismissed / rolled-back / expired vaults older than `RestoredRetentionDays` are deleted; open vaults older than `OpenVaultMaxAgeDays` (if set) expire. |

While a map returns a vault it holds a lease on it (this server session + `LeaseSeconds`), so two maps
never return the same vault. A crashed map's lease simply runs out. A vault with returned items that no world
save contains yet stays with that map until it saves or starts again. If that map never runs again, free the
vault with `LogoutVaults.Reopen`. Update every map that shares the database together: older builds ignore this.

**Shutdowns:** AseApi has no world tear-down flag, so the plugin can't tell a shutdown logout from a
normal one and `StoreOnShutdown` has no effect yet: every logout is stored. Kick players before the final
save (or let the server manager do it); whether ASE's shutdown logouts happen before or after the final
save is to be verified on the test server.

## Death recovery

Off by default (`DeathRecovery.Enabled`). When a player dies, the categories their Permissions groups allow are
stored before the game moves the inventory to the body: equipped armor (`EquippedGroups`), hotbar items
(`HotbarGroups`) and everything else (`InventoryGroups`). `Default` matches everyone. Everything else, and
anything matching `Excluded`, stays on the body.

The items return `RestoreDelaySeconds` after the player respawns, to the same character only. If the game cancels
the death they come back at once. A crash before the map saves rolls the vault back: the loaded save still has the
living character with the items. A second death within `CooldownSeconds` keeps nothing. Shoulder pets are not
saved at death yet. Don't run another death-saving plugin on the same map.

## Item serialization

Items are stored as the game's own `FItemNetInfo` in Unreal's tagged-property format, after the same
16-byte header as on ASA (UE5 version 0).

`src/ItemCodec.h` calls `UStruct::SerializeTaggedProperties` with its own memory archive for the UE 4.5
layout. `LogoutVaults.Probe roundtrip`, run from the in-game admin console, encodes, decodes and re-encodes
every item you carry and compares the bytes; nothing in the game changes. If a server build lacks a
function the serializer needs, the plugin stores nothing and `LogoutVaults.Status` names it.

An item already on the character (same item ID) is not returned a second time. Hotbar items return to the
inventory without being forced into a slot, which left them drawn but unusable.

`LogoutVaults.Import` is ASA only.

## Admin commands (RCON and admin console)

| Command | What it does |
| --- | --- |
| `LogoutVaults.Reload` | Reloads config.json. A database change reconnects; `ServerName` applies after a restart. |
| `LogoutVaults.Status` | Vault counts by state, serialization status, unsaved journals, unrecorded restore results. |
| `LogoutVaults.Held` | Lists held vaults (id, player, date, map, items, note). |
| `LogoutVaults.Show <id>` | Lists a vault's items: slot, class, quantity, state, custom name (e.g. the creature in a Dino Depot ball), last error. |
| `LogoutVaults.Release <id>` | Held vault becomes open: returned at the player's next join (within seconds if they are online on this map). |
| `LogoutVaults.Dismiss <id>` | Held or open vault is closed without returning it (kept for `RestoredRetentionDays`). |
| `LogoutVaults.Reopen <id>` | Rolled-back, expired or already returned vault becomes open again, or a vault held by a map that no longer runs is freed. All items of a returned vault are given again: only use it when the player really lost them. |
| `LogoutVaults.Pending <SteamID64>` | Vaults still waiting for that player. |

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
| `VaultSkins` | false | Skins and cosmetics stay on the character. The game gives unlocked cosmetics back at login, so vaulting them duplicates them; skins already in a vault are skipped when it is returned. |
| `RequiredPermission` | "" | Permissions group needed to be vaulted; empty = everyone. With a group set and Permissions missing, nobody is vaulted. |
| `Blocked` | list | Never vaulted; an entry matches when it appears in the item's class name. |
| `Initial` | list | Starter items, not vaulted. |
| `DeathRecovery.Enabled` | false | Keep items at death and return them after respawn (see Death recovery). |
| `DeathRecovery.EquippedGroups` / `HotbarGroups` / `InventoryGroups` | Default / Default / none | Permissions groups whose equipped armor / hotbar items / other items are kept. |
| `DeathRecovery.Excluded` | wild-nest eggs | Never kept at death (class name contains). |
| `DeathRecovery.CooldownSeconds` | 30 | A death this soon after the last save keeps nothing (0-3600). |
| `RestoredRetentionDays` | 7 | Returned vaults kept this long for recovery, then purged (0 = keep). |
| `OpenVaultMaxAgeDays` | 0 | Vaults never returned expire after this many days (0 = never). |
| `LeaseSeconds` | 120 | How long a map holds a vault while returning it. |
| `RestoreDelaySeconds` | 5 | Wait after the character is ready before returning items. |
| `RecheckSeconds` | 60 | Look again for vaults of online players. |
| `MaxItemsPerTick` | 25 | Items returned per second per player. |
| `VaultCommand` | /vault | Player chat command. |
| `Diagnostics.SlowMs` | 50.0 | Every store and returned vault is logged with its game-thread time; a store, or one second's restore work for a player, taking longer than this is logged as a warning. |
| `Import.*` | | ASA only, ignored on ASE (kept so both configs are identical). |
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

A vault left with no pending items closes the next time its player joins, as an emptied vault does.
Items inside a serialized container (a cryopod's creature inventory, a Dino Depot ball) are not
separate rows and are not matched; only the item's own class is.

## Troubleshooting

- **Player says items did not come back:** `LogoutVaults.Pending <SteamID64>`, then `LogoutVaults.Show <id>`
  for the `last_error` of each item. `pending_save` means the map it came from has not saved yet.
- **"journal not written"**: the plugin folder is not writable; the items stayed on the character.
- **Database errors:** logged once until the database answers again; journals and restore results are
  written to the database afterwards. `LogoutVaults.Status` shows what is still waiting.

## Tests

`tests/logic_tests.cpp` tests `src/VaultLogic.h` (settings, class matching, restore order, blob header
and property scanner, journals, import classification, retention) with no game or Windows needed:

```
cl /std:c++20 /EHsc /utf-8 /I extern\AseApi\version\Core\Public /I src tests\logic_tests.cpp
logic_tests.exe configs\config.json --shipped
logic_tests.exe configs\config.commented.json --shipped
```

## Files

| File | Purpose |
| --- | --- |
| `src/Main.cpp` | Hooks (logout, world save), timer, store / restore, journals, admin and chat commands |
| `src/VaultLogic.h` | Game-free logic, identical in ASA and ASE |
| `src/ItemCodec.h` | Item serialization (stub, see above) |
| `src/Database.h` | MariaDB connection, background worker, game-thread queue |
| `src/Schema.h` | Table definitions (also in `sql/schema.sql`) |
| `src/PermissionsApi.h` | Runtime lookup of the ArkServerApi Permissions plugin's `GetPlayerGroups` |
| `configs/` | `config.json`, `config.commented.json`, `PluginInfo.json` |
| `tests/logic_tests.cpp` | Stand-alone tests |
