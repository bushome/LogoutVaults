// LogoutVaults - logout vaults for ARK: Survival Evolved (ArkServerApi / AseApi).
//
//  - Logout: the character's whole inventory (inventory, hotbar, equipped) is serialized, written to a
//    journal file, removed from the character and stored in MariaDB as a pending_save vault.
//  - World save: every vault written before the save becomes open (the save no longer holds those
//    items). A map that stops before saving marks its pending_save vaults rolled_back on the next start,
//    because the save it restarts from still has the items on the character.
//  - Login: once the character is ready, every open vault of the player is returned, on any map,
//    matched by player only. Each item is marked restored only after the game accepted it; failures stay
//    pending with the reason and are retried on the next login or with the vault command.
//  - A lease (owner = this server session, with an expiry) keeps two maps from returning the same vault.
//
// Threading: background SQL runs on one worker thread (DbWorker); results come back to the game thread
// through GameQueue, drained by the 1 s timer. Admin commands use a second connection on the game
// thread so RCON gets its answer directly. Nothing touches the database before the world is loaded.

#include <bit> // AseApi's UE.h uses std::bit_cast without including <bit>
#include <API/ARK/Ark.h>
#include <IHooks.h>
#include <Tools.h>
#include <Logger/Logger.h>
#include <json.hpp>

#include <Windows.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "VaultLogic.h"
#include "Database.h"
#include "Schema.h"
#include "PermissionsApi.h"
#include "ItemCodec.h"
#include "PluginGuards.h"

namespace fs = std::filesystem;
using namespace LogoutVaults;

namespace
{
	// -----------------------------------------------------------------------------------------
	// State
	// -----------------------------------------------------------------------------------------

	struct PlayerState
	{
		long long ready_since = 0;      // character ready (alive, inventory, not transferring)
		long long next_check = 0;       // next vault lookup
		bool busy = false;              // lookup or restore running
		bool manual = false;            // started by the vault command
		bool told_waiting = false;
		bool told_unavailable = false; // the player knows the database is out; cleared by the next lookup that works
		std::vector<PendingItem> queue; // items still to give back
		std::vector<long long> done;
		std::vector<long long> given;   // the part of done now on the character: recorded once the world is saved with it
		std::map<long long, std::string> failed;
		int skipped = 0;                // skins / cosmetics not given back (VaultSkins off)
		int already = 0;                // already on the character (same item ID), not given back again
		double restore_ms = 0;          // game-thread time of the running restore
		std::set<long long> notified;   // failed items already reported this session: the background
		                                // re-check skips them; the vault command and the next login retry
		double max_tick_ms = 0;
	};

	struct Ack
	{
		std::string id;
		std::string player_key;
		std::vector<long long> done;
		std::map<long long, std::string> failed;
	};

	Settings g_cfg;
	std::unique_ptr<DbWorker> g_worker;
	GameQueue g_queue;
	std::unique_ptr<Db> g_admin_db;      // game thread only (admin commands)

	bool g_alive = false;
	bool g_world_ready = false;
	bool g_codec = false;
	std::string g_codec_why;
	std::string g_server;                // ServerName, or the map name
	std::string g_map;
	std::string g_session;               // server:start:pid, lease owner and pending_save owner
	long long g_tick = 0;
	long long g_seq = 0;
	bool g_db_down_logged = false;

	std::unordered_map<std::string, PlayerState> g_players;
	struct UnsavedJournal { std::string id; long long created_at = 0; };
	std::vector<UnsavedJournal> g_unsaved; // journals written since the last world save
	fs::path g_save_file;                  // this map's .ark save file (found at start)
	long long g_save_seen = 0;             // last save-file write time seen (unix seconds)
	std::unordered_map<std::wstring, long long> g_load_save_times; // write times of the save files when the plugin was loaded
	long long g_boot_save_seen = 0;        // last save before this start: what recovery compares old journals with
	long long g_started_at = 0;            // when this session started (unix seconds)
	bool g_recovered = false;              // tables exist and earlier sessions' journals are processed
	// A save only counts for a logout that happened at least this long before the save file was
	// written: an asynchronous save may have taken its snapshot before the logout.
	constexpr long long kSaveMarginSeconds = 60;
	std::vector<Ack> g_unacked;          // restore results the database hasn't taken yet
	struct Returned { Ack ack; long long returned_at = 0; bool submitted = false; };
	std::vector<Returned> g_returned;    // items returned here that wait for a world save
	// Everything registered with the API. Destroying an entry removes its hook, command or callback
	// (PluginGuards.h), so a failed start, a reload and Plugin_Unload can't leave anything behind.
	struct Registrations
	{
		std::vector<PluginGuards::Registration> reload;   // LogoutVaults.Reload: kept while config.json is broken
		std::vector<PluginGuards::HookGuard> hooks;       // the rest only while the plugin runs
		std::vector<PluginGuards::Registration> runtime;  // admin commands and the timer callback
		std::vector<PluginGuards::Registration> chat;     // replaced on reload
	};
	std::unique_ptr<Registrations> g_registrations;    // created in Plugin_Init, destroyed in Plugin_Unload

	// -----------------------------------------------------------------------------------------
	// Helpers
	// -----------------------------------------------------------------------------------------

	long long Now() { return static_cast<long long>(std::time(nullptr)); }

	FString ToF(const std::string& s) { return FString(ArkApi::Tools::Utf8Decode(s).c_str()); }
	std::string ToStd(const FString& s) { return s.ToString(); }

	std::string KeyOf(AController* pc)
	{
		if (!pc)
			return {};
		const uint64 id = ArkApi::IApiUtils::GetSteamIdFromController(pc);
		return id ? std::to_string(id) : std::string();
	}

	AShooterPlayerController* FindOnline(const std::string& key)
	{
		try { return ArkApi::GetApiUtils().FindPlayerFromSteamId(std::stoull(key)); }
		catch (...) { return nullptr; }
	}

	fs::path PluginDir() { return fs::path(ArkApi::Tools::GetCurrentDir()) / "ArkApi" / "Plugins" / PROJECT_NAME; }
	fs::path JournalDir() { return PluginDir() / "journal"; }

	std::string Opt(const DbRow& r, size_t i) { return i < r.size() && r[i] ? *r[i] : std::string(); }
	long long OptI(const DbRow& r, size_t i)
	{
		try { return i < r.size() && r[i] ? std::stoll(*r[i]) : 0; }
		catch (...) { return 0; }
	}

	std::string IdList(const std::vector<long long>& ids)
	{
		std::string out;
		for (long long id : ids) { if (!out.empty()) out += ","; out += std::to_string(id); }
		return out;
	}

	void Tell(AShooterPlayerController* pc, const std::string& text, FLinearColor color = FLinearColor(1.0f, 0.85f, 0.3f, 1.0f))
	{
		if (!pc || text.empty())
			return;
		const FString msg = ToF(g_cfg.messages.sender.empty() ? text : g_cfg.messages.sender + " " + text);
		ArkApi::GetApiUtils().SendServerMessage(pc, color, L"{}", *msg);
	}

	template <typename Fn>
	void ForEachPlayer(Fn&& fn)
	{
		UWorld* world = ArkApi::GetApiUtils().GetWorld();
		if (!world)
			return;
		for (TWeakObjectPtr<APlayerController> weak : world->PlayerControllerListField())
			if (auto* pc = static_cast<AShooterPlayerController*>(weak.Get()))
				fn(pc);
	}

	std::string MapName()
	{
		UWorld* world = ArkApi::GetApiUtils().GetWorld();
		if (!world)
			return {};
		FString name;
		world->GetMapName(&name);
		std::string map = ToStd(name);
		if (map.size() > 3 && map.compare(map.size() - 3, 3, "_WP") == 0)
			map.resize(map.size() - 3);
		return map;
	}

	bool HasPermission(const std::string& key)
	{
		if (g_cfg.required_permission.empty())
			return true;
		const auto perms = PermissionsApi::Resolve();
		if (perms.status != PermissionsApi::Status::Ready)
			return false; // fail closed
		const TArray<FString> groups = perms.get_player_groups(std::stoull(key));
		for (const FString& g : groups)
			if (Lower(ToStd(g)) == Lower(g_cfg.required_permission))
				return true;
		return false;
	}

	bool IsSkinClass(UClass* cls)
	{
		if (!cls)
			return false;
		auto* cdo = static_cast<UPrimalItem*>(cls->GetDefaultObject(true));
		return cdo && cdo->bIsItemSkin().Get();
	}

	UPrimalInventoryComponent* ReadyInventory(AShooterPlayerController* pc, AShooterCharacter** out_character = nullptr,
		bool allow_dying = false)
	{
		if (!pc || pc->bIsTransferringCharacterField())
			return nullptr;
		AShooterCharacter* character = pc->GetPlayerCharacter();
		// IsDead() can already be true when Die() starts, which is when death recovery stores.
		if (!character || (!allow_dying && character->IsDead()))
			return nullptr;
		if (out_character)
			*out_character = character;
		return character->MyInventoryComponentField();
	}

	// -----------------------------------------------------------------------------------------
	// Journal files: journal\<id>.lvj (written at logout, world not saved yet), .lvs (a world save
	// followed), acks\<id>.ackj / .acks (restore results the database hasn't taken yet), acks\<id>.tackj
	// (items returned to a character, world not saved since; becomes .acks with the next save).
	// -----------------------------------------------------------------------------------------

	bool WriteFileDurable(const fs::path& path, const std::string& text, std::string& error)
	{
		const fs::path tmp = path.wstring() + L".tmp";
		PluginGuards::UniqueHandle file = PluginGuards::AdoptHandle(
			CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
		if (!file) { error = "can't create " + tmp.string(); return false; }
		DWORD written = 0;
		const bool ok = WriteFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
			written == text.size() && FlushFileBuffers(file.get());
		file.reset();
		if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			DeleteFileW(tmp.c_str());
			error = "can't write " + path.string();
			return false;
		}
		return true;
	}

	bool RenameExt(const fs::path& from, const wchar_t* ext)
	{
		fs::path to = from;
		to.replace_extension(ext);
		return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
	}

	fs::path JournalPath(const std::string& id, const wchar_t* ext) { return JournalDir() / (Utf8ToWide(id) + ext); }
	fs::path AckPath(const std::string& id, const wchar_t* ext) { return JournalDir() / L"acks" / (Utf8ToWide(id) + ext); }

	nlohmann::json AckToJson(const Ack& a)
	{
		nlohmann::json j = { { "Id", a.id }, { "PlayerKey", a.player_key }, { "Done", a.done }, { "Failed", nlohmann::json::object() } };
		for (const auto& [id, reason] : a.failed)
			j["Failed"][std::to_string(id)] = reason;
		return j;
	}

	std::optional<Ack> AckFromJson(const nlohmann::json& j)
	{
		try
		{
			Ack a;
			a.id = j.at("Id").get<std::string>();
			a.player_key = j.at("PlayerKey").get<std::string>();
			a.done = j.at("Done").get<std::vector<long long>>();
			for (const auto& [id, reason] : j.at("Failed").items())
				a.failed[std::stoll(id)] = reason.get<std::string>();
			return a;
		}
		catch (...) { return std::nullopt; }
	}

	std::string NewId(const std::string& key)
	{
		return g_server + "-" + std::to_string(Now()) + "-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++g_seq) + "-" + key.substr(0, 8);
	}

	// -----------------------------------------------------------------------------------------
	// Database jobs (worker thread)
	// -----------------------------------------------------------------------------------------

	void ReportDb(bool ok, const std::string& what, const std::string& error)
	{
		g_queue.Post([ok, what, error]
		{
			if (!ok && !g_db_down_logged)
			{
				g_db_down_logged = true;
				Log::GetLog()->error("LogoutVaults: database error ({}): {}. Retrying; journals keep the items safe.", what, error);
			}
			else if (ok && g_db_down_logged)
			{
				g_db_down_logged = false;
				Log::GetLog()->info("LogoutVaults: database reachable again.");
			}
		});
	}

	// Inserts a journal's vault (idempotent on journal_id). state: pending_save or open.
	bool InsertJournal(Db& db, const Journal& j, const char* state)
	{
		DbTransaction transaction(db);
		if (!transaction)
			return false;
		const long long n = db.Exec("INSERT IGNORE INTO lv_vault (player_key, survivor_id, state, created_at, server_name, map_name, session, journal_id, source) VALUES ('" +
			db.Esc(j.player_key) + "'," + (j.survivor_id ? std::to_string(j.survivor_id) : std::string("NULL")) + ",'" + state + "'," + std::to_string(j.created_at) + ",'" + db.Esc(j.server_name) + "','" +
			db.Esc(j.map_name) + "','" + db.Esc(j.session) + "','" + db.Esc(j.id) + "','logout')");
		if (n < 0) return false;
		if (n == 0) return true; // already there
		const std::string vault = std::to_string(db.LastInsertId());
		for (const auto& item : j.items)
		{
			if (db.Exec("INSERT INTO lv_item (vault_id, slot, class_path, quantity, data) VALUES (" + vault + "," + std::to_string(item.slot) + ",'" +
				db.Esc(item.class_path) + "'," + std::to_string(item.quantity) + "," + Db::Blob(item.data) + ")") < 0)
				return false;
		}
		return transaction.Commit();
	}

	// Vaults this session could not store because the database was out. Worker thread only.
	struct UnstoredVault
	{
		Journal journal;
		bool at_shutdown = false;
	};
	std::vector<UnstoredVault> g_unstored;

	bool StoreVault(Db& db, const UnstoredVault& vault)
	{
		if (!InsertJournal(db, vault.journal, "pending_save"))
			return false;
		if (vault.at_shutdown)
			db.Exec("UPDATE lv_vault SET source='shutdown' WHERE journal_id='" + db.Esc(vault.journal.id) + "'");
		return true;
	}

	// Runs before every lookup, so a player who logged out during an outage gets those items as soon as the
	// database answers, not only after the next world save. Storing a vault that is already there changes nothing.
	void StoreUnstored(Db& db)
	{
		while (!g_unstored.empty() && StoreVault(db, g_unstored.front()))
			g_unstored.erase(g_unstored.begin());
	}

	// release: the player's vaults are free for other maps again, except those with items in unsaved (returned
	// here, but not in a world save yet).
	bool ApplyAck(Db& db, const Ack& a, bool release = false, const std::vector<long long>& unsaved = {})
	{
		const long long now = Now();
		DbTransaction transaction(db);
		if (!transaction)
			return false;
		bool ok = true;
		if (!a.done.empty())
			ok = db.Exec("UPDATE lv_item SET state='restored', restored_at=" + std::to_string(now) + ", last_error=NULL WHERE state='pending' AND id IN (" + IdList(a.done) + ")") >= 0;
		for (auto it = a.failed.begin(); ok && it != a.failed.end(); ++it)
			ok = db.Exec("UPDATE lv_item SET attempts=attempts+1, last_error='" + db.Esc(it->second.substr(0, 250)) + "' WHERE id=" + std::to_string(it->first)) >= 0;
		const std::string owner = db.Esc(g_session), key = db.Esc(a.player_key);
		ok = ok && db.Exec("UPDATE lv_vault v SET v.state='restored', v.closed_at=" + std::to_string(now) + ", v.lease_owner=NULL, v.lease_until=NULL, v.returning_on=NULL "
			"WHERE v.player_key='" + key + "' AND (v.lease_owner='" + owner + "'" + (a.done.empty() ? std::string() :
			" OR v.id IN (SELECT d.vault_id FROM lv_item d WHERE d.id IN (" + IdList(a.done) + "))") + ") AND v.state IN ('open','pending_save') AND NOT EXISTS "
			"(SELECT 1 FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending')") >= 0;
		if (ok && release)
			ok = db.Exec("UPDATE lv_vault SET returning_on=NULL WHERE player_key='" + key + "' AND returning_on='" + owner + "'" + (unsaved.empty() ? std::string() :
				" AND id NOT IN (SELECT u.vault_id FROM lv_item u WHERE u.id IN (" + IdList(unsaved) + "))")) >= 0 &&
				db.Exec("UPDATE lv_vault SET lease_owner=NULL, lease_until=NULL WHERE player_key='" + key + "' AND lease_owner='" + owner + "'") >= 0;
		return ok && transaction.Commit();
	}

	// Last write time of a file as unix seconds, 0 if it can't be read.
	long long FileUnixTime(const fs::path& path)
	{
		WIN32_FILE_ATTRIBUTE_DATA data{};
		if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
			return 0;
		const unsigned long long ft = (static_cast<unsigned long long>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
		return ft < 116444736000000000ULL ? 0 : static_cast<long long>((ft - 116444736000000000ULL) / 10000000ULL);
	}

	// The map's save file: SaveFile from config, else the newest <Map>.ark / <Map>_WP.ark under
	// ShooterGame\Saved\SavedArks (any sub-folder, e.g. -AltSaveDirectoryName).
	fs::path FindSaveFile()
	{
		if (!g_cfg.save_file.empty())
			return fs::path(Utf8ToWide(g_cfg.save_file));
		const fs::path win64 = PluginDir().parent_path().parent_path().parent_path();
		const fs::path root = win64 / ".." / ".." / "Saved" / "SavedArks";
		const std::string a = Lower(g_map), b = Lower(g_map + "_WP");
		fs::path best;
		long long best_time = 0;
		std::error_code ec;
		for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
		{
			if (!it->is_regular_file(ec) || Lower(it->path().extension().string()) != ".ark")
				continue;
			const std::string stem = Lower(it->path().stem().string());
			if (stem != a && stem != b)
				continue;
			const long long t = FileUnixTime(it->path());
			if (t > best_time) { best_time = t; best = it->path(); }
		}
		return best;
	}

	// Called when the plugin loads. The game gives the save file a new write time when it opens it at map start, so
	// the time of the last save has to be read before that (2026-12-26: read afterwards, every restart looked as if
	// the map had just been saved, and items returned shortly before a crash were lost).
	void NoteSaveTimes()
	{
		g_load_save_times.clear();
		const fs::path root = PluginDir().parent_path().parent_path().parent_path() / ".." / ".." / "Saved" / "SavedArks";
		std::error_code ec;
		for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
			if (it->path().extension() == L".ark")
				g_load_save_times.emplace(it->path().wstring(), FileUnixTime(it->path()));
	}

	// Last save of this map before this start, 0 when there was none.
	long long LastSaveBeforeStart()
	{
		const auto noted = g_load_save_times.find(g_save_file.wstring());
		return noted != g_load_save_times.end() ? noted->second : 0;
	}

	std::string UtcText(long long unix_seconds)
	{
		const std::time_t time = static_cast<std::time_t>(unix_seconds);
		std::tm parts{};
		char text[32]{};
		if (unix_seconds <= 0 || gmtime_s(&parts, &time) != 0 || std::strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S UTC", &parts) == 0)
			return "none";
		return text;
	}

	// Runs at map start, and again from Tick until every step reached the database.
	void PostSchemaAndRecovery()
	{
		const std::string server = g_server, session = g_session, map = g_map;
		// Last save of this map before this start. A retry must not use a later save: that one doesn't
		// contain what an earlier session lost.
		const long long saved_at = g_boot_save_seen, started_at = g_started_at;
		g_worker->Post([server, session, map, saved_at, started_at](Db& db)
		{
			for (const char* sql : kSchema)
				if (db.Exec(sql) < 0)
				{
					ReportDb(false, "creating tables", db.LastError());
					return;
				}

			// Journals: .lvs (world saved after logout) -> open; .lvj (map stopped before saving) -> rolled back.
			int opened = 0, rolled = 0, acks = 0;
			bool acks_applied = true;
			std::string problem;                       // the first failed step's error: recovery runs again later
			std::vector<std::string> failed;           // journals that couldn't be recorded: their vaults are left alone
			const auto fail = [&]
			{
				if (problem.empty())
					problem = db.LastError().empty() ? std::string("unknown error") : db.LastError();
			};
			static std::unordered_set<std::string> reported; // worker thread only: one log line per file, not one per retry
			std::error_code ec;
			fs::create_directories(JournalDir() / "acks", ec);
			fs::create_directories(JournalDir() / "rolled_back", ec);
			for (const auto& entry : fs::directory_iterator(JournalDir(), ec))
			{
				const fs::path p = entry.path();
				const std::wstring ext = p.extension().wstring();
				if (ext != L".lvs" && ext != L".lvj")
					continue;
				std::ifstream f(p);
				std::string error;
				std::optional<Journal> j;
				try { j = JournalFromJson(nlohmann::json::parse(f), error); }
				catch (const std::exception& e) { error = e.what(); }
				f.close();
				if (!j)
				{
					const std::string name = p.filename().string();
					if (reported.insert(name).second)
						g_queue.Post([name, error] { Log::GetLog()->error("LogoutVaults: unreadable journal {} ({}), left in place", name, error); });
					continue;
				}
				if (j->session == session)
					continue; // this session's own (Reload)
				if (j->map_name != map)
				{
					// Another map's world: only that map can tell whether it was saved.
					const std::string name = p.filename().string(), other = j->map_name;
					if (reported.insert(name).second)
						g_queue.Post([name, other] { Log::GetLog()->warn("LogoutVaults: journal {} belongs to map {}, left for that map", name, other); });
					continue;
				}
				const bool saved_after = saved_at > 0 && j->created_at + kSaveMarginSeconds < saved_at;
				if (ext == L".lvs" || saved_after)
				{
					if (InsertJournal(db, *j, "open") &&
						db.Exec("UPDATE lv_vault SET state='open' WHERE state='pending_save' AND journal_id='" + db.Esc(j->id) + "'") >= 0)
					{
						fs::remove(p, ec);
						++opened;
					}
					else
					{
						fail();
						failed.push_back(j->id);
					}
				}
				else
				{
					if (db.Exec("UPDATE lv_vault SET state='rolled_back', closed_at=UNIX_TIMESTAMP(), note='map stopped before saving' "
						"WHERE state='pending_save' AND journal_id='" + db.Esc(j->id) + "'") >= 0)
					{
						fs::rename(p, JournalDir() / "rolled_back" / p.filename(), ec);
						++rolled;
					}
					else
					{
						fail();
						failed.push_back(j->id);
					}
				}
			}
			for (const auto& entry : fs::directory_iterator(JournalDir() / "acks", ec))
			{
				fs::path p = entry.path();
				if ((p.extension() == L".tackj" || p.extension() == L".ackj") && FileUnixTime(p) >= started_at)
					continue; // written by this session (a retry): its save hasn't happened yet
				if (p.extension() == L".tackj")
				{
					// Returned before the last save: recorded. After it: the map stopped before saving, the vault still has them.
					fs::path to = JournalDir() / "rolled_back" / p.filename();
					if (FileUnixTime(p) + kSaveMarginSeconds < saved_at)
						to = fs::path(p).replace_extension(L".acks");
					fs::rename(p, to, ec);
					if (ec || to.extension() != L".acks") continue;
					p = to;
				}
				if (p.extension() == L".ackj") { fs::rename(p, JournalDir() / "rolled_back" / p.filename(), ec); continue; }
				if (p.extension() != L".acks") continue;
				std::ifstream f(p);
				std::optional<Ack> a;
				try { a = AckFromJson(nlohmann::json::parse(f)); }
				catch (...) {}
				f.close();
				if (a && ApplyAck(db, *a)) { fs::remove(p, ec); ++acks; }
				else if (a) { fail(); acks_applied = false; }
			}

			// Other vaults this map left pending_save in an earlier run: saved if the save file was written
			// after them, otherwise the map stopped before saving. Each step relies on the one before it, so
			// the first failure ends it: rolling back the rest while the saved vaults couldn't be opened, or
			// with a blank session, would hit vaults that are still good.
			long long swept = 0;
			const auto sweep = [&]
			{
				const std::string s = db.Esc(server), me = db.Esc(session), m = db.Esc(map);
				if (s.empty() || me.empty() || m.empty())
					return false;
				std::string mine = "state='pending_save' AND server_name='" + s + "' AND map_name='" + m + "' AND session<>'" + me + "'";
				for (const auto& id : failed)
				{
					const std::string journal = db.Esc(id);
					if (journal.empty())
						return false;
					mine += " AND (journal_id IS NULL OR journal_id<>'" + journal + "')";
				}
				if (saved_at > 0)
				{
					const long long n = db.Exec("UPDATE lv_vault SET state='open' WHERE " + mine + " AND created_at<" + std::to_string(saved_at - kSaveMarginSeconds));
					if (n < 0)
						return false;
					opened += static_cast<int>(n);
				}
				swept = db.Exec("UPDATE lv_vault SET state='rolled_back', closed_at=UNIX_TIMESTAMP(), note='map stopped before saving' WHERE " + mine);
				if (swept < 0)
					return false;
				if (db.Exec("UPDATE lv_vault SET lease_owner=NULL, lease_until=NULL WHERE lease_owner LIKE '" + s + ":%' AND lease_owner<>'" + me + "'") < 0)
					return false;
				// What earlier sessions returned is either recorded above or was lost with the crash: other maps may
				// have those vaults again. Not while a saved result couldn't be recorded: it would be returned twice.
				return !acks_applied || db.Exec("UPDATE lv_vault SET returning_on=NULL WHERE returning_on LIKE '" + s + ":%' AND returning_on<>'" + me + "'") >= 0;
			};
			if (!sweep())
				fail();
			ReportDb(problem.empty(), "recovering vaults", problem);
			g_queue.Post([opened, rolled, acks, swept, complete = problem.empty()]
			{
				g_recovered = complete;
				if (opened || rolled || acks || swept > 0)
					Log::GetLog()->info("LogoutVaults: recovery: {} saved journal(s) opened, {} unsaved journal(s) rolled back, {} restore result(s) applied, {} other unsaved vault(s) rolled back",
						opened, rolled, acks, (std::max)(0LL, swept));
			});
		});
	}

	// -----------------------------------------------------------------------------------------
	// Logout: store
	// -----------------------------------------------------------------------------------------

	// AseApi has no world tear-down flag; only a missing world counts. StoreOnShutdown therefore has no
	// effect on ASE yet: logouts during a shutdown are stored like any other (see README).
	bool ShuttingDown()
	{
		return ArkApi::GetApiUtils().GetWorld() == nullptr;
	}

	double MsSince(std::chrono::steady_clock::time_point start)
	{
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	}

	// A logout's items: serialized and journaled before the game's own logout runs, removed from the
	// sleeping character right after it. Removing while the player is still connected costs a client
	// update per item (about 2 ms each), which made large logouts freeze the server.
	struct PendingStore
	{
		std::string key;
		UPrimalInventoryComponent* inv = nullptr;
		std::vector<FItemNetID> ids;
		Journal journal;
		bool at_shutdown = false;
		double encode_ms = 0, journal_ms = 0, before_ms = 0;
	};

	constexpr int kDeathEquipped = 1, kDeathHotbar = 2, kDeathInventory = 4;

	// death_categories: set only by death recovery, the kDeath* categories to store; the rest stays on the body.
	std::optional<PendingStore> Store(AShooterPlayerController* pc, bool at_shutdown, std::optional<int> death_categories = std::nullopt)
	{
		const auto started = std::chrono::steady_clock::now();
		const std::string key = KeyOf(pc);
		if (!IsSteamId(key))
			return std::nullopt;
		AShooterCharacter* character = nullptr;
		UPrimalInventoryComponent* inv = ReadyInventory(pc, &character, death_categories.has_value());
		if (!inv || !HasPermission(key))
			return std::nullopt;

		std::vector<UPrimalItem*> items;
		std::unordered_set<UPrimalItem*> seen;
		for (UPrimalItem* item : inv->InventoryItemsField()) if (item && seen.insert(item).second) items.push_back(item);
		for (UPrimalItem* item : inv->EquippedItemsField()) if (item && seen.insert(item).second) items.push_back(item);
		const auto& slots = inv->ItemSlotsField();

		Journal j;
		j.player_key = key;
		j.created_at = Now();
		j.server_name = g_server;
		j.map_name = g_map;
		j.session = g_session;
		j.id = NewId(key);
		j.survivor_id = character->GetLinkedPlayerDataID();
		j.death = death_categories.has_value();
		std::vector<FItemNetID> ids;
		for (UPrimalItem* item : items)
		{
			if (item->bIsEngram().Get())
				continue;
			if (!g_cfg.vault_skins && item->bIsItemSkin().Get())
				continue; // the game gives unlocked cosmetics back at login: vaulting them duplicates them
			const std::string cls = ToStd(ArkApi::IApiUtils::GetItemBlueprint(item));
			if (MatchesList(cls, g_cfg.blocked) || MatchesList(cls, g_cfg.initial))
				continue;
			int hotbar = -1;
			for (int i = 0; i < slots.Num() && i < kHotbarSlots; ++i)
				if (slots[i] == item) { hotbar = i; break; }
			const bool equipped = inv->EquippedItemsField().Contains(item);
			if (death_categories)
			{
				const int category = equipped ? kDeathEquipped : (hotbar >= 0 ? kDeathHotbar : kDeathInventory);
				if (!(*death_categories & category) || MatchesList(cls, g_cfg.death.excluded))
					continue; // stays on the body
			}
			JournalItem ji;
			ji.slot = SlotCode(equipped, hotbar);
			ji.class_path = cls;
			ji.quantity = item->ItemQuantityField();
			std::string error;
			if (!Codec::Encode(item, ji.data, error))
			{
				Log::GetLog()->warn("LogoutVaults: {} kept on {}'s character ({})", ShortClassName(cls), key, error);
				continue;
			}
			j.items.push_back(std::move(ji));
			ids.push_back(item->ItemIDField());
		}
		if (j.items.empty())
			return std::nullopt;
		const double encode_ms = MsSince(started);

		std::string error;
		if (!WriteFileDurable(JournalPath(j.id, L".lvj"), JournalToJson(j).dump(), error))
		{
			Log::GetLog()->error("LogoutVaults: {}: journal not written ({}), items left on the character", key, error);
			return std::nullopt;
		}
		const double journal_ms = MsSince(started) - encode_ms;
		PendingStore ps;
		ps.key = key;
		ps.inv = inv;
		ps.ids = std::move(ids);
		ps.journal = std::move(j);
		ps.at_shutdown = at_shutdown;
		ps.encode_ms = encode_ms;
		ps.journal_ms = journal_ms;
		ps.before_ms = MsSince(started);
		return ps;
	}

	unsigned long long ItemIdKey(const FItemNetID& id) { return (static_cast<unsigned long long>(id.ItemID1) << 32) | id.ItemID2; }

	// Item IDs the character already carries or wears. A vault item with one of these IDs is already
	// back (an older save loaded, or something else returned it): adding it again would duplicate it.
	std::unordered_set<unsigned long long> HeldItemIds(UPrimalInventoryComponent* inv)
	{
		std::unordered_set<unsigned long long> ids;
		const auto collect = [&ids](const TArray<UPrimalItem*>& list)
		{
			for (UPrimalItem* it : list)
				if (it)
					if (const unsigned long long k = ItemIdKey(it->ItemIDField()); k != 0)
						ids.insert(k);
		};
		collect(inv->InventoryItemsField());
		collect(inv->EquippedItemsField());
		return ids;
	}

	// The item with this ID the character carries or wears, or nullptr.
	UPrimalItem* FindHeldItem(UPrimalInventoryComponent* inv, unsigned long long key)
	{
		if (key == 0)
			return nullptr;
		const TArray<UPrimalItem*> carried = inv->InventoryItemsField(), worn = inv->EquippedItemsField();
		for (const auto* list : { &carried, &worn })
			for (UPrimalItem* it : *list)
				if (it && ItemIdKey(it->ItemIDField()) == key)
					return it;
		return nullptr;
	}

	// Empties any hotbar slot that still points at a removed item with this ID (no longer carried or worn).
	// AseApi's ItemSlotsField() returns a copy, so the slots are written through the field pointer.
	int ClearGhostSlots(UPrimalInventoryComponent* inv, const FItemNetID& id)
	{
		const unsigned long long key = ItemIdKey(id);
		if (!inv || key == 0)
			return 0;
		int cleared = 0;
		auto& slots = *GetNativePointerField<TArray<UPrimalItem*>*>(inv, "UPrimalInventoryComponent.ItemSlots");
		for (int i = 0; i < slots.Num(); ++i)
		{
			UPrimalItem* slotted = slots[i];
			if (!slotted || ItemIdKey(slotted->ItemIDField()) != key)
				continue;
			if (inv->InventoryItemsField().Contains(slotted) || inv->EquippedItemsField().Contains(slotted))
				continue; // a real item the character still has
			slots[i] = nullptr;
			++cleared;
		}
		return cleared;
	}

	// The items leave the character (the journal is already on disk). Returns how many stacks were stored.
	size_t FinishStore(PendingStore& ps)
	{
		const auto remove_started = std::chrono::steady_clock::now();
		const std::string key = ps.key;
		Journal& j = ps.journal;
		const bool at_shutdown = ps.at_shutdown;
		const double encode_ms = ps.encode_ms, journal_ms = ps.journal_ms;
		std::string error;
		std::vector<size_t> kept;
		// Per-item timing, to see whether removal cost depends on how full the inventory still is.
		std::vector<double> each(ps.ids.size(), 0.0);
		for (size_t i = 0; i < ps.ids.size(); ++i)
		{
			const auto one = std::chrono::steady_clock::now();
			if (!ps.inv->RemoveItem(&ps.ids[i], false, false, true, false))
				kept.push_back(i);
			each[i] = MsSince(one);
		}
		int ghosts = 0;
		for (size_t i = 0; i < ps.ids.size(); ++i)
			if (std::find(kept.begin(), kept.end(), i) == kept.end())
				ghosts += ClearGhostSlots(ps.inv, ps.ids[i]);
		if (ghosts > 0)
			Log::GetLog()->info("LogoutVaults: {}: {} hotbar slot(s) still held a removed item and were emptied", key, ghosts);
		const double remove_ms = MsSince(remove_started);
		if (each.size() >= 20)
		{
			double first = 0, last = 0, worst = 0;
			size_t worst_at = 0;
			for (size_t i = 0; i < 10; ++i) { first += each[i]; last += each[each.size() - 1 - i]; }
			for (size_t i = 0; i < each.size(); ++i) if (each[i] > worst) { worst = each[i]; worst_at = i; }
			Log::GetLog()->info("LogoutVaults: remove timing: first 10 avg {:.2f} ms, last 10 avg {:.2f} ms, slowest {:.1f} ms ({} {})",
				first / 10, last / 10, worst, SlotName(j.items[worst_at].slot), ShortClassName(j.items[worst_at].class_path));
		}
		if (!kept.empty())
		{
			for (auto it = kept.rbegin(); it != kept.rend(); ++it)
				j.items.erase(j.items.begin() + static_cast<long>(*it));
			Log::GetLog()->warn("LogoutVaults: {}: {} item(s) could not be removed and stay on the character", key, kept.size());
			if (!WriteFileDurable(JournalPath(j.id, L".lvj"), JournalToJson(j).dump(), error))
				Log::GetLog()->critical("LogoutVaults: {}: journal rewrite failed ({}); check {} for duplicates", key, error, j.id);
		}
		if (j.items.empty())
		{
			std::error_code ec;
			fs::remove(JournalPath(j.id, L".lvj"), ec);
			return 0;
		}

		g_unsaved.push_back({ j.id, j.created_at });
		const size_t count = j.items.size();
		g_worker->Post([j = std::move(j), at_shutdown](Db& db) mutable
		{
			UnstoredVault vault{ std::move(j), at_shutdown };
			const bool ok = StoreVault(db, vault);
			ReportDb(ok, "storing a vault", db.LastError());
			if (!ok)
				g_unstored.push_back(std::move(vault));
		});
		const double ms = ps.before_ms + MsSince(remove_started);
		Log::GetLog()->info("LogoutVaults: {} item(s) of {} stored in {:.1f} ms (serialize {:.1f}, journal {:.1f}, remove {:.1f})",
			count, key, ms, encode_ms, journal_ms, remove_ms);
		if (ms > g_cfg.slow_ms)
			Log::GetLog()->warn("LogoutVaults: storing {} item(s) took {:.1f} ms on the game thread (limit {:.1f} ms)", count, ms, g_cfg.slow_ms);
		return count;
	}

	// -----------------------------------------------------------------------------------------
	// Login: restore
	// -----------------------------------------------------------------------------------------

	void FinishRestore(const std::string& key, PlayerState& p);

	void PostAck(const Ack& a);

	void StartRestore(const std::string& key, bool manual)
	{
		PlayerState& p = g_players[key];
		if (p.busy)
		{
			if (manual) Tell(FindOnline(key), g_cfg.messages.busy);
			return;
		}
		for (const auto& a : g_unacked)
			if (a.player_key == key)
			{
				if (manual) Tell(FindOnline(key), g_cfg.messages.busy);
				return;
			}
		p.busy = true;
		p.manual = manual;
		const std::string session = g_session;
		const int lease = g_cfg.lease_seconds;
		// Owner check: a vault returns only to the character it was taken from (NULL = older vault, any character).
		AShooterCharacter* character = nullptr;
		const std::uint64_t survivor = ReadyInventory(FindOnline(key), &character) ? character->GetLinkedPlayerDataID() : 0;
		std::vector<long long> returned;
		for (const auto& pending : g_returned)
			if (pending.ack.player_key == key)
				returned.insert(returned.end(), pending.ack.done.begin(), pending.ack.done.end());
		const auto lookup = [key, session, lease, survivor, returned = std::move(returned)](Db& db)
		{
			StoreUnstored(db);
			const long long now = Now();
			const std::string k = db.Esc(key), me = db.Esc(session);
			bool ok = db.Exec("UPDATE lv_vault SET lease_owner='" + me + "', lease_until=" + std::to_string(now + lease) +
				" WHERE player_key='" + k + "' AND (state='open' OR (state='pending_save' AND session='" + me + "'))"
				" AND (lease_until IS NULL OR lease_until<" + std::to_string(now) + " OR lease_owner='" + me + "')"
				" AND (returning_on IS NULL OR returning_on='" + me + "')" // no other map returned some of it without having saved since
				" AND (survivor_id IS NULL OR survivor_id=" + std::to_string(survivor) + ")") >= 0;
			std::vector<PendingItem> items;
			std::vector<std::string> waiting_maps;
			bool locked_elsewhere = false;
			if (ok)
			{
				auto rows = db.Query("SELECT i.id, i.vault_id, v.created_at, i.slot, i.class_path, i.quantity, i.data FROM lv_item i "
					"JOIN lv_vault v ON v.id=i.vault_id WHERE v.player_key='" + k + "' AND v.lease_owner='" + me + "' "
					"AND v.state IN ('open','pending_save') AND i.state='pending'" +
					(returned.empty() ? "" : " AND i.id NOT IN (" + IdList(returned) + ")") + " ORDER BY v.created_at, v.id, i.id");
				ok = rows.has_value();
				if (rows)
					for (const auto& r : *rows)
						items.push_back({ OptI(r, 0), OptI(r, 1), OptI(r, 2), static_cast<int>(OptI(r, 3)), Opt(r, 4), static_cast<int>(OptI(r, 5)), Opt(r, 6) });
				auto wait = db.Query("SELECT DISTINCT IF(map_name='', server_name, map_name) FROM lv_vault WHERE player_key='" + k +
					"' AND state='pending_save' AND session<>'" + me + "'");
				if (wait) for (const auto& r : *wait) waiting_maps.push_back(Opt(r, 0));
				auto other = db.Query("SELECT COUNT(*) FROM lv_vault WHERE player_key='" + k + "' AND state='open' AND ((lease_owner<>'" + me +
					"' AND lease_until>=" + std::to_string(now) + ") OR returning_on<>'" + me + "')");
				locked_elsewhere = other && !other->empty() && OptI(other->front(), 0) > 0;
				// Vaults without pending items (all returned, or empty) close here.
				db.Exec("UPDATE lv_vault v SET v.state='restored', v.closed_at=" + std::to_string(now) + ", v.lease_owner=NULL, v.lease_until=NULL, v.returning_on=NULL "
					"WHERE v.player_key='" + k + "' AND v.lease_owner='" + me + "' AND v.state IN ('open','pending_save') AND NOT EXISTS "
					"(SELECT 1 FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending')");
				// Hold the vaults for this map before any item is handed out, however long the next world save takes.
				// Without that hold nothing is returned. Nothing to return: other maps may look at once.
				if (ok && !items.empty())
				{
					std::set<long long> ids;
					for (const auto& item : items) ids.insert(item.vault_id);
					ok = db.Exec("UPDATE lv_vault SET returning_on='" + me + "' WHERE lease_owner='" + me + "' AND id IN (" +
						IdList({ ids.begin(), ids.end() }) + ")") >= 0;
				}
				else if (ok)
					db.Exec("UPDATE lv_vault SET lease_owner=NULL, lease_until=NULL WHERE player_key='" + k + "' AND lease_owner='" + me + "'");
			}
			const std::string error = ok ? std::string() : db.LastError();
			ReportDb(ok, "looking up vaults", error);
			g_queue.Post([key, ok, items = std::move(items), waiting_maps, locked_elsewhere]() mutable
			{
				PlayerState& p = g_players[key];
				p.busy = false; // set again below when there is something to return: an error can't leave it set
				AShooterPlayerController* pc = FindOnline(key);
				p.next_check = Now() + g_cfg.recheck_seconds;
				if (!ok)
				{
					if (pc && (!p.told_unavailable || p.manual))
					{
						p.told_unavailable = true;
						Tell(pc, g_cfg.messages.unavailable);
					}
					return;
				}
				p.told_unavailable = false;
				if (!waiting_maps.empty() && pc && (!p.told_waiting || p.manual))
				{
					p.told_waiting = true;
					Tell(pc, Format(g_cfg.messages.waiting_for_save, { { "map", waiting_maps.front() } }));
				}
				if (items.empty())
				{
					if (p.manual && pc && waiting_maps.empty())
						Tell(pc, locked_elsewhere ? g_cfg.messages.busy : g_cfg.messages.nothing_waiting);
					return;
				}
				if (!p.manual)
					std::erase_if(items, [&](const PendingItem& i) { return p.notified.contains(i.item_id); });
				if (items.empty())
				{
					PostAck(Ack{ NewId(key), key }); // only failures already reported: give up the hold again
					return;
				}
				p.busy = true;
				SortForRestore(items);
				p.queue = std::move(items);
				p.done.clear();
				p.given.clear();
				p.failed.clear();
			});
		};
		g_worker->Post([key, lookup](Db& db)
		{
			std::string error = "unknown exception";
			try { lookup(db); return; }
			catch (const std::exception& e) { error = e.what(); }
			catch (...) {}
			g_queue.Post([key, error]
			{
				Log::GetLog()->error("LogoutVaults: vault lookup for {} failed: {}", key, error);
				PlayerState& p = g_players[key];
				p.busy = false;
				p.next_check = Now() + g_cfg.recheck_seconds;
			});
		});
	}

	// Gives back up to MaxItemsPerTick items; called every second while a queue is waiting.
	// UPrimalInventoryComponent::AddItem with all twelve arguments. Older AseApi headers pass ten, which leaves
	// bIgnoreMaxInventory and bForceAddToSlot to whatever is on the stack.
	UPrimalItem* AddStoredItem(UPrimalInventoryComponent* inv, FItemNetInfo* info, bool equip, AShooterCharacter* character)
	{
		FItemNetID* insert_after = nullptr;
		return NativeCall<UPrimalItem*, FItemNetInfo*, bool, bool, bool, FItemNetID*, bool, bool, bool, AShooterCharacter*, bool, bool, bool>(
			inv, "UPrimalInventoryComponent.AddItem", info, equip, false /*AddToSlot*/, false /*bDontStack*/, insert_after,
			true /*ShowHUDNotification*/, false /*bDontRecalcSpoilingTime*/, false /*bForceIncompleteStacking*/, character,
			false /*bIgnoreAbsoluteMaxInventory*/, false /*bIgnoreMaxInventory*/, false /*bForceAddToSlot*/);
	}

	void StepRestore(const std::string& key, PlayerState& p)
	{
		AShooterPlayerController* pc = FindOnline(key);
		AShooterCharacter* character = nullptr;
		UPrimalInventoryComponent* inv = ReadyInventory(pc, &character);
		if (!inv)
		{
			// Left or died mid-way: keep the rest pending and release the lease.
			p.queue.clear();
			FinishRestore(key, p);
			return;
		}
		const auto started = std::chrono::steady_clock::now();
		std::unordered_set<unsigned long long> held = HeldItemIds(inv); // grows as items are added this tick
		int n = 0;
		while (!p.queue.empty() && n < g_cfg.max_items_per_tick)
		{
			PendingItem item = std::move(p.queue.front());
			p.queue.erase(p.queue.begin());
			++n;
			std::string error;
			UPrimalItem* added = nullptr;
			if (!item.data.empty())
			{
				if (std::unique_ptr<FItemNetInfo, decltype(&Codec::Free)> info(
					Codec::Decode(item.data, error), &Codec::Free); info)
				{
					const unsigned long long item_key = ItemIdKey(info->ItemIDField()); // read now: AddItem may change info
					if (item_key != 0 && held.contains(item_key))
					{
						p.done.push_back(item.item_id);
						p.given.push_back(item.item_id);
						++p.already;
						continue;
					}
					if (!g_cfg.vault_skins && IsSkinClass(info->ItemArchetypeField().uClass))
					{
						// Stored before skins were left on the character: the game already gave it back.
						p.done.push_back(item.item_id);
						++p.skipped;
						continue;
					}
					const bool equip = item.slot == kSlotEquipped;
					// AddToSlot stays off, hotbar items included: with it they came back as ghosts (seen 2026-12-22 on
					// the test server, as on ASA). The game's own slot handling or the player puts them back.
					added = AddStoredItem(inv, info.get(), equip, character);
					if (!added && equip)
					{
						// Refused as a worn item, e.g. CraftControl blocks it on this map: it goes into the inventory instead.
						// The refused attempt may have left it there already, so look before adding it again. Decoded anew:
						// AddItem may have changed the first copy.
						added = FindHeldItem(inv, item_key);
						if (!added)
							if (std::unique_ptr<FItemNetInfo, decltype(&Codec::Free)> unworn(
								Codec::Decode(item.data, error), &Codec::Free); unworn)
								added = AddStoredItem(inv, unworn.get(), false, character);
						if (added)
							Log::GetLog()->info("LogoutVaults: {}: {} could not be worn here and was put in the inventory", key, ShortClassName(item.class_path));
					}
					if (!added) error = "inventory full or item refused";
				}
			}
			else
			{
				TSubclassOf<UPrimalItem> archetype;
				archetype.uClass = UVictoryCore::BPLoadClass(ToF(item.class_path));
				if (!archetype.uClass)
					error = "item class not loaded (mod missing?)";
				else if (!g_cfg.vault_skins && IsSkinClass(archetype.uClass))
				{
					p.done.push_back(item.item_id);
					++p.skipped;
					continue;
				}
				else
				{
					added = UPrimalItem::AddNewItem(archetype, inv, false, false, 0.0f, false, (std::max)(1, item.quantity), false, 0.0f, false,
						TSubclassOf<UPrimalItem>(), 0.0f, false, false);
					if (!added) error = "inventory full or item refused";
				}
			}
			if (added)
			{
				p.done.push_back(item.item_id);
				p.given.push_back(item.item_id);
				// Two pending copies of one item (same ID) in one tick: only the first is added.
				if (const unsigned long long k = ItemIdKey(added->ItemIDField()); k != 0)
					held.insert(k);
			}
			else
				p.failed[item.item_id] = error;
		}
		const double ms = MsSince(started);
		p.restore_ms += ms;
		p.max_tick_ms = (std::max)(p.max_tick_ms, ms);
		if (ms > g_cfg.slow_ms)
			Log::GetLog()->warn("LogoutVaults: returning {} item(s) to {} took {:.1f} ms in one tick (limit {:.1f} ms); lower MaxItemsPerTick", n, key, ms, g_cfg.slow_ms);
		if (p.queue.empty())
			FinishRestore(key, p);
	}

	void PostAck(const Ack& a)
	{
		// A lookup or return that is still running keeps its hold on the player's vaults; its own result ends it.
		const auto player = g_players.find(a.player_key);
		const bool release = player == g_players.end() || !player->second.busy;
		std::vector<long long> unsaved;
		for (const auto& pending : g_returned)
			if (pending.ack.player_key == a.player_key && pending.ack.id != a.id)
				unsaved.insert(unsaved.end(), pending.ack.done.begin(), pending.ack.done.end());
		g_worker->Post([a, release, unsaved = std::move(unsaved)](Db& db)
		{
			const bool ok = ApplyAck(db, a, release, unsaved);
			ReportDb(ok, "recording returned items", db.LastError());
			g_queue.Post([a, ok]
			{
				if (!ok)
				{
					for (const auto& u : g_unacked) if (u.id == a.id) return;
					g_unacked.push_back(a);
					std::string error;
					std::error_code ec;
					if (!fs::exists(AckPath(a.id, L".acks"), ec) &&
						!WriteFileDurable(AckPath(a.id, L".ackj"), AckToJson(a).dump(), error))
						Log::GetLog()->error("LogoutVaults: {}", error);
					return;
				}
				std::error_code ec;
				fs::remove(AckPath(a.id, L".ackj"), ec);
				fs::remove(AckPath(a.id, L".acks"), ec);
				std::erase_if(g_unacked, [&](const Ack& u) { return u.id == a.id; });
				std::erase_if(g_returned, [&](const Returned& u) { return u.ack.id == a.id; });
			});
		});
	}

	void FinishRestore(const std::string& key, PlayerState& p)
	{
		Ack a;
		a.id = NewId(key);
		a.player_key = key;
		a.done = std::move(p.done);
		a.failed = std::move(p.failed);
		const size_t skipped = static_cast<size_t>(p.skipped), already = static_cast<size_t>(p.already);
		const size_t returned = a.done.size() - (std::min)(skipped + already, a.done.size());
		p.done.clear();
		p.failed.clear();
		p.skipped = 0;
		p.already = 0;
		const double restore_ms = p.restore_ms, max_tick_ms = p.max_tick_ms;
		p.restore_ms = 0;
		p.max_tick_ms = 0;
		p.busy = false;
		p.next_check = Now() + g_cfg.recheck_seconds;

		// Record it before anything else. Only items a world save contains count as returned: if the map stops
		// before that, the character comes back without them and the vault still has them.
		const bool any = !a.done.empty() || !a.failed.empty();
		if (!p.given.empty())
		{
			std::erase_if(a.done, [&](long long id) { return std::ranges::find(p.given, id) != p.given.end(); });
			Ack given{ NewId(key), key, std::move(p.given), {} };
			p.given.clear();
			std::string error;
			if (!WriteFileDurable(AckPath(given.id, L".tackj"), AckToJson(given).dump(), error))
				Log::GetLog()->error("LogoutVaults: {}", error);
			g_returned.push_back({ std::move(given), Now(), false });
		}
		PostAck(a); // also when nothing was returned: it frees the vaults for other maps

		if (AShooterPlayerController* pc = FindOnline(key))
		{
			if (returned > 0)
				Tell(pc, Format(g_cfg.messages.restored, { { "items", std::to_string(returned) } }));
			size_t new_failures = 0;
			for (const auto& [id, reason] : a.failed)
				if (p.notified.insert(id).second)
					++new_failures;
			if (!a.failed.empty() && (p.manual || new_failures > 0))
				Tell(pc, Format(g_cfg.messages.partial, { { "failed", std::to_string(a.failed.size()) }, { "reason", a.failed.begin()->second },
					{ "command", g_cfg.vault_command } }), FLinearColor(1.0f, 0.35f, 0.35f, 1.0f));
		}
		if (any)
			Log::GetLog()->info("LogoutVaults: {}: {} item(s) returned, {} skin(s) skipped, {} already on the character, {} still pending{} in {:.1f} ms (max {:.1f} ms per tick)",
				key, returned, skipped, already, a.failed.size(), a.failed.empty() ? "" : " (" + a.failed.begin()->second + ")", restore_ms, max_tick_ms);
		if (already > 0)
			Log::GetLog()->warn("LogoutVaults: {}: {} vault item(s) were already on the character (the loaded save still had them); counted as returned, not added again", key, already);
	}

	void CmdVault(AShooterPlayerController* pc, FString*, EChatSendMode::Type)
	{
		const std::string key = KeyOf(pc);
		if (!g_alive || !g_world_ready || key.empty())
			return;
		if (!ReadyInventory(pc))
			return;
		StartRestore(key, true);
	}

	// -----------------------------------------------------------------------------------------
	// World save
	// -----------------------------------------------------------------------------------------

	// Opens the vaults of saved journals (.lvs). A journal is the only copy of its items when the database
	// was down at logout, so it is written again first (nothing happens if the vault is already there) and
	// the file is deleted only once the vault is stored and open.
	void PostSavedJournals(std::vector<std::string> ids)
	{
		if (ids.empty())
			return;
		g_worker->Post([ids = std::move(ids)](Db& db)
		{
			std::vector<std::string> opened;
			bool ok = true;
			for (const auto& id : ids)
			{
				std::ifstream f(JournalPath(id, L".lvs"));
				std::string error;
				std::optional<Journal> j;
				try { j = JournalFromJson(nlohmann::json::parse(f), error); }
				catch (...) {}
				if (!j)
					continue; // already opened and deleted, or unreadable: reported at the next map start
				if (InsertJournal(db, *j, "open") &&
					db.Exec("UPDATE lv_vault SET state='open' WHERE state='pending_save' AND journal_id='" + db.Esc(id) + "'") >= 0)
					opened.push_back(id);
				else
					ok = false;
			}
			ReportDb(ok, "opening saved vaults", db.LastError());
			g_queue.Post([opened]
			{
				std::error_code ec;
				for (const auto& id : opened)
					fs::remove(JournalPath(id, L".lvs"), ec);
			});
		});
	}

	// These returned items are safe: in a world save, or gone to another map with the character.
	void RecordReturned(Returned& pending)
	{
		std::string error;
		if (!RenameExt(AckPath(pending.ack.id, L".tackj"), L".acks") &&
			!WriteFileDurable(AckPath(pending.ack.id, L".acks"), AckToJson(pending.ack).dump(), error))
		{
			Log::GetLog()->error("LogoutVaults: {}", error);
			return;
		}
		pending.submitted = true;
		PostAck(pending.ack);
	}

	// A world save happened. saved_at = 0: exact (SaveWorld hook, everything so far is in the save);
	// otherwise the save file's write time: only what is older than it by the margin counts.
	void AfterWorldSave(long long saved_at = 0)
	{
		std::vector<std::string> ids;
		std::vector<UnsavedJournal> keep;
		for (auto& u : g_unsaved)
		{
			if ((saved_at == 0 || u.created_at + kSaveMarginSeconds < saved_at) &&
				RenameExt(JournalPath(u.id, L".lvj"), L".lvs"))
				ids.push_back(u.id);
			else keep.push_back(u);
		}
		g_unsaved.swap(keep);
		PostSavedJournals(std::move(ids));
		std::error_code ec;
		for (const auto& entry : fs::directory_iterator(JournalDir() / "acks", ec))
			if (entry.path().extension() == L".ackj" && FileUnixTime(entry.path()) >= g_started_at && // older: recovery decides
				(saved_at == 0 || FileUnixTime(entry.path()) + kSaveMarginSeconds < saved_at))
				RenameExt(entry.path(), L".acks");
		for (auto& pending : g_returned)
			if (!pending.submitted && (saved_at == 0 || pending.returned_at + kSaveMarginSeconds < saved_at))
				RecordReturned(pending);
	}

	// Saved journals whose database update failed are retried every few minutes.
	void RetrySavedJournals()
	{
		std::error_code ec;
		std::vector<std::string> ids;
		for (const auto& entry : fs::directory_iterator(JournalDir(), ec))
			if (entry.path().extension() == L".lvs")
				ids.push_back(WideToUtf8(entry.path().stem().wstring()));
		PostSavedJournals(std::move(ids));
	}

	// -----------------------------------------------------------------------------------------
	// Maintenance
	// -----------------------------------------------------------------------------------------

	void PostMaintenance()
	{
		const long long now = Now();
		const long long purge = RestoredPurgeBefore(now, g_cfg.restored_retention_days);
		const long long expire = OpenExpireBefore(now, g_cfg.open_vault_max_age_days);
		g_worker->Post([purge, expire, now](Db& db)
		{
			if (expire > 0)
				db.Exec("UPDATE lv_vault SET state='expired', closed_at=" + std::to_string(now) + " WHERE state='open' AND returning_on IS NULL AND created_at<" + std::to_string(expire));
			if (purge > 0)
				db.Exec("DELETE FROM lv_vault WHERE state IN ('restored','dismissed','rolled_back','expired') AND closed_at<" + std::to_string(purge) + " LIMIT 500");
		});
	}

	// -----------------------------------------------------------------------------------------
	// Admin commands (RCON + admin console), on a game-thread connection
	// -----------------------------------------------------------------------------------------

	Db& AdminDb()
	{
		if (!g_admin_db)
			g_admin_db = std::make_unique<Db>(DbConfig{ g_cfg.db.host, g_cfg.db.port, g_cfg.db.user, g_cfg.db.password, g_cfg.db.database, g_cfg.db.ssl });
		return *g_admin_db;
	}

	std::string Reload();

	std::string CmdStatus()
	{
		Db& db = AdminDb();
		auto rows = db.Query("SELECT state, COUNT(*) FROM lv_vault GROUP BY state ORDER BY state");
		if (!rows) return "Database error: " + db.LastError();
		std::string out = "LogoutVaults on " + g_server + " (session " + g_session + "). Item serialization: " +
			(g_codec ? std::string("available") : "NOT available - " + g_codec_why + "; nothing is stored at logout") + ". Vaults:";
		if (rows->empty()) out += " none";
		for (const auto& r : *rows) out += " " + Opt(r, 0) + "=" + Opt(r, 1);
		out += ". Unrecorded restore results: " + std::to_string(g_unacked.size()) + ", unsaved journals: " + std::to_string(g_unsaved.size()) +
			", returns waiting for a world save: " + std::to_string(std::ranges::count(g_returned, false, &Returned::submitted));
		return out;
	}

	std::string CmdHeld()
	{
		Db& db = AdminDb();
		auto rows = db.Query("SELECT v.id, v.player_key, v.created_at, IF(v.map_name='', v.server_name, v.map_name), v.note, "
			"(SELECT COUNT(*) FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending') FROM lv_vault v WHERE v.state='held' ORDER BY v.created_at LIMIT 50");
		if (!rows) return "Database error: " + db.LastError();
		if (rows->empty()) return "No held vaults.";
		std::string out = std::to_string(rows->size()) + " held vault(s) (id, player, logged out, map, items, note):";
		for (const auto& r : *rows)
		{
			char when[32] = {};
			const std::time_t t = static_cast<std::time_t>(OptI(r, 2));
			std::tm tm{};
			gmtime_s(&tm, &t);
			std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
			out += "\n#" + Opt(r, 0) + " " + Opt(r, 1) + " " + when + " UTC " + Opt(r, 3) + " " + Opt(r, 5) + " item(s) " + Opt(r, 4);
		}
		return out;
	}

	std::string CmdShow(const std::vector<std::string>& a)
	{
		if (a.size() < 2) return "Usage: LogoutVaults.Show <vault id>";
		long long id = 0;
		try { id = std::stoll(a[1]); } catch (...) { return "Not a vault id: " + a[1]; }
		Db& db = AdminDb();
		auto vault = db.Query("SELECT player_key, state, created_at, IF(map_name='', server_name, map_name), note FROM lv_vault WHERE id=" + std::to_string(id));
		if (!vault) return "Database error: " + db.LastError();
		if (vault->empty()) return "No vault #" + std::to_string(id);
		auto items = db.Query("SELECT id, slot, class_path, quantity, state, data, last_error FROM lv_item WHERE vault_id=" + std::to_string(id) + " ORDER BY id");
		if (!items) return "Database error: " + db.LastError();
		const DbRow& v = vault->front();
		std::string out = "Vault #" + std::to_string(id) + " " + Opt(v, 0) + " " + Opt(v, 1) + " from " + Opt(v, 3) + " " + Opt(v, 4) + ", " + std::to_string(items->size()) + " item(s):";
		for (const auto& r : *items)
		{
			out += "\n  " + Opt(r, 0) + " " + SlotName(static_cast<int>(OptI(r, 1))) + " " + ShortClassName(Opt(r, 2)) + " x" + Opt(r, 3) + " " + Opt(r, 4);
			if (auto name = FindStrProperty(Opt(r, 5), "CustomItemName"); name && !name->empty())
				out += " \"" + *name + "\"";
			if (!Opt(r, 6).empty()) out += " (last error: " + Opt(r, 6) + ")";
		}
		return out;
	}

	// Survivor of a player who is on this map with a character, otherwise 0.
	std::uint64_t OnlineSurvivor(const std::string& key)
	{
		AShooterCharacter* character = nullptr;
		return ReadyInventory(FindOnline(key), &character) && character ? character->GetLinkedPlayerDataID() : 0;
	}

	// A rolled-back, expired or returned vault becomes open again (e.g. when its map did save after all).
	std::string CmdReopen(const std::vector<std::string>& a)
	{
		if (a.size() < 2) return "Usage: LogoutVaults.Reopen <vault id>";
		long long id = 0;
		try { id = std::stoll(a[1]); } catch (...) { return "Not a vault id: " + a[1]; }
		Db& db = AdminDb();
		const long long n = db.Exec("UPDATE lv_vault SET state='open', closed_at=NULL, returning_on=NULL, note=CONCAT(note, ' (reopened)') WHERE id=" + std::to_string(id) +
			" AND (state IN ('rolled_back','expired') OR (state='open' AND returning_on<>'" + db.Esc(g_session) + "'))"); // the latter: held by a map that no longer runs
		if (n < 0) return "Database error: " + db.LastError();
		if (n == 0)
		{
			// A returned vault: every item is given again. The items must be gone from the player, e.g. after a crash.
			DbTransaction transaction(db);
			if (!transaction) return "Database error: " + db.LastError();
			const long long reopened = db.Exec("UPDATE lv_vault SET state='open', closed_at=NULL, returning_on=NULL, note=CONCAT(note, ' (reopened)') WHERE id=" +
				std::to_string(id) + " AND state='restored'");
			if (reopened < 0) return "Database error: " + db.LastError();
			if (reopened == 0) return "Vault #" + a[1] + " is not returned, rolled back or expired";
			if (db.Exec("UPDATE lv_item SET state='pending', restored_at=NULL WHERE vault_id=" + std::to_string(id)) < 0 || !transaction.Commit())
				return "Database error: " + db.LastError();
		}
		std::string where = "at the player's next login (or now, if online)";
		if (auto row = db.Query("SELECT player_key, survivor_id FROM lv_vault WHERE id=" + std::to_string(id)); row && !row->empty())
		{
			const std::string key = Opt(row->front(), 0), survivor = Opt(row->front(), 1);
			if (auto it = g_players.find(key); it != g_players.end())
				it->second.next_check = 0;
			if (const auto online = OnlineSurvivor(key); online && !survivor.empty() && survivor != std::to_string(online))
				where += ". It belongs to another character of this player, not the one they are playing now";
		}
		return "Vault #" + a[1] + " reopened: returned " + where;
	}

	std::string CmdSetState(const std::vector<std::string>& a, bool release)
	{
		if (a.size() < 2) return release ? "Usage: LogoutVaults.Release <vault id>" : "Usage: LogoutVaults.Dismiss <vault id>";
		long long id = 0;
		try { id = std::stoll(a[1]); } catch (...) { return "Not a vault id: " + a[1]; }
		Db& db = AdminDb();
		const std::string sql = release
			? "UPDATE lv_vault SET state='open', note=CONCAT(note, ' (released)') WHERE id=" + std::to_string(id) + " AND state='held'"
			: "UPDATE lv_vault SET state='dismissed', closed_at=" + std::to_string(Now()) + ", lease_owner=NULL, lease_until=NULL WHERE id=" + std::to_string(id) + " AND state IN ('held','open')";
		const long long n = db.Exec(sql);
		if (n < 0) return "Database error: " + db.LastError();
		if (n == 0) return release ? "Vault #" + a[1] + " is not held" : "Vault #" + a[1] + " is not held or open";
		if (release)
		{
			if (auto key = db.Query("SELECT player_key FROM lv_vault WHERE id=" + std::to_string(id)); key && !key->empty())
				if (auto it = g_players.find(Opt(key->front(), 0)); it != g_players.end())
					it->second.next_check = 0; // online here: returned within a few seconds
			return "Vault #" + a[1] + " released: returned at the player's next login (or now, if online)";
		}
		return "Vault #" + a[1] + " dismissed";
	}

	std::string CmdPending(const std::vector<std::string>& a)
	{
		if (a.size() < 2) return "Usage: LogoutVaults.Pending <SteamID64>";
		const std::string key = Lower(a[1]);
		Db& db = AdminDb();
		auto rows = db.Query("SELECT v.id, v.state, v.created_at, IF(v.map_name='', v.server_name, v.map_name), "
			"(SELECT COUNT(*) FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending'), v.survivor_id FROM lv_vault v WHERE v.player_key='" + db.Esc(key) +
			"' AND v.state IN ('pending_save','open','held') ORDER BY v.created_at");
		if (!rows) return "Database error: " + db.LastError();
		if (rows->empty()) return "Nothing waiting for " + key;
		const std::uint64_t survivor = OnlineSurvivor(key);
		std::string out = "Waiting for " + key + ":";
		for (const auto& r : *rows)
		{
			out += "\n#" + Opt(r, 0) + " " + Opt(r, 1) + " from " + Opt(r, 3) + ", " + Opt(r, 4) + " item(s)";
			if (survivor && !Opt(r, 5).empty() && Opt(r, 5) != std::to_string(survivor))
				out += " (belongs to another character of this player)";
		}
		return out;
	}

	// The admin who ran a console command (null for RCON), for commands that act on their own character.
	AShooterPlayerController* g_console_pc = nullptr;

	// LogoutVaults.Probe roundtrip: for every item the admin carries or wears, encode -> decode ->
	// encode again and compare the two byte strings. Changes nothing in the game (the decoded copy is
	// discarded). Use it to check a new item type or server build before relying on it.
	std::string CmdRoundtrip(AShooterPlayerController* pc)
	{
		if (!pc) return "LogoutVaults.Probe roundtrip: run it from the in-game admin console (it tests your own inventory)";
		std::string why;
		if (!Codec::detail::Ready(why)) return "LogoutVaults.Probe roundtrip: " + why;
		AShooterCharacter* character = nullptr;
		UPrimalInventoryComponent* inv = ReadyInventory(pc, &character);
		if (!inv) return "LogoutVaults.Probe roundtrip: no inventory (alive and spawned?)";

		std::vector<UPrimalItem*> items;
		std::unordered_set<UPrimalItem*> seen;
		for (UPrimalItem* item : inv->InventoryItemsField()) if (item && seen.insert(item).second) items.push_back(item);
		for (UPrimalItem* item : inv->EquippedItemsField()) if (item && seen.insert(item).second) items.push_back(item);

		const auto started = std::chrono::steady_clock::now();
		int passed = 0, differed = 0, failed = 0, skipped = 0;
		std::string lines;
		for (UPrimalItem* item : items)
		{
			if (item->bIsEngram().Get()) { ++skipped; continue; }
			const std::string cls = ShortClassName(ToStd(ArkApi::IApiUtils::GetItemBlueprint(item)));
			std::string first, second, error;
			const auto t0 = std::chrono::steady_clock::now();
			std::string result;
			if (!Codec::Encode(item, first, error)) { ++failed; result = "FAIL encode: " + error; }
			else if (std::unique_ptr<FItemNetInfo, decltype(&Codec::Free)> info(
				Codec::Decode(first, error), &Codec::Free); info)
			{
				const bool same_class = info->ItemArchetypeField().uClass == item->ClassField();
				const bool re = Codec::EncodeInfo(info.get(), second, error);
				if (!re) { ++failed; result = "FAIL re-encode: " + error; }
				else if (first != second)
				{
					++differed;
					size_t at = 0;
					while (at < first.size() && at < second.size() && first[at] == second[at]) ++at;
					result = "DIFF at byte " + std::to_string(at) + " (sizes " + std::to_string(first.size()) + "/" + std::to_string(second.size()) + ")";
				}
				else
				{
					++passed;
					result = std::string("ok") + (same_class ? "" : " (class differs!)");
				}
			}
			else { ++failed; result = "FAIL decode: " + error; }
			const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
			lines += "\n  " + cls + " x" + std::to_string(item->ItemQuantityField()) + ": " + result + ", " +
				std::to_string(first.size()) + " bytes, " + std::to_string(us / 1000.0).substr(0, 5) + " ms";
		}
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
		std::string out = "LogoutVaults.Probe roundtrip (" + Codec::NativesReport() + "): " + std::to_string(passed) + " ok, " +
			std::to_string(differed) + " differ, " + std::to_string(failed) + " failed, " + std::to_string(skipped) + " skipped, " +
			std::to_string(ms) + " ms" + lines;
		Log::GetLog()->info("{}", out);
		return out;
	}

	std::string Dispatch(const std::string& body)
	{
		const auto a = Words(body);
		if (a.empty()) return {};
		const std::string cmd = Lower(a[0]);
		try
		{
			if (cmd == "logoutvaults.reload") return Reload();
			if (!g_alive) return "LogoutVaults is not running (check ArkApi.log, fix config.json, then LogoutVaults.Reload)";
			if (!g_world_ready) return "LogoutVaults: the map is still loading";
			if (cmd == "logoutvaults.status") return CmdStatus();
			if (cmd == "logoutvaults.held") return CmdHeld();
			if (cmd == "logoutvaults.show") return CmdShow(a);
			if (cmd == "logoutvaults.release") return CmdSetState(a, true);
			if (cmd == "logoutvaults.dismiss") return CmdSetState(a, false);
			if (cmd == "logoutvaults.pending") return CmdPending(a);
			if (cmd == "logoutvaults.reopen") return CmdReopen(a);
			if (cmd == "logoutvaults.probe")
			{
				const std::string mode = a.size() > 1 ? Lower(a[1]) : std::string();
				if (mode == "roundtrip") return CmdRoundtrip(g_console_pc);
				return Codec::Probe();
			}
			if (cmd == "logoutvaults.import") return "LogoutVaults.Import is ASA only";
		}
		catch (const std::exception& e)
		{
			return std::string("Error: ") + e.what();
		}
		return {};
	}

	const wchar_t* kCommands[] = { L"LogoutVaults.Status", L"LogoutVaults.Held", L"LogoutVaults.Show", L"LogoutVaults.Release",
		L"LogoutVaults.Dismiss", L"LogoutVaults.Pending", L"LogoutVaults.Reopen", L"LogoutVaults.Probe" };

	void OnRcon(RCONClientConnection* conn, RCONPacket* packet, UWorld*)
	{
		FString reply = ToF(Dispatch(ToStd(packet->Body)));
		conn->SendMessageW(packet->Id, 0, &reply);
	}

	void OnConsole(APlayerController* player, FString* cmd, bool)
	{
		auto* pc = static_cast<AShooterPlayerController*>(player);
		if (!pc || !cmd || !pc->bIsAdmin().Get())
			return;
		g_console_pc = pc;
		const FString msg = ToF(Dispatch(ToStd(*cmd)));
		g_console_pc = nullptr;
		ArkApi::GetApiUtils().SendServerMessage(pc, FLinearColor(0.4f, 1.0f, 0.4f, 1.0f), L"{}", *msg);
	}
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------

DECLARE_HOOK(AShooterGameMode_Logout, void, AShooterGameMode*, AController*);
DECLARE_HOOK(AShooterGameMode_SaveWorld, void, AShooterGameMode*, bool);
DECLARE_HOOK(AShooterCharacter_Die, bool, AShooterCharacter*, float, FDamageEvent*, AController*, AActor*);

void Hook_AShooterGameMode_Logout(AShooterGameMode* gm, AController* exiting)
{
	std::optional<PendingStore> pending;
	try
	{
		if (g_alive && g_world_ready && g_codec && g_cfg.store_on_logout)
		{
			const bool shutdown = ShuttingDown();
			if (!shutdown || g_cfg.store_on_shutdown)
				pending = Store(static_cast<AShooterPlayerController*>(exiting), shutdown);
		}
		if (exiting)
		{
			const std::string key = KeyOf(exiting);
			if (auto it = g_players.find(key); it != g_players.end())
			{
				// Leaving mid-restore: what was given back is recorded (and was just stored again
				// above); the rest stays pending in its vault.
				if (!it->second.queue.empty())
				{
					it->second.queue.clear();
					FinishRestore(key, it->second);
				}
				if (!it->second.busy)
					g_players.erase(it);
			}
			// Transferred out: the character took its returned items along. If this map stopped before saving,
			// they would come out of the vault a second time.
			if (static_cast<AShooterPlayerController*>(exiting)->bIsTransferringCharacterField())
				for (auto& pending : g_returned)
					if (!pending.submitted && pending.ack.player_key == key)
						RecordReturned(pending);
		}
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->error("LogoutVaults: logout hook error: {}", e.what());
	}
	catch (...)
	{
		Log::GetLog()->error("LogoutVaults: logout hook error: unknown exception");
	}
	AShooterGameMode_Logout_original(gm, exiting);
	if (pending)
	{
		try
		{
			FinishStore(*pending);
		}
		catch (const std::exception& e)
		{
			Log::GetLog()->error("LogoutVaults: logout hook error after logout: {}", e.what());
		}
		catch (...)
		{
			Log::GetLog()->error("LogoutVaults: logout hook error after logout: unknown exception");
		}
	}
}

void Hook_AShooterGameMode_SaveWorld(AShooterGameMode* gm, bool force_wait)
{
	AShooterGameMode_SaveWorld_original(gm, force_wait);
	try
	{
		if (g_alive && g_world_ready)
			AfterWorldSave();
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->error("LogoutVaults: save hook error: {}", e.what());
	}
	catch (...)
	{
		Log::GetLog()->error("LogoutVaults: save hook error: unknown exception");
	}
}

// ---------------------------------------------------------------------------------------------
// Death recovery
// ---------------------------------------------------------------------------------------------

namespace
{
	std::unordered_map<std::string, long long> g_last_death_store; // cooldown against repeated deaths

	bool InAnyGroup(const std::vector<std::string>& wanted, const std::unordered_set<std::string>& groups)
	{
		return std::ranges::any_of(wanted, [&](const std::string& g) { return groups.contains(Lower(g)); });
	}

	// Called at the start of AShooterCharacter::Die, before the game moves the inventory to the body. Stores the
	// categories this player's groups allow. The vault comes back through the normal return path once the same
	// character has a living body again. Returns the player's key when something was stored, else empty.
	std::string StoreDeath(AShooterCharacter* character)
	{
		if (!character || !g_cfg.death.enabled || !g_alive || !g_world_ready || !g_codec || ShuttingDown())
			return {};
		AController* controller = character->ControllerField();
		if (!controller)
			return {}; // a sleeping body or a creature-controlled character
		const std::string key = KeyOf(controller);
		if (!IsSteamId(key))
			return {};
		auto* pc = static_cast<AShooterPlayerController*>(controller);
		if (pc->GetPlayerCharacter() != character)
			return {};
		const long long now = Now();
		if (const auto last = g_last_death_store.find(key);
			last != g_last_death_store.end() && now - last->second < g_cfg.death.cooldown_seconds)
		{
			Log::GetLog()->info("LogoutVaults: {} died {} s after the last death save; items stay on the body", key, now - last->second);
			Tell(pc, "You died too recently for your items to be saved again. They are on your body.");
			return {};
		}
		std::unordered_set<std::string> groups{ "default" };
		if (const auto perms = PermissionsApi::Resolve(); perms.status == PermissionsApi::Status::Ready)
		{
			const TArray<FString> player_groups = perms.get_player_groups(std::stoull(key));
			for (const FString& g : player_groups)
				groups.insert(Lower(ToStd(g)));
		}
		int categories = 0;
		if (InAnyGroup(g_cfg.death.equipped_groups, groups)) categories |= kDeathEquipped;
		if (InAnyGroup(g_cfg.death.hotbar_groups, groups)) categories |= kDeathHotbar;
		if (InAnyGroup(g_cfg.death.inventory_groups, groups)) categories |= kDeathInventory;
		if (!categories)
			return {};
		auto pending = Store(pc, false, categories);
		if (!pending)
			return {};
		const std::string journal_id = pending->journal.id;
		const size_t count = FinishStore(*pending);
		if (!count)
			return {};
		g_last_death_store[key] = now;
		g_players[key].next_check = 0; // look for the vault as soon as a living body is ready
		Log::GetLog()->info("LogoutVaults: saved {} item stack(s) of {} at death in journal {} (equipped {}, hotbar {}, inventory {})",
			count, key, journal_id, (categories & kDeathEquipped) != 0, (categories & kDeathHotbar) != 0, (categories & kDeathInventory) != 0);
		Tell(pc, std::to_string(count) + " item stack(s) were saved and return when you respawn. Anything else is on your body.");
		return key;
	}
}

bool Hook_AShooterCharacter_Die(AShooterCharacter* character, float damage, FDamageEvent* event, AController* killer, AActor* causer)
{
	std::string stored;
	try { stored = StoreDeath(character); }
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: death recovery failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: death recovery failed: unknown exception"); }
	const bool died = AShooterCharacter_Die_original(character, damage, event, killer, causer);
	if (!died && !stored.empty())
	{
		try
		{
			// The game did not kill the character after all: the items return on the next check.
			Log::GetLog()->info("LogoutVaults: death of {} did not happen; returning the saved items", stored);
			g_last_death_store.erase(stored);
		}
		catch (...) {}
	}
	return died;
}

// ---------------------------------------------------------------------------------------------
// Timer, config, load / unload
// ---------------------------------------------------------------------------------------------

namespace
{
	const char* kHookLogout = "AShooterGameMode.Logout";
	const char* kHookSave = "AShooterGameMode.SaveWorld";
	const char* kHookDie = "AShooterCharacter.Die";

	DbConfig ToDbConfig(const DbSettings& s) { return DbConfig{ s.host, s.port, s.user, s.password, s.database, s.ssl }; }

	void OnWorldReady()
	{
		g_map = MapName();
		g_server = !g_cfg.server_name.empty() ? g_cfg.server_name : g_map;
		g_started_at = Now();
		g_session = g_server + ":" + std::to_string(g_started_at) + ":" + std::to_string(GetCurrentProcessId());
		g_codec = Codec::Available(g_codec_why);
		if (!g_codec)
			Log::GetLog()->warn("LogoutVaults: {}. Nothing is stored at logout; only items that can be rebuilt from class + quantity are returned.", g_codec_why);
		std::error_code ec;
		fs::create_directories(JournalDir() / "acks", ec);
		if (!g_worker)
		{
			g_worker = std::make_unique<DbWorker>(ToDbConfig(g_cfg.db));
			g_worker->Start();
		}
		g_save_file = FindSaveFile();
		g_save_seen = FileUnixTime(g_save_file);
		g_boot_save_seen = LastSaveBeforeStart();
		if (g_save_file.empty())
			Log::GetLog()->warn("LogoutVaults: no save file for {} under Saved\\SavedArks yet, looking again every minute (a new map has none before its first save). Until then only saves through SaveWorld are noticed. If it stays missing, set SaveFile in config.json", g_map);
		PostSchemaAndRecovery();
		Log::GetLog()->info("LogoutVaults: running as \"{}\" (database: {}@{}:{}, save file: {}, last saved before this start: {})", g_server, g_cfg.db.database, g_cfg.db.host, g_cfg.db.port,
			g_save_file.empty() ? std::string("not found") : g_save_file.string(), UtcText(g_boot_save_seen));
	}

	void Tick()
	{
		if (!g_alive)
			return;
		if (!g_world_ready)
		{
			if (ArkApi::GetApiUtils().GetStatus() != ArkApi::ServerStatus::Ready || !ArkApi::GetApiUtils().GetWorld())
				return;
			g_world_ready = true;
			OnWorldReady();
		}
		++g_tick;
		g_queue.Drain();
		const long long now = Now();

		std::unordered_set<std::string> online;
		ForEachPlayer([&](AShooterPlayerController* pc)
		{
			const std::string key = KeyOf(pc);
			if (!IsSteamId(key))
				return;
			online.insert(key);
			PlayerState& p = g_players[key];
			if (!ReadyInventory(pc)) { p.ready_since = 0; return; }
			if (p.ready_since == 0) p.ready_since = now;
			if (!p.queue.empty())
			{
				std::string error;
				try { StepRestore(key, p); }
				catch (const std::exception& e) { error = e.what(); }
				catch (...) { error = "unknown exception"; }
				if (!error.empty())
					Log::GetLog()->error("LogoutVaults: returning items to {} failed: {}", key, error);
				// The error came with the last item: finish, or this player's vaults stay blocked on this map.
				if (p.busy && p.queue.empty())
					FinishRestore(key, p);
				return;
			}
			if (!p.busy && now - p.ready_since >= g_cfg.restore_delay_seconds && now >= p.next_check)
				StartRestore(key, false);
		});
		std::erase_if(g_players, [&](const auto& kv) { return !online.contains(kv.first) && !kv.second.busy; });

		if (g_tick % 10 == 0)
			for (const Ack& a : std::vector<Ack>(g_unacked))
				PostAck(a);
		// Any save of this map (autosave, shutdown save, saveworld) changes the save file.
		if (g_tick % 5 == 0)
		{
			if (g_save_file.empty() && g_tick % 60 == 0)
				g_save_file = FindSaveFile();
			if (const long long t = FileUnixTime(g_save_file); t > g_save_seen)
			{
				g_save_seen = t;
				if (!g_unsaved.empty() || !g_returned.empty())
					AfterWorldSave(t);
			}
		}
		if (g_tick % 60 == 0 && !g_recovered)
			PostSchemaAndRecovery(); // the database was unreachable at map start
		if (g_tick % 300 == 0)
			RetrySavedJournals();
		if (g_tick % 60 == 30)
			g_worker->Post([](Db& db) { StoreUnstored(db); }); // other maps may be waiting for them
		if (g_tick % 3600 == 60)
			PostMaintenance();
	}

	Settings ReadConfig()
	{
		const fs::path path = PluginDir() / "config.json";
		std::ifstream file(path);
		if (!file.is_open())
			throw std::runtime_error("Can't open " + path.string());
		Settings s = ParseSettings(nlohmann::json::parse(file, nullptr, true, true));
		for (const auto& w : s.warnings)
			Log::GetLog()->warn("LogoutVaults config: {}", w);
		return s;
	}

	void RegisterChatCommands()
	{
		if (g_cfg.vault_command.empty())
			return;
		const std::wstring w = Utf8ToWide(g_cfg.vault_command);
		g_registrations->chat.push_back(PluginGuards::ChatCommand(FString(w.c_str()), &CmdVault));
	}

	void UnregisterChatCommands()
	{
		g_registrations->chat.clear();
	}

	void StopRegistrations()
	{
		UnregisterChatCommands();
		g_registrations->runtime.clear();
		g_registrations->hooks.clear();
	}

	bool Start()
	{
		try
		{
			// Both hooks are required: logout stores the items, and the save hook is the only thing that
			// commits the logout journals. A failed SetHook throws, and the catch below undoes the rest.
			auto& hooks = g_registrations->hooks;
			hooks.emplace_back(kHookLogout, &Hook_AShooterGameMode_Logout, &AShooterGameMode_Logout_original);
			hooks.emplace_back(kHookSave, &Hook_AShooterGameMode_SaveWorld, &AShooterGameMode_SaveWorld_original);
			// Optional: without it only death recovery is unavailable.
			try { hooks.emplace_back(kHookDie, &Hook_AShooterCharacter_Die, &AShooterCharacter_Die_original); }
			catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: death recovery unavailable: {}", e.what()); }
			auto& runtime = g_registrations->runtime;
			for (const wchar_t* c : kCommands)
			{
				runtime.push_back(PluginGuards::RconCommand(c, &OnRcon));
				runtime.push_back(PluginGuards::ConsoleCommand(c, &OnConsole));
			}
			RegisterChatCommands();
			g_world_ready = false;
			g_recovered = false;
			g_tick = 0;
			g_alive = true;
			runtime.push_back(PluginGuards::TimerCallback(L"LogoutVaults_Tick", &Tick));
			return true;
		}
		catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: startup failed: {}", e.what()); }
		catch (...) { Log::GetLog()->error("LogoutVaults: startup failed"); }
		g_alive = false;
		StopRegistrations();
		return false;
	}

	std::string Reload()
	{
		Settings next;
		try
		{
			next = ReadConfig();
		}
		catch (const std::exception& e)
		{
			Log::GetLog()->error("LogoutVaults: config reload failed: {}", e.what());
			return std::string("LogoutVaults: reload failed - ") + e.what() + (g_alive ? " (previous settings still active)" : "");
		}
		if (!g_alive)
		{
			g_cfg = std::move(next);
			return Start() ? "LogoutVaults: config loaded, plugin started" :
				"LogoutVaults: startup failed, see ArkApi.log";
		}
		const bool db_changed = !SameDb(ToDbConfig(g_cfg.db), ToDbConfig(next.db));
		const bool name_changed = next.server_name != g_cfg.server_name;
		UnregisterChatCommands();
		g_cfg = std::move(next);
		RegisterChatCommands();
		if (db_changed)
		{
			g_admin_db.reset();
			if (g_world_ready && g_worker)
			{
				g_worker->Stop();
				g_worker = std::make_unique<DbWorker>(ToDbConfig(g_cfg.db));
				g_worker->Start();
				g_recovered = false;
				PostSchemaAndRecovery(); // the new database may not have the tables yet
			}
		}
		std::string text = "LogoutVaults: config reloaded";
		if (!g_cfg.warnings.empty()) text += " with " + std::to_string(g_cfg.warnings.size()) + " warning(s), see ArkApi.log";
		if (name_changed) text += ". ServerName changes apply after a restart";
		Log::GetLog()->info("{}", text);
		return text;
	}

}

extern "C" __declspec(dllexport) void Plugin_Init()
{
	Log::Get().Init(PROJECT_NAME);
	NoteSaveTimes(); // before the game opens the save file

	// Registered first and kept even if config.json is broken, so it can be fixed without a restart.
	g_registrations = std::make_unique<Registrations>();
	g_registrations->reload.push_back(PluginGuards::RconCommand(L"LogoutVaults.Reload", &OnRcon));
	g_registrations->reload.push_back(PluginGuards::ConsoleCommand(L"LogoutVaults.Reload", &OnConsole));

	try
	{
		g_cfg = ReadConfig();
		if (const fs::path file = Utf8ToWide(g_cfg.save_file); !file.empty())
			g_load_save_times.emplace(file.wstring(), FileUnixTime(file));
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->critical("LogoutVaults: config error, plugin not started: {}", e.what());
		Log::GetLog()->critical("LogoutVaults: fix config.json and run LogoutVaults.Reload");
		return;
	}
	Start();
}

extern "C" __declspec(dllexport) void Plugin_Unload()
{
	g_registrations.reset(); // removes every hook, command and callback
	if (!g_alive)
		return;
	g_alive = false;

	// Restores in progress keep their items pending (the lease runs out); queued writes finish first.
	if (g_worker)
	{
		g_worker->Stop();
		g_worker.reset();
	}
	g_queue.Clear();
	g_admin_db.reset();
	g_unstored.clear();
	g_players.clear();
	g_returned.clear();
	g_last_death_store.clear();
}
