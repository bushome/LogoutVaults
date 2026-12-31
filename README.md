```
 _                                  _    _   _                _  _
| |                                | |  | | | |              | || |
| |      ___    __ _   ___   _   _ | |_ | | | |  __ _  _   _ | || |_  ___      .---------.
| |     / _ \  / _` | / _ \ | | | || __|| | | | / _` || | | || || __|/ __|     | .-----. |
| |____| (_) || (_| || (_) || |_| || |_ \ \_/ /| (_| || |_| || || |_ \__ \     | | (o) | |
\_____/ \___/  \__, | \___/  \__,_| \__| \___/  \__,_| \__,_||_| \__||___/     | '-----' |
                __/ |                                                          '---------'
               |___/
```

Logout vaults for ARK clusters. When a player leaves, their whole inventory (inventory, hotbar and
equipped gear) is moved off the sleeping character into MariaDB, and it is returned the next time they
join **any** map of the cluster. Offline characters lost to reboots, position reconciling or decay then
lose nothing they were carrying.

- Vaults are matched by player only; the map or server a vault came from never blocks its return.
- A vault only becomes returnable after the map has saved the world without those items, so a map that
  stops before saving can never hand out a second copy.
- Every item is confirmed one by one when it goes back. Anything the game refuses (full inventory, mod
  not loaded) stays in the vault with the reason, and is retried on the next join or with `/vault`.
- Journals on disk keep the items safe while the database is unreachable.
- Admins can list, inspect, release and dismiss vaults over RCON. ASA can also
  import open vaults from other tables.

**Status:** version 1.4, first release. ASA: logout vaults have run on a live cluster since December 2026. Travel, death
recovery, boss and mission holds and shoulder pets are off by default. ASE: logout vaults and death recovery; the
other parts are ASA only. See each game's README.

**Last maintenance release before the server API's fmt/spdlog update.** Version 1.4 works on every API version and
fork that uses the old spdlog 0.16 / fmt 4.1, and stays available under Releases. The updated API is planned to keep
loading plugins built for the old one. Once the next version of this plugin is out, 1.4 is marked as deprecated and
gets no more patches.

| Folder | Game | Server API | Player key |
|---|---|---|---|
| [`ASA`](ASA/README.md) | ARK: Survival Ascended | [AsaApi](https://github.com/bushome/AsaApi) at `ASA/extern/AsaApi` | EOS ID |
| [`ASE`](ASE/README.md) | ARK: Survival Evolved | [AseApi, Aquatica build](https://github.com/bushome/AseApi-Aquatica) at `ASE/extern/AseApi` | SteamID64 |

`ASA` and `ASE` are self-contained Visual Studio solutions sharing the same logic header
(`src/VaultLogic.h`), database code, tests and configs. Clone with submodules:

```
git clone --recurse-submodules https://github.com/bushome/LogoutVaults.git
```

`sql/` holds the table definitions (the plugin also creates them itself) and the optional trigger that
removes a player's vaults when their tribe decays.

License: MIT (see `LICENSE`); third-party code compiled into the DLL is listed in `THIRD-PARTY-NOTICES.md`.

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

