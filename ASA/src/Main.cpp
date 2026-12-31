// LogoutVaults - logout vaults for ARK: Survival Ascended (AsaApi).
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

#include <API/ARK/Ark.h>
#include <Logger/Logger.h>
#include <json.hpp>

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "VaultLogic.h"
#include "Database.h"
#include "Schema.h"
#include "PermissionsApi.h"
#include "ItemCodec.h"
#include "PetTravel.h"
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
		long long travel_arrived_at = 0;
		std::uint64_t travel_arrived_survivor = 0;
		const char* travel_trace_next_tick = nullptr; // one snapshot after the body is ready or the return has run
		bool busy = false;              // lookup or restore running
		bool manual = false;            // started by the vault command
		bool told_waiting = false;
		bool told_unavailable = false; // the player knows the database is out; cleared by the next lookup that works
		bool told_blocked = false;
		bool waiting_travel_save = false;
		std::vector<PendingItem> queue; // items still to give back
		std::vector<long long> done;
		std::vector<long long> travel_done; // items now on the character: recorded once the world is saved with them
		std::vector<long long> travel_source_only;
		std::vector<long long> pets_not_here; // pets this map didn't let out: free for any map again
		int pets_disallowed = 0;        // of those, refused because of their class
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
		std::vector<long long> travel_source_only;
		std::vector<long long> pets_not_here;
	};

	Settings g_cfg;
	std::unique_ptr<DbWorker> g_worker;
	GameQueue g_queue;
	std::unique_ptr<Db> g_admin_db;      // game thread only (admin commands)

	bool g_alive = false;
	bool g_world_ready = false;
	bool g_codec = false;
	bool g_travel_hooks = false;
	bool g_travel_schema_ready = false;
	bool g_recovered = false;            // every step of the recovery at map start reached the database
	bool g_save_hook_installed = false;
	bool g_travel_upload_installed = false;
	std::atomic<DWORD> g_game_thread_id{0};
	std::string g_codec_why;
	std::string g_server;                // ServerName, or the map name
	std::string g_map;
	std::string g_session;               // server:start:pid, lease owner and pending_save owner
	long long g_tick = 0;
	long long g_seq = 0;
	bool g_db_down_logged = false;

	std::unordered_map<std::string, PlayerState> g_players;
	// Vaults holding a pet whose class this map refuses to deploy: not tried again here on its own until a restart.
	std::unordered_set<long long> g_disallowed_pet_vaults;
	// Arrivals by transfer whose first vault lookup hasn't succeeded yet. PlayerState goes at logout, so without this
	// a player who drops right after arriving would never get the travel vaults on this map.
	struct Arrival { long long at = 0; std::uint64_t survivor = 0; };
	std::unordered_map<std::string, Arrival> g_arrivals;
	struct TravelStage
	{
		FWeakObjectPtr terminal;
		std::string journal_id;
		std::uint64_t survivor_id = 0;
		long long return_at = 0;
		bool has_pets = false;
		long long pet_submitted_at = 0;
		std::vector<std::string> extra_journals; // restricted items staged later at the same terminal (travel prompt)
	};
	std::unordered_map<std::string, TravelStage> g_travel_stages;
	struct TravelPromptState
	{
		FWeakObjectPtr controller;
		FWeakObjectPtr terminal;
		long long sent_at = 0;   // explanation sent (re-ask suppression counts from here)
		bool pending = false;    // explanation sent, prompt shown or about to be, no answer yet
		bool shown = false;      // stock prompt sent to the client
		std::chrono::steady_clock::time_point show_at{};
	};
	std::unordered_map<std::string, TravelPromptState> g_travel_prompts;
	bool g_travel_prompt_installed = false;
	constexpr long long kTravelPromptAnswerSeconds = 120;
	std::unordered_set<std::string> g_preparing_pets;
	struct DisconnectPets
	{
		FWeakObjectPtr controller;
		std::unordered_set<std::uint64_t> pods;
	};
	std::unordered_map<AShooterPlayerController*, DisconnectPets> g_disconnect_pets;
	// Shoulder pets ARK dropped shortly before logout capture ran. The Drakeling's BPCanMountOnCharacter
	// returns false without a ShooterPlayerController (and DLC check), so ARK clears it from the shoulder
	// while the player disconnects, before controller cleanup. Recorded from ClearMountedDino.
	struct RecentShoulderClear
	{
		FWeakObjectPtr character;
		FWeakObjectPtr pet;
		PetAttachment slot = PetAttachment::PrimaryShoulder;
		std::chrono::steady_clock::time_point at;
		bool without_controller = false;
	};
	std::vector<RecentShoulderClear> g_recent_shoulder_clears;
	// A clear counts as part of the logout when the survivor had no controller any more, or when it came
	// right before capture. A pet the player set down themselves (controller present, seconds earlier) is
	// left where it is (2026-11-30: a Hesperornis swapped off 14.7 s before logout was captured by mistake).
	constexpr double kRecentShoulderClearSeconds = 15.0;
	constexpr double kLogoutShoulderClearSeconds = 2.0;
	// Ascension: the game takes shoulder pets off within the minute between the boss kill and the forced upload.
	constexpr double kAscensionShoulderClearSeconds = 120.0;
	std::unordered_map<std::string, std::string> g_boss_held_journals; // journal ID -> player key
	std::unordered_set<std::string> g_boss_release_requested;
	bool g_boss_hooks = false;
	UClass* g_boss_recipe = nullptr;
	UClass* g_boss_teleporter = nullptr;
	UClass* g_boss_arena_manager = nullptr;
	// King Titan (Extinction) uses its own tribute and arena classes and does not teleport anyone: the fight
	// starts where the survivors stand, and the arena is every player within TeleportActorsGatherRadius of
	// BossArenaCenterLoc. The regional Titans (teleport to an open-world spot, no ascension) are not held.
	UClass* g_ex_boss_recipe = nullptr;          // PrimalItem_BossTributeEX (King Titan recipes are filtered by name)
	UClass* g_ex_boss_arena_manager = nullptr;   // BossArenaManager_FZ
	struct BossAscensionUpload
	{
		FWeakObjectPtr body;
		FWeakObjectPtr controller;
		bool requested = false;
		bool succeeded = false;
	};
	struct BossMember
	{
		std::string journal;
		std::uint64_t survivor = 0;
		bool entered = false;
		bool died = false;
		bool respawned = false;
		bool teleported_home = false;
		bool release = false;
		FWeakObjectPtr dead_body;
		BossAscensionUpload ascension;
		long long out_of_mission_since = 0;
	};
	struct BossAttempt
	{
		FWeakObjectPtr initiator;
		FWeakObjectPtr terminal;
		FWeakObjectPtr manager;
		std::unordered_map<std::string, BossMember> members;
		long long requested = 0;
		long long first_countdown = 0;
		long long entered_at = 0;
		double requested_game_time = 0;
		double arena_generation = 0;
		bool awaiting_logged = false;
		bool return_logged = false;
		bool mission = false;         // Lost Colony: the tribute starts a mission, not an obelisk arena
	};
	std::vector<BossAttempt> g_boss_attempts;
	constexpr long long kTekCaveHeldReturnAt = (std::numeric_limits<long long>::max)();
	struct TekCaveMember
	{
		std::uint64_t survivor = 0;
		double generation = 0;
		std::string journal;
		FWeakObjectPtr dead_body;
		BossAscensionUpload ascension;
		bool in_overseer_arena = false;
		bool died = false;
		bool release = false;
		bool releasing = false;
		bool mission = false;      // Genesis 1 / Lost Colony final fight: held from mission entry, same release rules
		long long held_at = 0;
		long long out_of_mission_since = 0;
		bool ascends = false;      // Master Controller / Lost Colony; Moeder ends without ascension
	};
	std::unordered_map<std::string, TekCaveMember> g_tek_cave_members;
	bool g_mission_hooks = false;
	// This map's download rules (PreventDownloadItems / PreventDownloadDinos): vaults created on other maps are not
	// returned here while items are blocked; vaults from other maps holding pets are not returned while creatures are.
	bool g_block_foreign_items = false;
	bool g_block_foreign_pets = false;

	void ReadDownloadRules()
	{
		auto* gm = AsaApi::GetApiUtils().GetShooterGameMode();
		auto* gs = gm ? static_cast<AShooterGameState*>(gm->GameStateField().Get()) : nullptr;
		g_block_foreign_items = (gm && gm->PreventDownloadItemsField()) || (gs && gs->bPreventDownloadItemsField());
		g_block_foreign_pets = g_block_foreign_items || (gm && gm->PreventDownloadDinosField()) || (gs && gs->bPreventDownloadDinosField());
		if (g_block_foreign_items || g_block_foreign_pets)
			Log::GetLog()->info("LogoutVaults: this map blocks downloads ({}); vaults from other maps are not returned here",
				g_block_foreign_items ? "items and creatures" : "creatures");
	}
	constexpr long long kMissionHoldFallbackSeconds = 2 * 3600; // longest fight is 3600 s; no return seen = release
	constexpr long long kOutOfMissionSeconds = 30;               // aborted countdown or failure without a return teleport
	std::unordered_set<std::uint64_t> g_tek_cave_seen;
	UClass* g_tek_cave_class = nullptr;
	UClass* g_overseer_teleporter_class = nullptr;
	FWeakObjectPtr g_tek_cave_manager;
	double g_tek_cave_generation = 0;
	bool g_tek_cave_door_closed = false;
	bool g_tek_cave_upload_hooks = false;
	constexpr long long kTravelWindowSeconds = 120;
	constexpr long long kTravelCloseGraceSeconds = 3;
	struct UnsavedJournal
	{
		std::string id;
		long long created_at = 0;
		bool travel = false;
		TravelSaveTime upload_until{};
	};
	std::vector<UnsavedJournal> g_unsaved; // journals written since the last world save
	std::unordered_set<std::string> g_claimed_travel_journals;
	std::optional<TravelSaveTime> g_first_travel_claim;
	std::optional<TravelSaveTime> g_last_travel_save_attempt;
	bool g_travel_claim_check_pending = false;
	std::uint64_t g_travel_save_generation = 0;
	fs::path g_save_file;                  // this map's .ark save file (found at start)
	long long g_save_seen = 0;             // last save-file write time seen (unix seconds)
	std::unordered_map<std::wstring, long long> g_load_save_times; // write times of the save files when the plugin was loaded
	long long g_boot_save_seen = 0;        // last save before this start: what recovery compares old journals with
	long long g_started_at = 0;            // when this session started (unix seconds)
	std::uint64_t g_travel_save_hook_stamp = 0; // this write was already evaluated by the synchronous hook
	// A save only counts for a logout that happened at least this long before the save file was
	// written: an asynchronous save may have taken its snapshot before the logout.
	constexpr long long kSaveMarginSeconds = 60;
	std::vector<Ack> g_unacked;          // restore results the database hasn't taken yet
	struct TravelAck
	{
		Ack ack;
		long long returned_at = 0;
		bool submitted = false;
	};
	std::vector<TravelAck> g_travel_acks; // items returned here that wait for a world save (logout vaults too)
	// Everything registered with the API. Destroying an entry removes its hook, command or callback
	// (PluginGuards.h), so a failed start, a reload and Plugin_Unload can't leave anything behind.
	struct Registrations
	{
		std::vector<PluginGuards::Registration> reload;   // LogoutVaults.Reload: kept while config.json is broken
		std::vector<PluginGuards::HookGuard> hooks;       // the rest only while the plugin runs
		std::vector<PluginGuards::Registration> runtime;  // admin commands, timer and tick callbacks
		std::vector<PluginGuards::Registration> chat;     // replaced on reload
	};
	std::unique_ptr<Registrations> g_registrations;    // created in Plugin_Init, destroyed in Plugin_Unload

	// -----------------------------------------------------------------------------------------
	// Helpers
	// -----------------------------------------------------------------------------------------

	long long Now() { return static_cast<long long>(std::time(nullptr)); }

	FString ToF(const std::string& s) { return FString::FromStringUTF8(s); }
	std::string ToStd(const FString& s) { return s.ToString(); }

	std::string KeyOf(AController* pc)
	{
		return pc ? Lower(ToStd(AsaApi::IApiUtils::GetEOSIDFromController(pc))) : std::string();
	}

	AShooterPlayerController* FindOnline(const std::string& key) { return AsaApi::GetApiUtils().FindPlayerFromEOSID(ToF(key)); }

	fs::path PluginDir() { return fs::path(AsaApi::Tools::GetCurrentDir()) / "ArkApi" / "Plugins" / PROJECT_NAME; }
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
		AsaApi::GetApiUtils().SendServerMessage(pc, color, L"{}", *msg);
	}

	template <typename Fn>
	void ForEachPlayer(Fn&& fn)
	{
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		if (!world)
			return;
		for (TWeakObjectPtr<APlayerController> weak : world->PlayerControllerListField())
			if (auto* pc = static_cast<AShooterPlayerController*>(weak.Get()))
				fn(pc);
	}

	std::string MapName()
	{
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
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
		const TArray<FString> groups = perms.functions->get_player_groups(ToF(key));
		for (const FString& g : groups)
			if (Lower(ToStd(g)) == Lower(g_cfg.required_permission))
				return true;
		return false;
	}

	// Chibis are skin items (PrimalItemSkin_ChibiDino_Base, mod ones too) but unique, levelled pets: the game
	// does not give them back like unlocked cosmetics, so they are vaulted and returned like ordinary items.
	bool IsChibi(UObject* item_or_default)
	{
		return PetTravel::Read<double>(item_or_default, L"ChibiXP").has_value();
	}

	bool IsSkinClass(UClass* cls)
	{
		if (!cls)
			return false;
		auto* cdo = static_cast<UPrimalItem*>(cls->GetDefaultObject(true));
		return cdo && cdo->bIsItemSkin().Get() && !IsChibi(cdo);
	}

	UPrimalInventoryComponent* ReadyInventory(AShooterPlayerController* pc, AShooterCharacter** out_character = nullptr,
		bool allow_dying = false)
	{
		if (!pc || pc->bIsTransferringCharacterField())
			return nullptr;
		AShooterCharacter* character = pc->GetPlayerCharacter();
		// IsDead() is IsDeadOrDying(): already true when Die() starts, which is when death recovery stores.
		if (!character || (!allow_dying && character->IsDead()))
			return nullptr;
		if (out_character)
			*out_character = character;
		return character->MyInventoryComponentField();
	}

	bool VerboseTravelLogging()
	{
		return GetCurrentThreadId() == g_game_thread_id.load(std::memory_order_relaxed) &&
			g_alive && g_world_ready && g_cfg.verbose_travel_logging;
	}

	void TraceTravelInventory(AShooterPlayerController* pc, const char* phase, std::optional<int> result = {}) noexcept
	{
		if (!pc || !VerboseTravelLogging())
			return;
		try
		{
			using Json = nlohmann::json;
			const std::string player = KeyOf(pc);
			if (!IsEosId(player))
				return;
			// ReadyInventory skips transferring bodies. Inspect the body the controller has at this phase.
			auto* character = pc->GetPlayerCharacter();
			auto* inv = character ? character->MyInventoryComponentField() : nullptr;
			Json trace = { {"phase", phase}, {"server", g_server}, {"player", player},
				{"survivor", character ? character->GetLinkedPlayerDataID() : 0},
				{"transferring", pc->bIsTransferringCharacterField()}, {"has_inventory", inv != nullptr} };
			if (result)
				trace["result"] = *result;
			if (auto* status = character ? character->MyCharacterStatusComponentField() : nullptr)
			{
				// Read before calling the per-stack getter so this shows the weight ARK already held.
				constexpr auto weight = EPrimalCharacterStatusValue::Weight;
				trace["carried_weight"] = status->CurrentStatusValuesField()()[weight];
				trace["replicated_carried_weight"] = status->ReplicatedCurrentStatusValuesField()()[weight];
				trace["weight_limit"] = status->MaxStatusValuesField()()[weight];
			}
			if (inv)
			{
				const auto& inventory = inv->InventoryItemsField();
				const auto& equipped = inv->EquippedItemsField();
				auto collect = [&](const auto& items, bool hotbar)
				{
					Json entries = Json::array();
					for (int slot = 0; slot < items.Num(); ++slot)
					{
						auto* item = items[slot];
						if (!item || item->bIsEngram().Get())
							continue;
						const auto& id = item->ItemIDField();
						Json entry = { {"id", {id.ItemID1, id.ItemID2}}, {"class", ToStd(item->ClassField()->NameField().ToString())},
							{"quantity", item->GetItemQuantity()} };
						if (hotbar)
						{
							entry["slot"] = slot;
							entry["held"] = inventory.Contains(item) || equipped.Contains(item);
						}
						else
							entry["stack_weight"] = item->GetItemWeightForInventory(false, false, inv);
						entries.push_back(std::move(entry));
					}
					return entries;
				};
				trace["inventory"] = collect(inventory, false);
				trace["equipped"] = collect(equipped, false);
				trace["hotbar"] = collect(inv->ItemSlotsField(), true);
			}
			Log::GetLog()->info("LogoutVaults: travel trace {}", trace.dump(-1, ' ', false, Json::error_handler_t::replace));
		}
		catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: travel trace {} failed: {}", phase, e.what()); }
		catch (...) { Log::GetLog()->warn("LogoutVaults: travel trace {} failed (unknown exception)", phase); }
	}

	// -----------------------------------------------------------------------------------------
	// Journal files: journal\<id>.lvj (written at logout, world not saved yet), .lvs (a world save
	// followed), acks\<id>.ackj / .acks (restore results the database hasn't taken yet).
	// -----------------------------------------------------------------------------------------

	bool WriteFileDurable(const fs::path& path, const std::string& text, std::string& error)
	{
		const fs::path tmp = path.wstring() + L".tmp";
		const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE) { error = "can't create " + tmp.string(); return false; }
		PluginGuards::UniqueHandle file(h);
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
		if (!a.travel_source_only.empty())
			j["TravelSourceOnly"] = a.travel_source_only;
		if (!a.pets_not_here.empty())
			j["PetsNotHere"] = a.pets_not_here;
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
			a.travel_source_only = j.value("TravelSourceOnly", std::vector<long long>{});
			a.pets_not_here = j.value("PetsNotHere", std::vector<long long>{});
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
		if (j.travel_survivor_id && db.Exec("INSERT INTO lv_travel_stage (vault_id, survivor_id, return_at) VALUES (" +
			vault + "," + std::to_string(j.travel_survivor_id) + "," + std::to_string(j.travel_return_at) + ")") < 0)
			return false;
		if (std::ranges::any_of(j.items, [](const JournalItem& item) { return item.pet.has_value(); }) &&
			db.Exec("INSERT INTO lv_travel_pet_stage (vault_id, boss_hold) VALUES (" + vault + "," +
				std::to_string(j.travel_return_at == kTekCaveHeldReturnAt) + ")") < 0)
			return false;
		for (const auto& item : j.items)
		{
			if (db.Exec("INSERT INTO lv_item (vault_id, slot, class_path, quantity, data) VALUES (" + vault + "," + std::to_string(item.slot) + ",'" +
				db.Esc(item.class_path) + "'," + std::to_string(item.quantity) + "," + Db::Blob(item.data) + ")") < 0)
				return false;
			if (item.pet && db.Exec("INSERT INTO lv_travel_pet (item_id, metadata) VALUES (" +
				std::to_string(db.LastInsertId()) + ",'" + db.Esc(TravelPetToJson(*item.pet).dump()) + "')") < 0)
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

	bool UpdateBossHold(Db& db, const std::string& journal, bool hold, bool ascended = false)
	{
		return db.Exec("UPDATE lv_travel_pet_stage p JOIN lv_vault v ON v.id=p.vault_id "
			"JOIN lv_travel_stage t ON t.vault_id=v.id SET " +
			std::string(hold ? "p.boss_hold=1" : ascended ? "p.boss_hold=0, p.submitted_at=0, t.return_at=-v.created_at, t.restore_server=NULL" :
				"p.boss_hold=0, p.submitted_at=0, t.return_at=UNIX_TIMESTAMP()") +
			" WHERE v.journal_id='" + db.Esc(journal) + "' AND (t.restore_server IS NULL OR t.restore_server=v.server_name)"
			" AND t.return_at>=0" +
			(hold ? "" : " AND p.boss_hold=1")) >= 0;
	}

	bool ForgetBossHold(const std::string& key, const std::string& journal)
	{
		std::error_code ec;
		fs::remove(JournalPath(journal, L".lvboss"), ec);
		if (ec)
		{
			Log::GetLog()->warn("LogoutVaults: could not clear boss hold marker {}: {}", journal, ec.message());
			return false;
		}
		g_boss_held_journals.erase(journal);
		if (auto stage = g_travel_stages.find(key); stage != g_travel_stages.end() && stage->second.journal_id == journal)
			stage->second.return_at = Now();
		if (auto player = g_players.find(key); player != g_players.end())
			player->second.next_check = 0;
		return true;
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
		if (ok && !a.travel_source_only.empty())
			ok = db.Exec("INSERT IGNORE INTO lv_travel_item_source (item_id) SELECT i.id FROM lv_item i "
				"JOIN lv_vault v ON v.id=i.vault_id JOIN lv_travel_stage t ON t.vault_id=v.id "
				"WHERE i.state='pending' AND v.player_key='" + key + "' AND i.id IN (" + IdList(a.travel_source_only) + ")") >= 0;
		// Not bound to this map any more: a negative return_at means "any server", as for ascension vaults.
		if (ok && !a.pets_not_here.empty())
			ok = db.Exec("UPDATE lv_travel_stage t JOIN lv_vault v ON v.id=t.vault_id SET t.restore_server=NULL, t.return_at=-v.created_at "
				"WHERE v.player_key='" + key + "' AND t.restore_server='" + db.Esc(g_server) + "' AND v.id IN (SELECT i.vault_id FROM lv_item i "
				"WHERE i.state='pending' AND i.id IN (" + IdList(a.pets_not_here) + "))") >= 0;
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

	// Keep full Windows file-time precision when verifying a synchronous save.
	std::uint64_t FileWriteStamp(const fs::path& path)
	{
		WIN32_FILE_ATTRIBUTE_DATA data{};
		if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
			return 0;
		return (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
	}

	long long UnixSecondsFromFileStamp(std::uint64_t stamp)
	{
		return stamp < 116444736000000000ULL ? 0 : static_cast<long long>((stamp - 116444736000000000ULL) / 10000000ULL);
	}

	long long FileUnixTime(const fs::path& path)
	{
		return UnixSecondsFromFileStamp(FileWriteStamp(path));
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
		// Boss holds are replayed only until the travel features are ready, not on later retries.
		g_worker->Post([server, session, map, saved_at, started_at,
			boss_holds = g_travel_schema_ready ? decltype(g_boss_held_journals){} : g_boss_held_journals](Db& db)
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
				else if (j->travel_survivor_id && !j->death)
				{
					if (InsertJournal(db, *j, "held") &&
						db.Exec("UPDATE lv_vault SET state='held', note='travel staging interrupted before a confirmed save' "
							"WHERE state='pending_save' AND journal_id='" + db.Esc(j->id) + "'") >= 0)
					{
						fs::rename(p, JournalDir() / "rolled_back" / p.filename(), ec);
						const std::string id = j->id;
						g_queue.Post([id] { Log::GetLog()->warn("LogoutVaults: travel journal {} held for review after an interrupted save", id); });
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
					const long long written_at = FileUnixTime(p);
					if (written_at <= 0 || written_at + kSaveMarginSeconds >= saved_at)
					{
						fs::rename(p, JournalDir() / "rolled_back" / p.filename(), ec);
						continue;
					}
					if (!RenameExt(p, L".acks"))
						continue;
					p.replace_extension(L".acks");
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
				if (db.Exec("UPDATE lv_vault SET state='held', note='travel staging interrupted before a confirmed save' WHERE " +
					mine + " AND EXISTS (SELECT 1 FROM lv_travel_stage t WHERE t.vault_id=lv_vault.id)") < 0)
					return false;
				swept = db.Exec("UPDATE lv_vault SET state='rolled_back', closed_at=UNIX_TIMESTAMP(), note='map stopped before saving' WHERE " +
					mine + " AND NOT EXISTS (SELECT 1 FROM lv_travel_stage t WHERE t.vault_id=lv_vault.id)");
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
			std::unordered_map<std::string, std::string> recovered_boss_owners;
			std::vector<std::pair<std::string, std::string>> completed_boss_holds;
			for (const auto& [id, owner] : boss_holds)
			{
				if (!UpdateBossHold(db, id, true))
				{
					ReportDb(false, "replaying boss pet holds", db.LastError());
					return;
				}
				const auto rows = db.Query("SELECT v.player_key, p.boss_hold FROM lv_vault v JOIN lv_travel_pet_stage p "
					"ON p.vault_id=v.id WHERE v.journal_id='" + db.Esc(id) + "'");
				if (!rows)
				{
					ReportDb(false, "identifying a held pet's owner", db.LastError());
					return;
				}
				if (!rows->empty() && OptI(rows->front(), 1) == 0)
					completed_boss_holds.emplace_back(Opt(rows->front(), 0), id);
				else if (!rows->empty() && owner.empty())
					recovered_boss_owners.emplace(id, Opt(rows->front(), 0));
			}
			ReportDb(problem.empty(), "recovering vaults", problem);
			g_queue.Post([opened, rolled, acks, swept, complete = problem.empty(), recovered_boss_owners = std::move(recovered_boss_owners),
				completed_boss_holds = std::move(completed_boss_holds)]
			{
				for (const auto& [key, id] : completed_boss_holds)
					ForgetBossHold(key, id);
				for (const auto& [id, owner] : recovered_boss_owners)
					if (auto hold = g_boss_held_journals.find(id); hold != g_boss_held_journals.end())
						hold->second = owner;
				g_travel_schema_ready = true;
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

	bool ShuttingDown()
	{
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		return !world || world->bIsTearingDown().Get();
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
		std::chrono::steady_clock::time_point started;
		double encode_ms = 0, journal_ms = 0, before_ms = 0;
	};

	enum class StorePurpose { Logout, Travel, LogoutShoulderPets, Death, Ascension, TekCavePets };
	constexpr int kDeathEquipped = 1, kDeathHotbar = 2, kDeathInventory = 4;
	bool IsUnlevelledChibi(UPrimalItem* item);

	std::optional<PendingStore> Store(AShooterPlayerController* pc, bool at_shutdown, StorePurpose purpose = StorePurpose::Logout,
		bool include_blocked = true, const std::unordered_map<std::uint64_t, TravelPet>* prepared_pods = nullptr,
		const std::unordered_set<std::uint64_t>* excluded_pods = nullptr, bool travel_all = false, int death_categories = 0)
	{
		const auto started = std::chrono::steady_clock::now();
		const std::string key = KeyOf(pc);
		if (!IsEosId(key))
			return std::nullopt;
		AShooterCharacter* character = nullptr;
		UPrimalInventoryComponent* inv = ReadyInventory(pc, &character, purpose == StorePurpose::Death);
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
		const bool survivor_bound = purpose != StorePurpose::Logout;
		if (survivor_bound)
		{
			j.travel_survivor_id = character->GetLinkedPlayerDataID();
			if (!j.travel_survivor_id)
				return std::nullopt;
			j.travel_return_at = j.created_at;
			if (purpose == StorePurpose::Travel)
				j.travel_return_at += kTravelWindowSeconds;
			// Ascension vaults return on whichever map the uploaded character is downloaded: a negative return_at
			// marks "any server" (no schema change; every other stage keeps a positive time).
			if (purpose == StorePurpose::Ascension)
				j.travel_return_at = -j.created_at;
			if (purpose == StorePurpose::TekCavePets)
				j.travel_return_at = kTekCaveHeldReturnAt;
		}
		j.death = purpose == StorePurpose::Death;
		std::vector<FItemNetID> ids;
		for (UPrimalItem* item : items)
		{
			if (item->bIsEngram().Get() || (excluded_pods && excluded_pods->contains(PetTravel::ItemKey(item->ItemIDField()))))
				continue;
			const TravelPet* pet = nullptr;
			if (prepared_pods)
				if (const auto pod = prepared_pods->find(PetTravel::ItemKey(item->ItemIDField())); pod != prepared_pods->end())
					pet = &pod->second;
			if (survivor_bound && !pet && purpose != StorePurpose::Death && purpose != StorePurpose::Ascension && (purpose == StorePurpose::LogoutShoulderPets ||
				(!travel_all && (!include_blocked || !item->IsPreventUploadIncludingLiveTuning()))))
				continue;
			// At ascension the character is uploaded and its items lost, so only cosmetics the game re-grants stay behind.
			const std::string cls = ToStd(AsaApi::IApiUtils::GetItemBlueprint(item));
			if (!g_cfg.vault_skins && !IsChibi(item) && !MatchesList(cls, g_cfg.accessory_gear) &&
				(purpose == StorePurpose::Ascension ? inv->AllCustomCosmeticItemsField().Contains(item) :
				(item->bIsItemSkin().Get() || inv->AllCustomCosmeticItemsField().Contains(item))))
				continue; // the game gives unlocked cosmetics back at login: vaulting them duplicates them
			if (PetTravel::IsGeneratedItem(cls) || MatchesList(cls, g_cfg.blocked) || MatchesList(cls, g_cfg.initial))
				continue;
			if (purpose == StorePurpose::Travel && !pet && (MatchesList(cls, g_cfg.travel_discard) || MatchesList(cls, g_cfg.travel_drop_to_bag) ||
				(g_cfg.travel_drop_unlevelled_chibis && IsUnlevelledChibi(item))))
				continue; // travel junk: dropped or discarded at the terminal when travel is confirmed, never carried
			int hotbar = -1;
			for (int i = 0; i < slots.Num() && i < kHotbarSlots; ++i)
				if (slots[i] == item) { hotbar = i; break; }
			const bool equipped = inv->EquippedItemsField().Contains(item);
			if (purpose == StorePurpose::Death && !pet)
			{
				const int category = equipped ? kDeathEquipped : (hotbar >= 0 ? kDeathHotbar : kDeathInventory);
				if (!(death_categories & category) || MatchesList(cls, g_cfg.death.excluded))
					continue; // stays on the corpse
			}
			JournalItem ji;
			ji.slot = SlotCode(equipped, hotbar);
			ji.class_path = cls;
			ji.quantity = item->GetItemQuantity();
			if (pet)
			{
				if (ji.quantity != 1) continue;
				ji.pet = *pet;
			}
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
		ps.started = started;
		ps.encode_ms = encode_ms;
		ps.journal_ms = journal_ms;
		ps.before_ms = MsSince(started);
		return ps;
	}

	unsigned long long ItemIdKey(const FItemNetID& id);

	// RemoveItem takes an item out of the inventory list but can leave its hotbar slot pointing at the
	// removed object (seen on live 2026-11-10: a dead copy stays on the hotbar, drawn but not usable and
	// not on the body after death). Empties any hotbar slot that still holds an object with this item ID
	// which is no longer in the inventory or equipped. Returns how many slots were emptied.
	int ClearGhostSlots(UPrimalInventoryComponent* inv, const FItemNetID& id)
	{
		const unsigned long long key = ItemIdKey(id);
		if (!inv || key == 0)
			return 0;
		int cleared = 0;
		auto& slots = inv->ItemSlotsField();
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

	// The journal is already on disk before items leave the character.
	size_t FinishStore(PendingStore& ps, bool* stored_pets = nullptr)
	{
		const auto remove_started = std::chrono::steady_clock::now();
		const std::string& key = ps.key;
		Journal& j = ps.journal;
		const bool at_shutdown = ps.at_shutdown;
		const double encode_ms = ps.encode_ms, journal_ms = ps.journal_ms;
		std::string error;
		std::vector<size_t> kept;
		for (size_t i = 0; i < ps.ids.size(); ++i)
			if (!ps.inv->RemoveItem(&ps.ids[i], false, false, true, false))
				kept.push_back(i);
		int ghosts = 0;
		for (size_t i = 0; i < ps.ids.size(); ++i)
			if (std::find(kept.begin(), kept.end(), i) == kept.end())
				ghosts += ClearGhostSlots(ps.inv, ps.ids[i]);
		if (ghosts > 0)
			Log::GetLog()->info("LogoutVaults: {}: {} hotbar slot(s) still held a removed item and were emptied", key, ghosts);
		const double remove_ms = MsSince(remove_started);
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

		g_unsaved.push_back({ j.id, j.created_at, j.travel_survivor_id != 0 });
		if (stored_pets)
			*stored_pets = std::ranges::any_of(j.items, [](const JournalItem& item) { return item.pet.has_value(); });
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

	bool HasRoomForPod(UPrimalInventoryComponent* inventory)
	{
		const int occupied = inventory->GetNumItems(false, false);
		const int max = inventory->MaxInventoryItemsField();
		const int absolute = inventory->AbsoluteMaxInventoryItemsField();
		return (max <= 0 || occupied < max) && (absolute <= 0 || occupied < absolute);
	}

	std::unordered_map<std::uint64_t, TravelPet> PrepareTravelPets(AShooterPlayerController* pc, AShooterCharacter* character,
		UPrimalInventoryComponent* inv, std::unordered_set<std::uint64_t>* logout_pods = nullptr, bool at_death = false,
		const char* when_override = nullptr, double recent_window = 0.0)
	{
		std::unordered_map<std::uint64_t, TravelPet> prepared;
		const char* when = when_override ? when_override : at_death ? "at death" : logout_pods ? "at logout" : "for travel";
		// Players don't see Tell() at logout, so every refusal is also logged with the pet and its slot.
		auto refused = [&](const PetTravel::Candidate& c, const char* text, const std::string& detail = {})
		{
			Tell(pc, text);
			Log::GetLog()->warn("LogoutVaults: pet {}:{} ({}, attachment {}) not prepared {}: {}{}", c.pet.id1, c.pet.id2,
				ShortClassName(c.pet.creature_class), static_cast<int>(c.pet.attachment), when, text, detail);
		};
		// Companions only for travel: at logout and death the game redeploys the companion itself.
		auto candidates = PetTravel::FindCandidates(character, inv, !logout_pods && !at_death);
		if (logout_pods || recent_window > 0)
		{
			const auto now = std::chrono::steady_clock::now();
			for (auto& recent : g_recent_shoulder_clears)
			{
				auto* pet = static_cast<APrimalDinoCharacter*>(recent.pet.Get());
				const double age = std::chrono::duration<double>(now - recent.at).count();
				if (recent.character.Get() != character || !pet || age > (recent_window > 0 ? recent_window : kRecentShoulderClearSeconds) ||
					(logout_pods && !recent.without_controller && age > kLogoutShoulderClearSeconds) ||
					!PetTravel::OwnedBy(pet, character) ||
					pet == character->MountedDinoField().Get() || pet == character->SecondaryMountedDinoField().Get() ||
					std::ranges::any_of(candidates, [pet](const PetTravel::Candidate& c)
						{ return c.pet.id1 == pet->DinoID1Field() && c.pet.id2 == pet->DinoID2Field(); }))
					continue;
				auto& added = candidates.emplace_back(pet, recent.slot);
				added.off_shoulder = true;
				Log::GetLog()->info("LogoutVaults: pet {}:{} was dropped from the shoulder {:.1f} s before capture {} ({}); capturing it",
					added.pet.id1, added.pet.id2, age, when, recent.without_controller ? "no controller" : "controller present");
			}
		}
		for (const bool secondary : {false, true})
			if (auto* mounted = (secondary ? character->SecondaryMountedDinoField() : character->MountedDinoField()).Get();
				mounted && std::ranges::none_of(candidates, [mounted](const PetTravel::Candidate& c)
					{ return c.pet.id1 == mounted->DinoID1Field() && c.pet.id2 == mounted->DinoID2Field(); }))
				Log::GetLog()->warn("LogoutVaults: {} shoulder pet {}:{} ({}) skipped {}: taming team {}, targeting team {}, player team {}, died {}",
					secondary ? "secondary" : "primary", mounted->DinoID1Field(), mounted->DinoID2Field(),
					ShortClassName(PetTravel::Blueprint(mounted)), when, mounted->TamingTeamIDField(), mounted->TargetingTeamField(),
					character->TargetingTeamField(),
					mounted->bHasDied().Get() ? "yes" : "no");
		for (const auto& c : candidates)
			Log::GetLog()->info("LogoutVaults: pet candidate {} {}:{} ({}, attachment {})", when, c.pet.id1, c.pet.id2,
				ShortClassName(c.pet.creature_class), static_cast<int>(c.pet.attachment));
		for (auto& candidate : candidates)
		{
			auto* creature = static_cast<APrimalDinoCharacter*>(candidate.creature.Get());
			if (!creature || !HasRoomForPod(inv))
			{
				refused(candidate, "Could not prepare a pet for travel. Make room for a filled cryopod.",
					!creature ? " (creature gone)" : " (no inventory room)");
				continue;
			}
			if (!creature->MyInventoryComponentField())
			{
				Tell(pc, "ARK has not initialized this pet's inventory. Close the terminal and check the pet before travelling.");
				Log::GetLog()->warn("LogoutVaults: pet {}:{} has no inventory before travel preparation", candidate.pet.id1, candidate.pet.id2);
				continue;
			}
			// Worn items: the manual cryopod (WeapEmptyCryopod.ConvertDinoToCryopodData) serializes the costume, hat,
			// gear and pet slots into the pod's byte arrays [2]..[5] ([0] dino, [1] saddle) and removes them from the
			// dino without dropping them. The native capture used here does not, so ARK dropped a shoulder pet's helmet
			// in a bag and destroyed an applied skin (2026-12-10). Worn items are only in EquippedItems (not in
			// InventoryItems) on these pets. Same steps here; anything that cannot go into the pod is rebuilt from its
			// bytes into the survivor's inventory.
			struct WornItem { int slot = 0; TArray<unsigned char, TSizedDefaultAllocator<32>> bytes; std::string name; };
			std::vector<WornItem> worn;
			if (auto* gear = creature->MyInventoryComponentField())
			{
				std::vector<UPrimalItem*> equipped;
				for (auto* item : gear->EquippedItemsField())
					if (item) equipped.push_back(item);
				for (auto* item : gear->InventoryItemsField())
					if (item && item->bEquippedItem().Get() && std::ranges::find(equipped, item) == equipped.end())
						equipped.push_back(item);
				for (auto* item : equipped)
				{
					int slot = 0;
					switch (item->MyEquipmentTypeField().GetValue())
					{
					case EPrimalEquipmentType::Costume: slot = 2; break;
					case EPrimalEquipmentType::Hat: slot = 3; break;
					case EPrimalEquipmentType::Gear: slot = 4; break;
					case EPrimalEquipmentType::Pet: slot = 5; break;
					default: break;
					}
					if (!slot || std::ranges::any_of(worn, [slot](const WornItem& w) { return w.slot == slot; }))
						continue;
					WornItem w;
					w.slot = slot;
					w.name = ShortClassName(PetTravel::Blueprint(item));
					item->GetItemBytes(&w.bytes);
					if (w.bytes.Num() == 0)
						continue;
					FItemNetID item_id = item->ItemIDField();
					if (gear->RemoveItem(&item_id, false, false, true, false))
						worn.push_back(std::move(w));
				}
				if (!worn.empty())
				{
					std::string names;
					for (const auto& w : worn) names += " " + w.name;
					Log::GetLog()->info("LogoutVaults: took worn item(s) off pet {}:{} {}:{}", candidate.pet.id1, candidate.pet.id2, when, names);
				}
			}
			// Rebuilds worn items that did not go into the pod into the survivor's inventory.
			auto give_back = [&](const std::vector<const WornItem*>& items)
			{
				size_t given = 0;
				for (const auto* w : items)
					if (auto* rebuilt = UPrimalItem::CreateFromBytes(&w->bytes); rebuilt && inv->AddItemObject(rebuilt))
						++given;
					else
						Log::GetLog()->error("LogoutVaults: could not rebuild worn item {} of pet {}:{}", w->name, candidate.pet.id1, candidate.pet.id2);
				if (given)
					Tell(pc, std::to_string(given) + " of your pet's worn item(s) (helmet, skin) are in your inventory.");
			};
			auto all_worn = [&] { std::vector<const WornItem*> out; for (const auto& w : worn) out.push_back(&w); return out; };
			const bool is_companion = candidate.pet.attachment == PetAttachment::Companion;
			bool detached = false;
			if (is_companion)
				detached = PetTravel::SetCompanion(creature, character, false) &&
					candidate.whistle && !PetTravel::FindItem(inv, *candidate.whistle);
			else
			{
				const bool secondary = candidate.pet.attachment == PetAttachment::SecondaryShoulder;
				auto& slot = secondary ? character->SecondaryMountedDinoField() : character->MountedDinoField();
				// A pet the game already moved away (ascension sends them to the arena entrance) is not captured where
				// it stands: ARK filled no pod for it (2026-12-01, "matching pods 0"), yet putting it back on the
				// shoulder worked. So put it back first and capture it from the shoulder like any other.
				if (candidate.off_shoulder && !slot.Get() && PetTravel::RestoreAttachment(creature, character, candidate.pet) &&
					slot.Get() == candidate.creature.Get())
				{
					candidate.off_shoulder = false;
					Log::GetLog()->info("LogoutVaults: pet {}:{} put back on the shoulder for capture {}", candidate.pet.id1, candidate.pet.id2, when);
				}
				if (candidate.off_shoulder)
					detached = slot.Get() != candidate.creature.Get();
				else
				{
					character->LaunchMountedDino(secondary);
					detached = !slot.Get();
				}
				std::string_view family;
				if (candidate.pet.creature_class.starts_with("/game/packs/steampunk/dinos/jumpingspider/jumpingspider_character_bp."))
					family = "primalitem_weaponjumpingspider";
				else if (candidate.pet.creature_class.starts_with("/game/asa/dinos/shoulderdragon/shoulderdragon_character_bp"))
					family = "primalitem_weaponshoulderdragon";
				if (!family.empty())
				{
					for (auto* item : inv->InventoryItemsField())
						if (item && PetTravel::Blueprint(item).find(family) != std::string::npos) detached = false;
					for (auto* item : inv->EquippedItemsField())
						if (item && PetTravel::Blueprint(item).find(family) != std::string::npos) detached = false;
				}
			}
			creature = static_cast<APrimalDinoCharacter*>(candidate.creature.Get());
			const bool owned = PetTravel::OwnedBy(creature, character);
			const bool can_cryo = owned && creature->CanCryo(pc);
			if (!detached || !owned || !can_cryo)
			{
				give_back(all_worn());
				const bool restored = PetTravel::RestoreAttachment(creature, character, candidate.pet);
				refused(candidate, "ARK could not detach or cryopod this pet. Check the pet before travelling.",
					std::string(" (detached ") + (detached ? "yes" : "no") + ", owned " + (owned ? "yes" : "no") + ", can cryo " + (can_cryo ? "yes" : "no") + ", reattached " + (restored ? "yes" : "no") + ")");
				continue;
			}
			// Move only what the pet carries. InventoryItems also lists what it wears (helmets, applied costume skins);
			// those stay on the pet and go into the pod with it, as with a vanilla cryopod. Moved to the survivor, they
			// were treated as travel junk (2026-12-10: helmet dropped in the bag, Lost Colony Drakeling skin discarded).
			if (auto* cargo = creature->MyInventoryComponentField())
				for (int index = cargo->InventoryItemsField().Num() - 1; index >= 0; --index)
				{
					const int max = inv->MaxInventoryItemsField(), absolute = inv->AbsoluteMaxInventoryItemsField();
					const int occupied = inv->GetNumItems(false, false);
					if ((max > 0 && occupied + 1 >= max) || (absolute > 0 && occupied + 1 >= absolute)) break;
					if (index >= cargo->InventoryItemsField().Num())
						continue;
					auto* carried = cargo->InventoryItemsField()[index];
					if (!carried || cargo->EquippedItemsField().Contains(carried) || carried->bEquippedItem().Get())
						continue;
					cargo->TransferItemToInventory(inv, index);
				}
			creature = static_cast<APrimalDinoCharacter*>(candidate.creature.Get());
			// The native capture reads the creature's equipped saddle through this component.
			if (!creature || !creature->MyInventoryComponentField())
			{
				give_back(all_worn());
				PetTravel::RestoreAttachment(creature, character, candidate.pet);
				Tell(pc, "ARK could not cryopod this pet because its inventory was unavailable. Check the pet before travelling.");
				Log::GetLog()->warn("LogoutVaults: pet {}:{} lost its inventory before cryopod capture", candidate.pet.id1, candidate.pet.id2);
				continue;
			}
			const auto original_name = creature->NameField().ToString().ToString();
			std::unordered_set<std::uint64_t> existing;
			for (auto* item : inv->InventoryItemsField())
				if (item) existing.insert(PetTravel::ItemKey(item->ItemIDField()));
			if (HasRoomForPod(inv))
				pc->GiveCryoItemAndCaptureDino(creature);
			std::vector<std::pair<std::uint64_t, FCustomItemData*>> matching;
			for (auto* item : inv->InventoryItemsField())
				if (item)
				{
					const auto id = PetTravel::ItemKey(item->ItemIDField());
					if (id && !existing.contains(id))
					{
						if (logout_pods && PetTravel::IsVanillaPod(item))
							logout_pods->insert(id);
						if (auto* data = PetTravel::FindFilledPodData(item, candidate.pet, original_name))
							matching.emplace_back(id, data);
					}
				}
			if (matching.size() == 1 && !candidate.creature.Get())
			{
				const auto [id, data] = matching.front();
				PetTravel::UseTamedDeployment(*data);
				// Put the worn items into the pod like the manual cryopod.
				auto& arrays = data->CustomDataBytesField().ByteArraysField();
				if (!worn.empty() && arrays.Num() < 6)
					arrays.AddDefaulted(6 - arrays.Num());
				std::vector<const WornItem*> left;
				for (const auto& w : worn)
				{
					if (w.slot < arrays.Num() && arrays[w.slot].Bytes.Num() == 0)
						arrays[w.slot].Bytes = w.bytes;
					else
						left.push_back(&w);
				}
				if (worn.size() > left.size())
					Log::GetLog()->info("LogoutVaults: kept {} worn item(s) in the pod of pet {}:{} {}", worn.size() - left.size(),
						candidate.pet.id1, candidate.pet.id2, when);
				give_back(left);
				prepared.emplace(id, candidate.pet);
			}
			else
			{
				const bool still_out = candidate.creature.Get() != nullptr;
				const bool restored = PetTravel::RestoreAttachment(static_cast<APrimalDinoCharacter*>(candidate.creature.Get()), character, candidate.pet);
				give_back(all_worn());
				refused(candidate, "Could not verify the filled travel pod. Check your pet and inventory before travelling.",
					" (matching pods " + std::to_string(matching.size()) + ", creature still in world " + (still_out ? "yes" : "no") + ", reattached " + (restored ? "yes" : "no") + ")");
			}
		}
		return prepared;
	}

	size_t DropTravelJunk(AShooterPlayerController* pc);

	// Companions that were taken out of their recovery for travel. Each goes back into it once it is out again: after
	// the terminal was closed without travelling, or on the map it travelled to. Kept while the player is offline, so
	// logging out does not end the recovery.
	struct CompanionRecoveryTime
	{
		std::string key;
		std::uint32_t id1 = 0;
		std::uint32_t id2 = 0;
		long long since = 0;    // UTC, when the recovery started
		long long ready_at = 0; // when the companion was first seen complete, 0 = not yet
		bool refused = false;   // logged once
	};
	std::vector<CompanionRecoveryTime> g_companion_recovery;
	constexpr long long kCompanionReadySeconds = 5;          // its gear is loaded shortly after it is deployed
	constexpr long long kCompanionRecoveryMaxAge = 24 * 3600; // entries of companions that never come out again

	void ForgetCompanionRecovery(const std::string& key, std::uint32_t id1, std::uint32_t id2)
	{
		std::erase_if(g_companion_recovery, [&](const CompanionRecoveryTime& r) { return r.key == key && r.id1 == id1 && r.id2 == id2; });
	}

	void KeepCompanionRecovery(const std::string& key, std::uint32_t id1, std::uint32_t id2, long long since)
	{
		if (since <= 0 || (!id1 && !id2))
			return;
		ForgetCompanionRecovery(key, id1, id2);
		g_companion_recovery.push_back({ key, id1, id2, since });
	}

	void ResumeCompanionRecovery(const std::string& key, AShooterPlayerController* pc, long long now)
	{
		if (std::ranges::none_of(g_companion_recovery, [&](const CompanionRecoveryTime& r) { return r.key == key; }))
			return;
		// Not while a terminal is open or travel items are staged: the companion has to stay out for the transfer.
		if (g_travel_stages.contains(key) || g_preparing_pets.contains(key))
			return;
		auto& viewing = pc->RemoteViewingInventoriesField();
		if (std::any_of(viewing.begin(), viewing.end(), [](auto& entry) { return entry.Get() != nullptr; }))
			return;
		AShooterCharacter* character = nullptr;
		auto* inv = ReadyInventory(pc, &character);
		if (!inv)
			return;
		std::erase_if(g_companion_recovery, [&](CompanionRecoveryTime& r)
		{
			if (r.key != key)
				return false;
			APrimalDinoCharacter* companion = nullptr;
			const PetTravel::CompanionType* type = nullptr;
			auto* buff = PetTravel::FindDeployedCompanionBuff(character, inv, r.id1, r.id2, &companion, &type);
			if (!buff)
			{
				r.ready_at = 0;
				return false;
			}
			if (!r.ready_at) r.ready_at = now;
			if (now - r.ready_at < kCompanionReadySeconds)
				return false;
			double left = 0.0;
			switch (PetTravel::ResumeRecovery(buff, companion, static_cast<double>((std::max)(0LL, now - r.since)), left))
			{
			case PetTravel::RecoveryResult::Started:
				Log::GetLog()->info("LogoutVaults: {} {}:{} of {} is recovering again, {} s left", type->name, r.id1, r.id2, key, static_cast<long long>(left));
				Tell(pc, "Your " + std::string(type->name) + " is still recovering, about " +
					std::to_string(static_cast<long long>(left / 60.0) + 1) + " minute(s) left.");
				return true;
			case PetTravel::RecoveryResult::Over:
				Log::GetLog()->info("LogoutVaults: {} {}:{} of {} has finished its recovery", type->name, r.id1, r.id2, key);
				return true;
			default:
				if (!std::exchange(r.refused, true))
					Log::GetLog()->warn("LogoutVaults: ARK did not put {} {}:{} of {} back into recovery, trying again", type->name, r.id1, r.id2, key);
				return false;
			}
		});
	}

	void StageTravel(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
	{
		if (!pc || !terminal || !g_travel_hooks || !g_travel_schema_ready || !g_alive || !g_world_ready || !g_codec ||
			ShuttingDown())
			return;
		auto& viewing = pc->RemoteViewingInventoriesField();
		if (std::none_of(viewing.begin(), viewing.end(), [terminal](auto& entry) { return entry.Get() == terminal; }))
			return;
		AActor* owner = terminal->OwnerPrivateField();
		const bool restricted = owner && !g_cfg.travel_structure_blueprint.empty() &&
			TravelBlueprintPath(ToStd(AsaApi::IApiUtils::GetBlueprint(owner))) == g_cfg.travel_structure_blueprint;
		const bool pet_terminal = g_cfg.travel_prepare_pets && terminal->bIsTributeInventory().Get();
		if (!restricted && !pet_terminal)
			return;
		const std::string key = KeyOf(pc);
		AShooterCharacter* character = nullptr;
		auto* inv = ReadyInventory(pc, &character);
		if (!IsEosId(key) || !inv || !character->GetLinkedPlayerDataID() || !HasPermission(key) ||
			g_travel_stages.contains(key) || !g_preparing_pets.insert(key).second)
			return;
		auto done = [&](const std::string*) { g_preparing_pets.erase(key); };
		const std::unique_ptr<const std::string, decltype(done)> preparing(&key, done);
		TraceTravelInventory(pc, "terminal_before_staging");
		std::unordered_map<std::uint64_t, TravelPet> pets;
		if (restricted)
			DropTravelJunk(pc); // before the restricted items are staged, so junk the client refuses does not block travel
		if (pet_terminal && g_cfg.travel_pet_trace_only)
		{
			const auto candidates = PetTravel::FindCandidates(character, inv);
			for (const auto& candidate : candidates)
				Log::GetLog()->info("LogoutVaults: pet preparation trace {} dino {}:{} via {}",
					candidate.pet.creature_class, candidate.pet.id1, candidate.pet.id2, PetTravel::Blueprint(terminal));
		}
		if (pet_terminal && !g_cfg.travel_pet_trace_only && g_boss_hooks && g_boss_recipe &&
			g_boss_teleporter && g_boss_arena_manager && g_travel_upload_installed)
		{
			const std::string cryopod = "PrimalItem_WeaponEmptyCryopod";
			if (!MatchesList(cryopod, g_cfg.blocked) && !MatchesList(cryopod, g_cfg.initial))
			{
				if (g_cfg.travel_companion_recovery != CompanionRecovery::Disabled && HasRoomForPod(inv))
				{
					const long long now = Now();
					for (const auto& c : PetTravel::RecoverCompanionsForTravel(character, inv, g_cfg.travel_companion_recovery, now))
					{
						if (!c.recovered)
							Log::GetLog()->warn("LogoutVaults: could not recover incapacitated {} for {} at a travel terminal", c.name, key);
						else if (c.since)
						{
							Log::GetLog()->info("LogoutVaults: recovered incapacitated {} {}:{} for {} at a travel terminal, {} s into its recovery",
								c.name, c.id1, c.id2, key, now - c.since);
							KeepCompanionRecovery(key, c.id1, c.id2, c.since);
						}
						else
							Log::GetLog()->warn("LogoutVaults: recovered incapacitated {} for {} at a travel terminal, but could not read its recovery time", c.name, key);
					}
				}
				pets = PrepareTravelPets(pc, character, inv);
				for (auto& [id, pet] : pets)
					for (const auto& r : g_companion_recovery)
						if (r.key == key && r.id1 == pet.id1 && r.id2 == pet.id2 && pet.attachment == PetAttachment::Companion)
							pet.recovering_since = r.since;
			}
		}
		if (auto pending = Store(pc, false, StorePurpose::Travel, restricted, &pets))
		{
			TravelStage stage;
			stage.terminal = terminal;
			stage.journal_id = pending->journal.id;
			stage.survivor_id = pending->journal.travel_survivor_id;
			stage.return_at = pending->journal.travel_return_at;
			if (const size_t count = FinishStore(*pending, &stage.has_pets))
			{
				const bool has_pets = stage.has_pets;
				g_travel_stages.emplace(key, std::move(stage));
				if (has_pets) // the stored pet carries its recovery time from here on
					for (const auto& [id, pet] : pets)
						if (pet.recovering_since)
							ForgetCompanionRecovery(key, pet.id1, pet.id2);
				Tell(pc, std::to_string(count) + (has_pets ? " travel" : " restricted") +
					" item stack(s) staged. Choose your destination to travel.");
			}
		}
		else if (!pets.empty())
			Tell(pc, "The filled pet pod could not be staged and remains in your inventory.");
		TraceTravelInventory(pc, "terminal_after_staging");
	}

	// TravelDropToBag: junk classes (dyes, custom skins, ...) are not vaulted or carried. Each matching stack
	// (not equipped) is dropped on the ground at the terminal as a stock dropped-item bag, then removed.
	// Chibi skins (PrimalItemSkin_ChibiDino_Base) keep their level and XP in custom item data "LevelInfo"
	// (floats: [0] level, [1] XP; DevKit BPInitFromItemNetInfo) and in the ChibiLevel / ChibiXP variables.
	// Unlevelled = no LevelInfo or both zero, and neither variable above zero.
	bool IsUnlevelledChibi(UPrimalItem* item)
	{
		if (!IsChibi(item))
			return false;
		for (auto& custom : item->CustomItemDatasField())
			if (custom.CustomDataNameField().ToString().ToString() == "LevelInfo")
			{
				auto& floats = custom.CustomDataFloatsField();
				if ((floats.Num() > 0 && floats[0] > 0.0f) || (floats.Num() > 1 && floats[1] > 0.0f))
					return false;
			}
		if (const auto xp = PetTravel::Read<double>(item, L"ChibiXP"); xp && *xp > 0.0)
			return false;
		if (const auto level = PetTravel::Read<int>(item, L"ChibiLevel"); level && *level > 0)
			return false;
		return true;
	}

	size_t DropTravelJunk(AShooterPlayerController* pc)
	{
		if (g_cfg.travel_drop_to_bag.empty() && g_cfg.travel_discard.empty() && !g_cfg.travel_drop_unlevelled_chibis)
			return 0;
		AShooterCharacter* character = nullptr;
		UPrimalInventoryComponent* inv = ReadyInventory(pc, &character);
		if (!inv)
			return 0;
		std::vector<UPrimalItem*> junk, discard;
		for (UPrimalItem* item : inv->InventoryItemsField())
			if (item && !item->bIsEngram().Get() && !inv->EquippedItemsField().Contains(item))
			{
				const std::string cls = ToStd(AsaApi::IApiUtils::GetItemBlueprint(item));
				// Paid / unlocked cosmetics the game puts back on the survivor (e.g. Ark: The Animated Series pack,
				// confirmed 2026-11-30): dropping them would leave a free set on the ground, so they are only removed.
				if (MatchesList(cls, g_cfg.travel_discard))
				{
					discard.push_back(item);
					continue;
				}
				if (MatchesList(cls, g_cfg.travel_drop_to_bag) || (g_cfg.travel_drop_unlevelled_chibis && IsUnlevelledChibi(item)))
				{
					// The game gives unlocked cosmetics back to the survivor (logout vault test, 2026-11-08):
					// dropping one would leave a free copy on the ground. Those stay on the survivor.
					if (!IsChibi(item) && inv->AllCustomCosmeticItemsField().Contains(item))
						Log::GetLog()->info("LogoutVaults: {}: travel junk {} kept, it is an unlocked cosmetic the game re-grants",
							KeyOf(pc), ShortClassName(cls));
					else
						junk.push_back(item);
				}
			}
		const std::string key = KeyOf(pc);
		size_t discarded = 0;
		for (UPrimalItem* item : discard)
		{
			const FItemNetID id = item->ItemIDField();
			if (inv->RemoveItem(&id, false, false, true, false))
				++discarded;
		}
		if (discarded)
			Log::GetLog()->info("LogoutVaults: removed {} re-granted item(s) of {} before travel (TravelDiscard)", discarded, key);
		size_t dropped = 0;
		if (!junk.empty())
		{
			// One bag per trip instead of one dropped item per stack.
			std::vector<UPrimalItem*> moved;
			std::string bag_error;
			if (Codec::DropToBag(inv, character, junk, g_cfg.travel_drop_bag_seconds, moved, bag_error))
			{
				for (UPrimalItem* item : moved)
				{
					const FItemNetID id = item->ItemIDField();
					if (inv->RemoveItem(&id, false, false, true, false))
						++dropped;
					else
						Log::GetLog()->warn("LogoutVaults: {}: travel junk {} was bagged but ARK kept the original too", key,
							ShortClassName(ToStd(AsaApi::IApiUtils::GetItemBlueprint(item))));
				}
				std::erase_if(junk, [&](UPrimalItem* item) { return std::ranges::find(moved, item) != moved.end(); });
			}
			else
				Log::GetLog()->warn("LogoutVaults: {}: travel junk bag failed ({}), dropping items one by one", key, bag_error);
		}
		for (UPrimalItem* item : junk)
		{
			const std::string cls = ShortClassName(ToStd(AsaApi::IApiUtils::GetItemBlueprint(item)));
			std::string error;
			if (!Codec::DropOnGround(item, character, error))
			{
				Log::GetLog()->warn("LogoutVaults: {}: travel junk {} kept ({})", key, cls, error);
				continue;
			}
			const FItemNetID id = item->ItemIDField();
			if (inv->RemoveItem(&id, false, false, true, false))
				++dropped;
			else
				Log::GetLog()->warn("LogoutVaults: {}: travel junk {} was dropped but ARK kept the original too", key, cls);
		}
		if (dropped)
		{
			Log::GetLog()->info("LogoutVaults: dropped {} travel junk stack(s) of {} at the terminal", dropped, key);
			Tell(pc, std::to_string(dropped) + " item(s) on this server's travel junk list were dropped here instead of travelling.");
		}
		return dropped;
	}

	// TravelUploadAll: the player confirmed travel in the stock picker (this request is not sent for supply
	// crates, city terminals or charge nodes). Everything still on the character goes into a travel vault
	// before ARK uploads it: no transfer-buffer overflow, and nothing for ARK to lose in transit. The vault
	// returns on arrival after the source save, or here once its travel window passes if the transfer fails.
	void StoreAllForTravel(AShooterPlayerController* pc)
	{
		if (!g_alive || !g_world_ready || !g_codec || !g_travel_schema_ready || !g_travel_hooks || ShuttingDown())
			return;
		const std::string key = KeyOf(pc);
		if (!IsEosId(key) || g_preparing_pets.contains(key))
			return;
		DropTravelJunk(pc);
		auto pending = Store(pc, false, StorePurpose::Travel, true, nullptr, nullptr, true);
		if (!pending)
			return;
		const std::string journal_id = pending->journal.id;
		const size_t count = FinishStore(*pending);
		if (!count)
			return;
		if (g_cfg.travel_save_on_arrival && g_save_hook_installed)
			if (const auto journal = std::ranges::find(g_unsaved, journal_id, &UnsavedJournal::id); journal != g_unsaved.end())
				journal->upload_until = std::chrono::steady_clock::now() + std::chrono::seconds(kTravelWindowSeconds);
		Log::GetLog()->info("LogoutVaults: stored {} item stack(s) of {} for travel in journal {}", count, key, journal_id);
		Tell(pc, std::to_string(count) + " item stack(s) stored for travel. They return after you arrive, "
			"or here in about two minutes if the transfer fails.");
	}

	TekCaveMember* FindTekCaveMember(AShooterCharacter* character)
	{
		if (!character || g_tek_cave_members.empty())
			return nullptr;
		const auto member = g_tek_cave_members.find(KeyOf(character->ControllerField()));
		if (member == g_tek_cave_members.end() || character->GetLinkedPlayerDataID() != member->second.survivor)
			return nullptr;
		return &member->second;
	}

	// Inventory and equipment are kept in a survivor-bound vault for the ascension download.
	// King Titan: shoulder pets podded when the ascension timer started; the pods stay in the inventory until the
	// ascension upload stores them with the items (an earlier vault could be returned on this map before the upload).
	std::unordered_map<std::string, std::unordered_map<std::uint64_t, TravelPet>> g_ascension_pods;

	void StoreForAscension(AShooterPlayerController* pc)
	{
		if (!g_cfg.store_on_ascension || !g_alive || !g_world_ready || !g_codec || !g_travel_schema_ready || ShuttingDown())
			return;
		const std::string key = KeyOf(pc);
		AShooterCharacter* character = nullptr;
		auto* inv = ReadyInventory(pc, &character);
		if (!IsEosId(key) || !inv || !character || !g_preparing_pets.insert(key).second)
			return;
		auto done = [&](const std::string*) { g_preparing_pets.erase(key); };
		const std::unique_ptr<const std::string, decltype(done)> preparing(&key, done);
		std::unordered_map<std::uint64_t, TravelPet> pets;
		const std::string cryopod = "PrimalItem_WeaponEmptyCryopod";
		// The game usually takes the shoulder pets off before this upload: recent shoulder clears are captured too.
		const auto* cave = FindTekCaveMember(character);
		if ((!cave || cave->journal.empty()) && !MatchesList(cryopod, g_cfg.blocked) && !MatchesList(cryopod, g_cfg.initial))
			pets = PrepareTravelPets(pc, character, inv, nullptr, true, "at ascension", kAscensionShoulderClearSeconds);
		if (const auto early = g_ascension_pods.find(key); early != g_ascension_pods.end())
		{
			for (const auto& [id, pet] : early->second)
				for (auto* item : inv->InventoryItemsField())
					if (item && PetTravel::ItemKey(item->ItemIDField()) == id)
					{
						pets.try_emplace(id, pet); // only pods still on the character
						break;
					}
			g_ascension_pods.erase(early);
		}
		auto pending = Store(pc, false, StorePurpose::Ascension, true, pets.empty() ? nullptr : &pets);
		if (!pending)
			return;
		const std::string journal_id = pending->journal.id;
		const size_t count = FinishStore(*pending);
		if (!count)
			return;
		// The player usually downloads the character on another map soon after: save this map for it right away.
		if (g_cfg.travel_save_on_arrival && g_save_hook_installed)
			if (const auto journal = std::ranges::find(g_unsaved, journal_id, &UnsavedJournal::id); journal != g_unsaved.end())
				journal->upload_until = std::chrono::steady_clock::now() + std::chrono::seconds(kTravelWindowSeconds);
		Log::GetLog()->info("LogoutVaults: stored {} item stack(s) of {} at ascension in journal {} (shoulder pets {})",
			count, key, journal_id, pets.size());
		Tell(pc, std::to_string(count) + " item stack(s) were saved before ascension. They return when your character is downloaded.");
	}

	// Ascension detection (2026-12-01): the server never calls TryToForceUploadCharacter itself; after an ascension
	// boss dies the CLIENT uploads the character (ServerUploadCurrentCharacterAndItems or, data only,
	// ServerUploadCharacterDataToArk) with no travel terminal open, about 60 s after the server sent it
	// ClientNotifyDefeatedDino. An upload request without a terminal shortly after a boss defeat = ascension.
	std::unordered_map<std::string, std::chrono::steady_clock::time_point> g_boss_defeats;
	constexpr double kAscensionUploadWindowSeconds = 300.0;

	bool RecentBossDefeat(const std::string& key)
	{
		const auto it = g_boss_defeats.find(key);
		return it != g_boss_defeats.end() &&
			std::chrono::duration<double>(std::chrono::steady_clock::now() - it->second).count() <= kAscensionUploadWindowSeconds;
	}


	BossMember* FindBossMember(const std::string& key, std::uint64_t survivor = 0)
	{
		for (auto& attempt : g_boss_attempts)
			if (auto member = attempt.members.find(key); member != attempt.members.end() &&
				(!survivor || member->second.survivor == survivor) && g_boss_held_journals.contains(member->second.journal))
				return &member->second;
		return nullptr;
	}

	void ArmBossAscension(AShooterPlayerController* pc, AShooterCharacter* body, BossAscensionUpload& upload,
		const std::string& journal, const char* encounter)
	{
		if (upload.requested || upload.succeeded)
			return;
		upload.requested = true;
		upload.body = body;
		upload.controller = pc;
		Log::GetLog()->info("LogoutVaults: {} ascension upload requested for {}", encounter, KeyOf(pc));
		if (g_cfg.travel_save_on_arrival && g_save_hook_installed)
			if (const auto pending = std::ranges::find(g_unsaved, journal, &UnsavedJournal::id); pending != g_unsaved.end())
				pending->upload_until = std::chrono::steady_clock::now() + std::chrono::seconds(kTravelWindowSeconds);
		if (!journal.empty())
			g_worker->Post([journal, submitted = Now()](Db& db)
			{
				const bool ok = db.Exec("UPDATE lv_travel_pet_stage p JOIN lv_vault v ON v.id=p.vault_id "
					"JOIN lv_travel_stage t ON t.vault_id=v.id SET p.submitted_at=" + std::to_string(submitted) +
					", t.restore_server=NULL WHERE v.journal_id='" + db.Esc(journal) + "' AND p.boss_hold=1"
					" AND (t.restore_server IS NULL OR t.restore_server=v.server_name)") >= 0;
				ReportDb(ok, "recording a boss ascension upload", db.LastError());
			});
	}

	bool RecognizeAscensionUpload(AShooterPlayerController* pc, const char* route)
	{
		if (!pc || !g_cfg.store_on_ascension)
			return false;
		const std::string key = KeyOf(pc);
		if (const auto* held = FindTekCaveMember(pc->GetPlayerCharacter()); held && held->mission && held->ascends && !held->died && !held->release)
		{
			for (auto& entry : pc->RemoteViewingInventoriesField())
				if (auto* inv = static_cast<UPrimalInventoryComponent*>(entry.Get()); inv && inv->bIsTributeInventory().Get())
					return false;
			g_boss_defeats.erase(key);
			Log::GetLog()->info("LogoutVaults: forced character upload for {} ({}) during an ascension mission: ascension", key, route);
			return true;
		}
		const auto defeat = g_boss_defeats.find(key);
		if (defeat == g_boss_defeats.end())
			return false;
		const double age = std::chrono::duration<double>(std::chrono::steady_clock::now() - defeat->second).count();
		g_boss_defeats.erase(defeat);
		if (age > kAscensionUploadWindowSeconds)
			return false;
		for (auto& entry : pc->RemoteViewingInventoriesField())
			if (auto* inv = static_cast<UPrimalInventoryComponent*>(entry.Get()); inv && inv->bIsTributeInventory().Get())
				return false; // a normal transfer at a terminal
		Log::GetLog()->info("LogoutVaults: forced character upload for {} ({}, {:.0f} s after a boss defeat): ascension", key, route, age);
		return true;
	}

	void PrepareAscensionUpload(AShooterPlayerController* pc)
	{
		if (auto* body = pc->GetPlayerCharacter())
		{
			if (auto* cave = FindTekCaveMember(body); cave && !cave->died && !cave->release)
				ArmBossAscension(pc, body, cave->ascension, cave->journal, cave->mission ? "Boss mission" : "Tek Cave");
			if (auto* boss = FindBossMember(KeyOf(pc), body->GetLinkedPlayerDataID()); boss && !boss->died && !boss->release)
				ArmBossAscension(pc, body, boss->ascension, boss->journal, "Boss arena");
		}
		StoreForAscension(pc);
	}

	void FinishBossAscensionUpload(AShooterPlayerController* pc, BossAscensionUpload& upload, bool success,
		const std::string& journal, const char* encounter)
	{
		if (!upload.requested || upload.controller.Get() != pc)
			return;
		upload.succeeded = success;
		upload.requested = false;
		Log::GetLog()->info("LogoutVaults: {} ascension upload {} for {}", encounter, success ? "succeeded" : "failed", KeyOf(pc));
		if (!success && !journal.empty())
			g_worker->Post([journal](Db& db)
			{
				const bool ok = db.Exec("UPDATE lv_travel_pet_stage p JOIN lv_vault v ON v.id=p.vault_id "
					"SET p.submitted_at=0 WHERE v.journal_id='" + db.Esc(journal) + "' AND p.boss_hold=1") >= 0;
				ReportDb(ok, "clearing a failed boss ascension upload", db.LastError());
			});
	}

	void ObserveBossUploadResult(AShooterPlayerController* pc, bool success)
	{
		if (!pc || (g_tek_cave_members.empty() && g_boss_attempts.empty()))
			return;
		const auto key = KeyOf(pc);
		if (auto cave = g_tek_cave_members.find(key); cave != g_tek_cave_members.end())
			FinishBossAscensionUpload(pc, cave->second.ascension, success, cave->second.journal, cave->second.mission ? "Boss mission" : "Tek Cave");
		if (auto* boss = FindBossMember(key))
			FinishBossAscensionUpload(pc, boss->ascension, success, boss->journal, "Boss arena");
	}

	// Death recovery: when the last save for this player was made (cooldown against repeated deaths).
	std::unordered_map<std::string, long long> g_last_death_store;

	bool InAnyGroup(const std::vector<std::string>& wanted, const std::unordered_set<std::string>& groups)
	{
		return std::ranges::any_of(wanted, [&](const std::string& g) { return groups.contains(Lower(g)); });
	}

	// Over Dragontopia's void ARK leaves a floating bag that is gone after a few minutes. The void detector buff
	// marks a character there; it also swaps the bag class, which is checked too in case the buff is gone already.
	bool DiesOverVoid(AShooterCharacter* character)
	{
		const auto matches = [](UClass* cls, bool (*test)(const std::string&))
		{
			int depth = 0;
			for (UStruct* current = cls; current && depth < 32; current = current->SuperStructField(), ++depth)
				if (test(ToStd(current->NameField().ToString())))
					return true;
			return false;
		};
		for (APrimalBuff* buff : character->BuffsField())
			if (buff && matches(buff->ClassField(), &IsVoidBuffClass))
				return true;
		return matches(character->DeathDestructionDepositInventoryClassField().uClass, &IsVoidBagClass);
	}

	// Called at the start of AShooterCharacter::Die, before ARK moves the inventory to the corpse. Stores the
	// categories this player's groups allow as a survivor-bound vault that is returnable on this map at once:
	// it comes back as soon as the player has a living body again (respawn, or right away if the death was
	// cancelled). Returns true when something was stored.
	bool StoreDeath(AShooterCharacter* character)
	{
		if (!character || !g_cfg.death.enabled || !g_alive || !g_world_ready || !g_codec || !g_travel_schema_ready || ShuttingDown())
			return false;
		AController* controller = character->ControllerField();
		const std::string key = KeyOf(controller);
		if (!IsEosId(key))
			return false;
		auto* pc = static_cast<AShooterPlayerController*>(controller);
		if (pc->GetPlayerCharacter() != character)
			return false;
		const long long now = Now();
		// Nothing left at a void death can be fetched later, so everything is kept and the cooldown doesn't count.
		const bool over_void = g_cfg.death.void_keeps_everything && DiesOverVoid(character);
		if (const auto last = g_last_death_store.find(key); !over_void &&
			last != g_last_death_store.end() && now - last->second < g_cfg.death.cooldown_seconds)
		{
			Log::GetLog()->info("LogoutVaults: {} died {} s after the last death save; items stay on the body", key, now - last->second);
			Tell(pc, "You died too recently for your items to be saved again. They are on your body.");
			return false;
		}
		std::unordered_set<std::string> groups{ "default" };
		if (const auto perms = PermissionsApi::Resolve(); perms.status == PermissionsApi::Status::Ready)
			for (const FString& g : perms.functions->get_player_groups(ToF(key)))
				groups.insert(Lower(ToStd(g)));
		int categories = 0;
		if (InAnyGroup(g_cfg.death.equipped_groups, groups)) categories |= kDeathEquipped;
		if (InAnyGroup(g_cfg.death.hotbar_groups, groups)) categories |= kDeathHotbar;
		if (InAnyGroup(g_cfg.death.inventory_groups, groups)) categories |= kDeathInventory;
		if (over_void) categories = kDeathEquipped | kDeathHotbar | kDeathInventory;
		// Shoulder pets: podded now, before the game drops them at the body; the pods go into the death vault and
		// are released onto the same shoulders after respawn (same path as logout capture).
		std::unordered_map<std::uint64_t, TravelPet> pets;
		const std::string cryopod = "PrimalItem_WeaponEmptyCryopod";
		// A pet the game took off the shoulder shortly before Die() is captured too (Hook_ShoulderClear records it).
		const bool recently_cleared = std::ranges::any_of(g_recent_shoulder_clears,
			[character](RecentShoulderClear& r) { return r.character.Get() == character && r.pet.Get(); });
		if ((over_void || InAnyGroup(g_cfg.death.shoulder_pet_groups, groups)) && !MatchesList(cryopod, g_cfg.blocked) && !MatchesList(cryopod, g_cfg.initial) &&
			(character->MountedDinoField().Get() || character->SecondaryMountedDinoField().Get() || recently_cleared) &&
			g_preparing_pets.insert(key).second)
		{
			auto done = [&](const std::string*) { g_preparing_pets.erase(key); };
			const std::unique_ptr<const std::string, decltype(done)> preparing(&key, done);
			if (auto* inv = ReadyInventory(pc, nullptr, true))
				pets = PrepareTravelPets(pc, character, inv, nullptr, true, nullptr, kRecentShoulderClearSeconds);
		}
		if (!categories && pets.empty())
			return false;
		auto pending = Store(pc, false, StorePurpose::Death, true, pets.empty() ? nullptr : &pets, nullptr, false, categories);
		if (!pending)
			return false;
		const std::string journal_id = pending->journal.id;
		const size_t count = FinishStore(*pending);
		if (!count)
			return false;
		g_last_death_store[key] = now;
		Log::GetLog()->info("LogoutVaults: saved {} item stack(s) of {} at death{} in journal {} (equipped {}, hotbar {}, inventory {}, shoulder pets {})",
			count, key, over_void ? " over the void" : "", journal_id, (categories & kDeathEquipped) != 0, (categories & kDeathHotbar) != 0,
			(categories & kDeathInventory) != 0, pets.size());
		Tell(pc, std::to_string(count) + (over_void ?
			" item stack(s) were saved and return when you respawn. You died over the void, where a bag doesn't last." :
			" item stack(s) were saved and return when you respawn. Anything else is on your body."));
		return true;
	}

	bool RecordTravelUpload(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
	{
		if (!g_alive || !g_world_ready || !g_travel_schema_ready || !g_travel_hooks || g_travel_stages.empty())
			return true;
		const auto stage = g_travel_stages.find(KeyOf(pc));
		if (stage == g_travel_stages.end())
			return true;
		auto* character = pc->GetPlayerCharacter();
		if (!character || character->GetLinkedPlayerDataID() != stage->second.survivor_id)
			return true;
		if (stage->second.has_pets)
		{
			if (g_boss_held_journals.contains(stage->second.journal_id))
			{
				Tell(pc, "Your prepared pet is waiting for boss-fight recovery.");
				return false;
			}
			const auto submitted = Now();
			auto* staged_terminal = static_cast<UPrimalInventoryComponent*>(stage->second.terminal.Get());
			// The stock cluster picker submits the player's inventory. The server still tracks the open terminal.
			const bool player_inventory = terminal && terminal == pc->GetPlayerInventory();
			auto& viewing = pc->RemoteViewingInventoriesField();
			const bool viewing_stage = staged_terminal && std::ranges::any_of(viewing,
				[staged_terminal](auto& entry) { return entry.Get() == staged_terminal; });
			if (!staged_terminal || stage->second.return_at <= submitted ||
				(terminal != staged_terminal && !(player_inventory && viewing_stage)))
			{
				Log::GetLog()->info("LogoutVaults: rejected pet travel upload for journal {} (inventory: {}, original terminal open: {})",
					stage->second.journal_id, player_inventory ? "player" : (terminal ? "remote" : "none"), viewing_stage);
				Tell(pc, "Finish or cancel the pet preparation at the original travel terminal first.");
				return false;
			}
			const auto deadline = submitted + kTravelWindowSeconds;
			stage->second.pet_submitted_at = submitted;
			stage->second.return_at = deadline;
			g_worker->Post([id = stage->second.journal_id, source = g_session, submitted, deadline](Db& db)
			{
				const bool ok = db.Exec("UPDATE lv_travel_pet_stage p JOIN lv_travel_stage t ON t.vault_id=p.vault_id "
					"JOIN lv_vault v ON v.id=p.vault_id SET p.submitted_at=" + std::to_string(submitted) +
					", t.return_at=" + std::to_string(deadline) + " WHERE v.journal_id='" + db.Esc(id) +
					"' AND v.session='" + db.Esc(source) + "' AND p.boss_hold=0 AND t.restore_server IS NULL") >= 0;
				ReportDb(ok, "submitting pet travel", db.LastError());
			});
			Log::GetLog()->info("LogoutVaults: submitted pet travel upload for journal {} (inventory: {})",
				stage->second.journal_id, player_inventory ? "player" : "travel terminal");
		}
		if (!g_cfg.travel_save_on_arrival || !g_save_hook_installed)
			return true;
		for (const auto& id : stage->second.extra_journals)
			if (const auto extra = std::ranges::find(g_unsaved, id, &UnsavedJournal::id); extra != g_unsaved.end())
				extra->upload_until = std::chrono::steady_clock::now() + std::chrono::seconds(kTravelWindowSeconds);
		const auto journal = std::ranges::find(g_unsaved, stage->second.journal_id, &UnsavedJournal::id);
		if (journal != g_unsaved.end())
			journal->upload_until = std::chrono::steady_clock::now() + std::chrono::seconds(kTravelWindowSeconds);
		return true;
	}

	// --- Travel prompt ------------------------------------------------------------------------------
	bool ViewingTerminal(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
	{
		if (!pc || !terminal) return false;
		auto& viewing = pc->RemoteViewingInventoriesField();
		return std::any_of(viewing.begin(), viewing.end(), [terminal](auto& entry) { return entry.Get() == terminal; });
	}

	// Items the stock client refuses to transfer and that the travel vault would take (same filters as Store).
	bool CarriesRestricted(UPrimalInventoryComponent* inv)
	{
		for (UPrimalItem* item : inv->InventoryItemsField())
		{
			if (!item || item->bIsEngram().Get() || !item->IsPreventUploadIncludingLiveTuning())
				continue;
			const std::string cls = ToStd(AsaApi::IApiUtils::GetItemBlueprint(item));
			if (!PetTravel::IsGeneratedItem(cls) && !MatchesList(cls, g_cfg.blocked) && !MatchesList(cls, g_cfg.initial))
				return true;
		}
		return false;
	}

	// The AsaApiUtils mod's singleton, found without AsaApi's unchecked [0] (crash when the mod's class exists
	// but no actor has spawned). A miss is remembered for five minutes: probing loads a class.
	AActor* ApiUtilsSingleton()
	{
		static FWeakObjectPtr cached;
		static long long missed_at = 0;
		if (auto* found = static_cast<AActor*>(cached.Get()))
			return found;
		const long long now = Now();
		if (missed_at && now - missed_at < 300)
			return nullptr;
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		AActor* actor = nullptr;
		if (ACustomActorList* list = UVictoryCore::GetCustomActorList(world, "ApiUtilsCCA"); list && list->ActorListField().Num() > 0)
			actor = list->ActorListField()[0];
		if (!actor)
			if (UClass* cls = UVictoryCore::BPLoadClass("Blueprint'/AsaApiUtils/ApiUtilsSingleton.ApiUtilsSingleton'"))
			{
				TArray<AActor*> actors;
				UGameplayStatics::GetAllActorsOfClass(world, cls, &actors);
				if (actors.Num() > 0)
					actor = actors[0];
			}
		if (!actor) { missed_at = now; return nullptr; }
		cached = actor;
		missed_at = 0;
		return actor;
	}

	void ExplainTravelPrompt(AShooterPlayerController* pc, const std::string& key)
	{
		if (AActor* singleton = ApiUtilsSingleton())
			if (UFunction* add = singleton->ClassPrivateField()->FindFunctionByName(FName("AddNotification"), EIncludeSuperFlag::IncludeSuper))
			{
				AddNotification_Params params;
				params.Notification.Text = ToF(g_cfg.travel_prompt_text);
				params.Notification.RecipientEOS.Add(ToF(key));
				params.Notification.DisplayTime = g_cfg.travel_prompt_seconds;
				params.Notification.DisplayScale = g_cfg.travel_prompt_scale;
				const Position anchor = g_cfg.travel_prompt_position == "Left" ? Position::Left :
					g_cfg.travel_prompt_position == "Center" ? Position::Center : Position::Right;
				params.Notification.NotificationScreenPosition = anchor;
				params.Notification.TextJustification = anchor;
				// bAddToChat puts the notification into the chat box area instead of on screen (2026-11-30: Center
				// rendered bottom-left over chat). On screen only; a plain chat line below keeps it readable later.
				params.Notification.bAddToChat = false;
				params.Notification.TextColor = FLinearColor(1.f, 1.f, 0.4f, 1.f);
				params.Notification.BackgroundColor = FLinearColor(0.f, 0.f, 0.f, 0.6f);
				singleton->ProcessEvent(add, &params);
				Tell(pc, g_cfg.travel_prompt_text);
				return;
			}
		Tell(pc, g_cfg.travel_prompt_text);
	}

	void SendTravelPrompt(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
	{
		const std::string key = KeyOf(pc);
		auto& state = g_travel_prompts[key];
		state.controller = pc;
		state.terminal = terminal;
		state.sent_at = Now();
		state.pending = true;
		state.shown = false;
		state.show_at = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(static_cast<long long>(g_cfg.travel_prompt_delay_seconds * 1000.0));
		ExplainTravelPrompt(pc, key);
		Log::GetLog()->info("LogoutVaults: travel prompt explained to {}, prompt in {:.1f}s", key, g_cfg.travel_prompt_delay_seconds);
	}

	// Per frame: open the stock prompt once the explanation had its head start, if the terminal is still open.
	void ShowDueTravelPrompts()
	{
		if (g_travel_prompts.empty())
			return;
		const auto now = std::chrono::steady_clock::now();
		for (auto& [key, state] : g_travel_prompts)
		{
			if (!state.pending || state.shown || now < state.show_at)
				continue;
			auto* pc = static_cast<AShooterPlayerController*>(state.controller.Get());
			auto* terminal = static_cast<UPrimalInventoryComponent*>(state.terminal.Get());
			if (!pc || !ViewingTerminal(pc, terminal))
			{
				state.pending = false;
				state.sent_at = 0; // closed before the prompt: reopening asks again at once
				Log::GetLog()->info("LogoutVaults: travel prompt for {} dropped, terminal closed before it showed", key);
				continue;
			}
			state.shown = true;
			state.sent_at = Now(); // answer window starts with the prompt
			pc->ClientShowTransferredPlayerConfirmationDialog();
			Log::GetLog()->info("LogoutVaults: travel prompt shown to {}", key);
		}
	}

	// Called after ARK opened a remote inventory (and after pet preparation / the travel structure ran).
	void MaybeTravelPrompt(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal, bool forced)
	{
		if (!g_cfg.travel_prompt || !pc || !terminal || !terminal->bIsTributeInventory().Get())
			return; // not a travel terminal: silent
		const std::string key = KeyOf(pc);
		auto skip = [&](const char* why)
		{
			Log::GetLog()->info("LogoutVaults: no travel prompt for {}: {}", key, why);
			if (forced) Tell(pc, std::string("No travel prompt: ") + why + ".");
		};
		// Without the answer hook an Accept would reach the game mode's real transfer handler: never prompt then.
		if (!g_travel_prompt_installed) return skip("answer hook not installed");
		if (!g_alive || !g_world_ready || !g_codec || ShuttingDown()) return skip("plugin not ready");
		if (!g_travel_schema_ready || !g_travel_hooks) return skip("travel staging unavailable on this server");
		AActor* owner = terminal->OwnerPrivateField();
		if (owner && !g_cfg.travel_structure_blueprint.empty() &&
			TravelBlueprintPath(ToStd(AsaApi::IApiUtils::GetBlueprint(owner))) == g_cfg.travel_structure_blueprint)
			return skip("travel structure stages restricted items itself");
		auto* inv = ReadyInventory(pc);
		if (!IsEosId(key) || !inv) return skip("character not ready");
		if (!HasPermission(key)) return skip("no permission");
		if (g_preparing_pets.contains(key)) return skip("pet preparation running");
		if (!CarriesRestricted(inv))
		{
			Log::GetLog()->info("LogoutVaults: no travel prompt for {}: nothing restricted carried", key);
			if (forced) Tell(pc, "You are not carrying anything that needs packing for travel.");
			return;
		}
		const long long now = Now();
		if (const auto it = g_travel_prompts.find(key); it != g_travel_prompts.end())
		{
			if (it->second.pending && now - it->second.sent_at <= kTravelPromptAnswerSeconds)
				return skip("still waiting for the answer to the last prompt");
			if (!forced && it->second.terminal.Get() == terminal && now - it->second.sent_at < g_cfg.travel_prompt_reask_seconds)
				return skip("asked at this terminal moments ago");
		}
		SendTravelPrompt(pc, terminal);
	}

	void StageRestrictedForTravel(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
	{
		const std::string key = KeyOf(pc);
		if (!ViewingTerminal(pc, terminal))
		{
			Tell(pc, "Keep the travel terminal open while answering. Use " + g_cfg.travel_prompt_command + " to be asked again.");
			return;
		}
		if (!g_preparing_pets.insert(key).second)
			return;
		auto done = [&](const std::string*) { g_preparing_pets.erase(key); };
		const std::unique_ptr<const std::string, decltype(done)> preparing(&key, done);
		// No junk drop / discard here: Accept is not travel (the player may still close the terminal). Junk is
		// handled when travel is confirmed; Store leaves junk out of travel vaults.
		auto pending = Store(pc, false, StorePurpose::Travel, true);
		if (!pending)
		{
			Tell(pc, "Nothing needed packing.");
			return;
		}
		const std::string journal_id = pending->journal.id;
		const auto survivor = pending->journal.travel_survivor_id;
		const auto return_at = pending->journal.travel_return_at;
		TraceTravelInventory(pc, "prompt_before_staging");
		const size_t count = FinishStore(*pending);
		TraceTravelInventory(pc, "prompt_after_staging");
		if (!count)
			return;
		if (auto stage = g_travel_stages.find(key); stage != g_travel_stages.end())
			stage->second.extra_journals.push_back(journal_id);
		else
		{
			TravelStage fresh;
			fresh.terminal = terminal;
			fresh.journal_id = journal_id;
			fresh.survivor_id = survivor;
			fresh.return_at = return_at;
			g_travel_stages.emplace(key, std::move(fresh));
		}
		Log::GetLog()->info("LogoutVaults: travel prompt accepted by {}: {} restricted stack(s) staged in journal {}", key, count, journal_id);
		Tell(pc, std::to_string(count) + " item stack(s) packed for travel. Choose your destination; they return here if you don't go.");
	}

	void CmdTravelPrompt(AShooterPlayerController* pc, FString*, int, int)
	{
		try
		{
			if (!pc || !g_cfg.travel_prompt) return;
			for (auto& entry : pc->RemoteViewingInventoriesField())
				if (auto* inv = static_cast<UPrimalInventoryComponent*>(entry.Get()); inv && inv->bIsTributeInventory().Get())
				{
					MaybeTravelPrompt(pc, inv, true);
					return;
				}
			Tell(pc, "Open a travel terminal (obelisk, transmitter, city terminal) first.");
		}
		catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: travel prompt command failed: {}", e.what()); }
	}

	// --- Chibi naming -------------------------------------------------------------------------------
	// The chibi's name is its CustomItemDescription (shown as "<name> - <chibi>"); the BP's equip prompt only
	// asks while it is empty. "/chibiname <name>" writes it on the equipped chibi; no name shows the current one.
	void CmdChibiName(AShooterPlayerController* pc, FString* message, int, int)
	{
		try
		{
			if (!pc || !g_alive || !g_world_ready) return;
			std::string text = message ? ToStd(*message) : std::string();
			const auto space = text.find(' ');
			text = space == std::string::npos ? std::string() : text.substr(space + 1);
			std::string name;
			for (const unsigned char c : text)
				if (c >= 0x20 && c != 0x7F) name += static_cast<char>(c);
			while (!name.empty() && name.front() == ' ') name.erase(name.begin());
			while (!name.empty() && name.back() == ' ') name.pop_back();

			auto* inv = ReadyInventory(pc);
			UPrimalItem* chibi = nullptr;
			if (inv)
				for (UPrimalItem* item : inv->EquippedItemsField())
					if (item && IsChibi(item)) { chibi = item; break; }
			if (!chibi)
			{
				Tell(pc, "Equip the chibi you want to name first.");
				return;
			}
			if (name.empty())
			{
				const std::string current = ToStd(chibi->CustomItemDescriptionField());
				Tell(pc, current.empty() ? "Your chibi has no name. Use " + g_cfg.chibi_name_command + " <name>."
					: "Your chibi is named \"" + current + "\". Use " + g_cfg.chibi_name_command + " <name> to rename it.");
				return;
			}
			// limit counted in characters, not UTF-8 bytes
			const FString wide = ToF(name);
			FString cut = wide.Len() > g_cfg.chibi_name_max_length ? wide.Left(g_cfg.chibi_name_max_length) : wide;
			chibi->CustomItemDescriptionField() = cut;
			chibi->UpdatedItem(false, false);
			Log::GetLog()->info("LogoutVaults: {} named their chibi \"{}\"", KeyOf(pc), ToStd(cut));
			Tell(pc, "Chibi named \"" + ToStd(cut) + "\".");
		}
		catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: chibi name command failed: {}", e.what()); }
	}

	void CloseTravelStage(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
	{
		if (!g_alive || !g_world_ready || !pc || g_travel_stages.empty())
			return;
		const std::string key = KeyOf(pc);
		const auto stage = g_travel_stages.find(key);
		if (stage == g_travel_stages.end() || stage->second.terminal.Get() != terminal || stage->second.pet_submitted_at)
			return;
		const long long return_at = Now() + kTravelCloseGraceSeconds;
		const std::string journal_id = stage->second.journal_id;
		std::vector<std::string> journals{ journal_id };
		journals.insert(journals.end(), stage->second.extra_journals.begin(), stage->second.extra_journals.end());
		g_worker->Post([key, journal_id, journals, return_at](Db& db)
		{
			std::string ids;
			for (const auto& id : journals) ids += (ids.empty() ? "'" : ",'") + db.Esc(id) + "'";
			const bool ok = db.Exec("UPDATE lv_travel_stage t JOIN lv_vault v ON v.id=t.vault_id SET t.return_at=LEAST(t.return_at," +
				std::to_string(return_at) + ") WHERE v.journal_id IN (" + ids + ") AND t.restore_server IS NULL") >= 0;
			ReportDb(ok, "closing a travel stage", db.LastError());
			if (ok)
				g_queue.Post([key, journal_id, return_at]
				{
					if (const auto it = g_travel_stages.find(key); it != g_travel_stages.end() && it->second.journal_id == journal_id)
						it->second.return_at = (std::min)(it->second.return_at, return_at);
				});
		});
	}

	bool BeginBossAttempt(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal, const FItemNetID& recipe_id)
	{
		if (!g_alive || !g_world_ready || !pc || !terminal || !g_boss_recipe ||
			(!g_cfg.travel_prepare_pets && g_travel_stages.empty()) || !terminal->bIsTributeInventory().Get())
			return true;
		auto& viewing = pc->RemoteViewingInventoriesField();
		if (std::none_of(viewing.begin(), viewing.end(), [terminal](auto& entry) { return entry.Get() == terminal; }))
			return true;
		auto* recipe = PetTravel::FindItem(terminal, recipe_id);
		if (!recipe)
			return true;
		const bool extinction_recipe = g_ex_boss_recipe && recipe->ClassField()->IsChildOf(g_ex_boss_recipe);
		// Extinction: regional Titans are open world without ascension, and King Titan keeps the pets with the
		// survivors for the fight (TickKingTitanAscension pods them when the ascension timer starts). Prepared pets
		// return when the terminal closes.
		if (extinction_recipe || !recipe->ClassField()->IsChildOf(g_boss_recipe))
			return true;
		const std::string initiator = KeyOf(pc);
		BossAttempt attempt;
		attempt.initiator = pc;
		attempt.terminal = terminal;
		attempt.requested = Now();
		attempt.requested_game_time = AsaApi::GetApiUtils().GetWorld()->TimeSecondsField();
		attempt.mission = PetTravel::Blueprint(recipe).find("/game/lostcolony/") != std::string::npos;
		Log::GetLog()->info("LogoutVaults: boss tribute submitted by {} at {}", initiator, PetTravel::Blueprint(terminal));
		if (g_cfg.travel_pet_trace_only)
		{
			ForEachPlayer([&](AShooterPlayerController* observer)
			{
				auto& watched = observer->RemoteViewingInventoriesField();
				if (std::any_of(watched.begin(), watched.end(), [terminal](auto& entry) { return entry.Get() == terminal; }))
					if (auto* body = observer->GetPlayerCharacter())
						attempt.members.emplace(KeyOf(observer), BossMember{"", body->GetLinkedPlayerDataID()});
			});
		}
		for (auto& [key, stage] : g_travel_stages)
		{
			if (!stage.has_pets || stage.pet_submitted_at || stage.terminal.Get() != terminal ||
				g_boss_held_journals.contains(stage.journal_id))
				continue;
			std::string error;
			if (!WriteFileDurable(JournalPath(stage.journal_id, L".lvboss"), "Boss recovery pending\n", error))
			{
				Log::GetLog()->error("LogoutVaults: cannot hold staged pet for boss fight: {}", error);
				for (auto& [unused, member] : attempt.members) member.release = true;
				g_boss_attempts.push_back(std::move(attempt));
				Tell(pc, "Boss summon paused because a prepared pet could not be held safely. Retry after recovery.");
				return false;
			}
			g_boss_held_journals.emplace(stage.journal_id, key);
			attempt.members.insert_or_assign(key, BossMember{stage.journal_id, stage.survivor_id});
			g_worker->Post([id = stage.journal_id](Db& db)
			{
				const bool ok = UpdateBossHold(db, id, true);
				ReportDb(ok, "holding a pet for boss recovery", db.LastError());
			});
		}
		if (!attempt.members.empty())
			g_boss_attempts.push_back(std::move(attempt));
		return true;
	}

	void RequestBossRelease(const std::string& key, const std::string& journal, bool ascended = false, bool check_only = false)
	{
		if (journal.empty() || !g_boss_held_journals.contains(journal) || !g_boss_release_requested.insert(journal).second)
			return;
		g_worker->Post([key, journal, ascended, check_only](Db& db)
		{
			bool ok = false;
			if (check_only)
			{
				const auto rows = db.Query("SELECT p.boss_hold FROM lv_travel_pet_stage p JOIN lv_vault v ON v.id=p.vault_id "
					"WHERE v.journal_id='" + db.Esc(journal) + "'");
				ok = rows && !rows->empty() && OptI(rows->front(), 0) == 0;
			}
			else
			{
				ok = UpdateBossHold(db, journal, false, ascended);
				ReportDb(ok, "releasing a boss pet hold", db.LastError());
			}
			g_queue.Post([key, journal, ok]
			{
				g_boss_release_requested.erase(journal);
				if (ok)
					ForgetBossHold(key, journal);
			});
		});
	}

	using TekCaveActors = TArray<AActor*, TSizedDefaultAllocator<32>>;

	std::optional<TekCaveActors> GetTekCaveOccupants(AActor* manager)
	{
		TekCaveActors actors;
		bool found_volume = false;
		for (const auto* field : { L"PlayerVolume", L"AltPlayerVolume" })
		{
			const auto volume = PetTravel::Read<ATogglePainVolume*>(manager, field);
			if (!volume)
				return std::nullopt;
			if (!*volume)
				continue;
			found_volume = true;
			TekCaveActors overlapped;
			(*volume)->GetOverlappedActors(&overlapped);
			for (auto* actor : overlapped)
				actors.AddUnique(actor);
		}
		if (!found_volume)
			return std::nullopt;
		return actors;
	}

	void StageTekCavePets(AShooterPlayerController* pc, AShooterCharacter* character)
	{
		if (ShuttingDown() || !pc || pc->GetPlayerCharacter() != character)
			return;
		const auto key = KeyOf(pc);
		const auto survivor = character->GetLinkedPlayerDataID();
		auto* inv = ReadyInventory(pc);
		if (!IsEosId(key) || !survivor || !inv || !HasPermission(key) || g_tek_cave_members.contains(key) ||
			!g_tek_cave_seen.insert(survivor).second)
			return;
		Log::GetLog()->info("LogoutVaults: survivor {} reached the Tek Cave player volume", key);
		TekCaveMember member;
		member.survivor = survivor;
		member.generation = g_tek_cave_generation;
		if (g_cfg.travel_pet_trace_only)
		{
			for (const auto& candidate : PetTravel::FindCandidates(character, inv))
				Log::GetLog()->info("LogoutVaults: Tek Cave trace {} pet {}:{} (attachment {})",
					key, candidate.pet.id1, candidate.pet.id2, static_cast<int>(candidate.pet.attachment));
		}
		else
		{
			const std::string cryopod = "PrimalItem_WeaponEmptyCryopod";
			if (MatchesList(cryopod, g_cfg.blocked) || MatchesList(cryopod, g_cfg.initial) ||
				!g_preparing_pets.insert(key).second)
				return;
			auto done = [&](const std::string*) { g_preparing_pets.erase(key); };
			const std::unique_ptr<const std::string, decltype(done)> preparing(&key, done);
			const auto pets = PrepareTravelPets(pc, character, inv, nullptr, false, "at Tek Cave entry");
			if (pets.empty())
				return;
			auto pending = Store(pc, false, StorePurpose::TekCavePets, false, &pets);
			const auto journal = pending ? pending->journal.id : std::string{};
			const auto stored = pending ? FinishStore(*pending) : 0;
			if (!stored)
			{
				Tell(pc, "The filled Tek Cave pet pod could not be vaulted. Check your inventory before continuing.");
				return;
			}
			member.journal = journal;
			Log::GetLog()->info("LogoutVaults: held {} Tek Cave pet(s) for {} in journal {}", stored, key, journal);
			Tell(pc, std::to_string(stored) + " pet(s) vaulted for the Tek Cave.");
		}
		g_tek_cave_members.emplace(key, std::move(member));
	}

	// Boss missions whose creature cap (20) counts shoulder pets: Genesis 1 Master Controller and Moeder, Lost Colony
	// Red-Handed. The Master Controller and Lost Colony fights end in ascension. Blueprint() paths are lowercase.
	bool IsAscensionMission(AActor* mission)
	{
		const auto path = PetTravel::Blueprint(mission);
		return path.find("/game/genesis/missions/vrbattle/") != std::string::npos ||
			path.find("/game/genesis/missions/eelbossfight/") != std::string::npos ||
			path.find("/game/lostcolony/missions/bossfight/") != std::string::npos;
	}

	// The mission teleport clears shoulder mounts (bPreventClearShoulderMountsForMissionTeleport is off), which would
	// leave the pets at the start point. Pod them first into a held vault, released like a Tek Cave hold.
	void StageMissionPets(AShooterPlayerController* pc, AShooterCharacter* character, AActor* mission)
	{
		if (ShuttingDown() || !pc || pc->GetPlayerCharacter() != character)
			return;
		const auto key = KeyOf(pc);
		const auto survivor = character->GetLinkedPlayerDataID();
		auto* inv = ReadyInventory(pc);
		if (!IsEosId(key) || !survivor || !inv || !HasPermission(key) || g_tek_cave_members.contains(key))
			return;
		TekCaveMember member;
		member.survivor = survivor;
		member.mission = true;
		member.held_at = Now();
		member.ascends = PetTravel::Blueprint(mission).find("/game/genesis/missions/eelbossfight/") == std::string::npos;
		const std::string cryopod = "PrimalItem_WeaponEmptyCryopod";
		if (!MatchesList(cryopod, g_cfg.blocked) && !MatchesList(cryopod, g_cfg.initial) && g_preparing_pets.insert(key).second)
		{
			auto done = [&](const std::string*) { g_preparing_pets.erase(key); };
			const std::unique_ptr<const std::string, decltype(done)> preparing(&key, done);
			const auto pets = PrepareTravelPets(pc, character, inv, nullptr, true, "at mission teleport");
			if (!pets.empty())
			{
				auto pending = Store(pc, false, StorePurpose::TekCavePets, false, &pets);
				const auto journal = pending ? pending->journal.id : std::string{};
				const auto stored = pending ? FinishStore(*pending) : 0;
				if (!stored)
					Tell(pc, "The filled pet pod could not be vaulted. Check your inventory.");
				else
				{
					member.journal = journal;
					Tell(pc, std::to_string(stored) + " shoulder pet(s) vaulted for this fight. They return when you come back, respawn, or download after ascending.");
				}
			}
		}
		Log::GetLog()->info("LogoutVaults: {} entered boss mission {}: shoulder pets {}", key, PetTravel::Blueprint(mission),
			member.journal.empty() ? std::string("none held") : "held in journal " + member.journal);
		g_tek_cave_members.emplace(key, std::move(member));
	}

	void ReleaseTekCavePets(const std::string& key, TekCaveMember& member)
	{
		if (member.releasing)
			return;
		if (member.journal.empty())
		{
			g_tek_cave_members.erase(key);
			return;
		}
		const bool ascended = member.ascension.succeeded;
		const auto journal = member.journal;
		if (ascended && g_cfg.travel_save_on_arrival && g_save_hook_installed)
			if (const auto pending = std::ranges::find(g_unsaved, journal, &UnsavedJournal::id); pending != g_unsaved.end())
				pending->upload_until = std::chrono::steady_clock::now() + std::chrono::seconds(kTravelWindowSeconds);
		member.releasing = true;
		g_worker->Post([key, journal, ascended](Db& db)
		{
			const std::string id = db.Esc(journal);
			const long long rows = db.Exec("UPDATE lv_travel_pet_stage p JOIN lv_vault v ON v.id=p.vault_id "
				"JOIN lv_travel_stage t ON t.vault_id=v.id SET p.boss_hold=0, p.submitted_at=0, t.return_at=" +
				std::string(ascended ? "-v.created_at" : "UNIX_TIMESTAMP()") + " WHERE v.journal_id='" + id +
				"' AND t.return_at=" + std::to_string(kTekCaveHeldReturnAt));
			ReportDb(rows >= 0, "releasing a Tek Cave pet vault", db.LastError());
			const auto stage = rows == 0 ? db.Query("SELECT t.return_at FROM lv_travel_stage t JOIN lv_vault v "
				"ON v.id=t.vault_id WHERE v.journal_id='" + id + "'") : std::nullopt;
			const bool ok = rows > 0 || (stage && !stage->empty() && OptI(stage->front(), 0) != kTekCaveHeldReturnAt);
			g_queue.Post([key, journal, ok]
			{
				const auto it = g_tek_cave_members.find(key);
				if (it == g_tek_cave_members.end() || it->second.journal != journal)
					return;
				if (!ok) { it->second.releasing = false; return; }
				g_tek_cave_members.erase(it);
				if (auto player = g_players.find(key); player != g_players.end())
					player->second.next_check = 0;
			});
		});
	}

	void TickTekCave()
	{
		auto* world = AsaApi::GetApiUtils().GetWorld();
		const bool observe_entry = g_cfg.travel_prepare_pets && g_cfg.store_on_ascension && g_tek_cave_class &&
			g_overseer_teleporter_class && g_boss_hooks &&
			(g_cfg.travel_pet_trace_only || (g_tek_cave_upload_hooks && g_codec));
		if (observe_entry && !g_tek_cave_manager.Get() && g_tick % 5 == 1)
		{
			TekCaveActors managers;
			TSubclassOf<AActor> cls;
			cls.uClass = g_tek_cave_class;
			UGameplayStatics::GetAllActorsOfClass(world, cls, &managers);
			if (managers.Num() == 1)
				g_tek_cave_manager = managers[0];
		}
		auto* manager = static_cast<AActor*>(g_tek_cave_manager.Get());
		const auto generation = PetTravel::Read<double>(manager, L"LastArenaActivatedTime");
		const auto pre_time = PetTravel::Read<double>(manager, L"PreTime");
		if (observe_entry && generation && *generation > 0 && pre_time && *pre_time > 0 &&
			PetTravel::Read<bool>(manager, L"bArenaActive") == true)
		{
			if (*generation != g_tek_cave_generation)
			{
				g_tek_cave_generation = *generation;
				g_tek_cave_door_closed = false;
				g_tek_cave_seen.clear();
				Log::GetLog()->info("LogoutVaults: Tek Cave countdown active for {:.0f} seconds", *pre_time);
			}
			const bool countdown_done = world->TimeSecondsField() >= *generation + *pre_time;
			if (!g_tek_cave_door_closed)
				if (const auto occupants = GetTekCaveOccupants(manager))
				{
					// Include players who entered in the last tick before the door closed.
					for (auto* actor : *occupants)
					{
						if (!actor || !actor->ClassField()->IsChildOf(AShooterCharacter::StaticClass()))
							continue;
						auto* body = static_cast<AShooterCharacter*>(actor);
						auto* controller = body->ControllerField().Get();
						if (controller && controller->ClassField()->IsChildOf(AShooterPlayerController::StaticClass()))
							StageTekCavePets(static_cast<AShooterPlayerController*>(controller), body);
					}
					if (countdown_done)
					{
						g_tek_cave_door_closed = true;
						for (auto& [key, member] : g_tek_cave_members)
						{
							if (member.generation != *generation || member.died || member.in_overseer_arena)
								continue;
							const bool inside = std::ranges::any_of(*occupants, [&](AActor* actor)
							{
								return actor && actor->ClassField()->IsChildOf(AShooterCharacter::StaticClass()) &&
									static_cast<AShooterCharacter*>(actor)->GetLinkedPlayerDataID() == member.survivor;
							});
							member.release = !inside;
							Log::GetLog()->info("LogoutVaults: Tek Cave door closed with {} {} the cave",
								key, inside ? "inside" : "outside");
						}
					}
				}
		}
		std::vector<std::string> ready;
		for (auto& [key, member] : g_tek_cave_members)
		{
			auto* pc = FindOnline(key);
			AShooterCharacter* body = nullptr;
			ReadyInventory(pc, &body);
			auto* upload_body = member.ascension.body.Get();
			if (!member.release && member.ascension.succeeded && (!upload_body || !pc || pc->PawnField().Get() != upload_body))
			{
				member.release = true;
				Log::GetLog()->info("LogoutVaults: {} pets for {} ready for ascension download recovery", member.mission ? "Boss mission" : "Tek Cave", key);
			}
			else if (!member.release && member.died && body && body != member.dead_body.Get() &&
				body->GetLinkedPlayerDataID() == member.survivor)
			{
				member.release = true;
				Log::GetLog()->info("LogoutVaults: {} pets for {} ready after respawn", member.mission ? "Mission" : "Tek Cave", key);
			}
			else if (!member.release && member.mission && !member.died && !member.ascension.requested && body &&
				body->GetLinkedPlayerDataID() == member.survivor && (!member.ascends || !RecentBossDefeat(key)) && g_tick % 30 == 7)
			{
				const long long now = Now();
				if (body->IsInMission())
					member.out_of_mission_since = 0;
				else if (!member.out_of_mission_since)
					member.out_of_mission_since = now;
				else if (now - member.out_of_mission_since >= kOutOfMissionSeconds)
				{
					member.release = true;
					Log::GetLog()->info("LogoutVaults: {} is no longer on a mission; held pets ready", key);
				}
			}
			// Tek Cave: inside at door closure, then left the cave alive without dying or ascending (a mod teleporter).
			if (!member.release && !member.mission && !member.died && !member.in_overseer_arena && !member.ascension.requested &&
				g_tek_cave_door_closed && member.generation == g_tek_cave_generation && body &&
				body->GetLinkedPlayerDataID() == member.survivor && !RecentBossDefeat(key) && g_tick % 30 == 11)
				if (const auto occupants = GetTekCaveOccupants(manager))
				{
					const long long now = Now();
					if (occupants->Contains(body))
						member.out_of_mission_since = 0;
					else if (!member.out_of_mission_since)
						member.out_of_mission_since = now;
					else if (now - member.out_of_mission_since >= kOutOfMissionSeconds)
					{
						member.release = true;
						Log::GetLog()->info("LogoutVaults: {} left the Tek Cave without dying or ascending; held pets ready", key);
					}
				}
			if (!member.release && member.mission && !member.died && !member.ascension.requested &&
				member.held_at && Now() - member.held_at > kMissionHoldFallbackSeconds && body &&
				body->GetLinkedPlayerDataID() == member.survivor)
			{
				member.release = true;
				Log::GetLog()->warn("LogoutVaults: mission pets for {} released after {} s without a return teleport", key,
					kMissionHoldFallbackSeconds);
			}
			if (member.release)
				ready.push_back(key);
		}
		for (const auto& key : ready)
			ReleaseTekCavePets(key, g_tek_cave_members.at(key));
	}

	// King Titan: inside = within the manager's TeleportActorsGatherRadius of BossArenaCenterLoc (the manager's own
	// CheckForActivePlayers test).
	std::optional<bool> InKingTitanArena(AActor* manager, AActor* actor)
	{
		if (!manager || !actor) return std::nullopt;
		auto* center = PetTravel::Read<AActor*>(manager, L"BossArenaCenterLoc").value_or(nullptr);
		const auto radius = PetTravel::Read<double>(manager, L"TeleportActorsGatherRadius");
		if (!center || !radius || *radius <= 0) return std::nullopt;
		UE::Math::TVector<double> a(0.0, 0.0, 0.0), b(0.0, 0.0, 0.0);
		center->GetActorLocation(&a);
		actor->GetActorLocation(&b);
		const double dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
		return dx * dx + dy * dy + dz * dz <= *radius * *radius;
	}

	FWeakObjectPtr g_king_titan_manager;
	bool g_king_titan_ascension = false;

	// Final-boss kill without ClientNotifyDefeatedDino: pod the survivor's shoulder pets now (pods stay in the
	// inventory, see g_ascension_pods) and record a boss defeat so the forced upload is stored as ascension.
	void PodForAscension(AShooterPlayerController* pc, const char* where)
	{
		AShooterCharacter* body = nullptr;
		auto* inv = ReadyInventory(pc, &body);
		const std::string key = KeyOf(pc);
		if (!inv || !body || body->IsDead() || !IsEosId(key))
			return;
		g_boss_defeats[key] = std::chrono::steady_clock::now();
		std::size_t podded = 0;
		const std::string cryopod = "PrimalItem_WeaponEmptyCryopod";
		if (!MatchesList(cryopod, g_cfg.blocked) && !MatchesList(cryopod, g_cfg.initial) && g_preparing_pets.insert(key).second)
		{
			try
			{
				auto pets = PrepareTravelPets(pc, body, inv, nullptr, true, "before ascension", 0.0);
				podded = pets.size();
				if (!pets.empty())
					g_ascension_pods[key].insert(pets.begin(), pets.end());
			}
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: ascension pet capture for {} failed: {}", key, e.what()); }
			g_preparing_pets.erase(key);
		}
		Log::GetLog()->info("LogoutVaults: {} is in the {} at ascension: {} shoulder pet(s) podded; "
			"the upload within {:.0f} s is treated as ascension", key, where, podded, kAscensionUploadWindowSeconds);
	}

	// King Titan: the kill starts AscensionDelay (120 s) and sets AscensionDelayStartTime on BossArenaManager_FZ.
	// Survivors inside the arena then get their shoulder pets podded (pods stay in the inventory) and a boss defeat
	// is recorded, so the forced upload that follows is stored as ascension (the game sends no ClientNotifyDefeatedDino).
	void TickKingTitanAscension()
	{
		if (!g_ex_boss_arena_manager || !g_cfg.store_on_ascension || !g_cfg.travel_prepare_pets || !g_codec || g_tick % 30 != 0)
			return;
		auto* manager = static_cast<AActor*>(g_king_titan_manager.Get());
		if (!manager)
		{
			TArray<AActor*, TSizedDefaultAllocator<32>> candidates;
			TSubclassOf<AActor> cls;
			cls.uClass = g_ex_boss_arena_manager;
			UGameplayStatics::GetAllActorsOfClass(AsaApi::GetApiUtils().GetWorld(), cls, &candidates);
			if (candidates.Num() == 0 || !candidates[0])
				return;
			manager = candidates[0];
			g_king_titan_manager = manager;
		}
		const bool pending = PetTravel::Read<double>(manager, L"AscensionDelayStartTime").value_or(0.0) > 0.0;
		if (!pending)
		{
			g_king_titan_ascension = false;
			return;
		}
		if (g_king_titan_ascension)
			return;
		g_king_titan_ascension = true;
		Log::GetLog()->info("LogoutVaults: King Titan defeated, ascension pending");
		ForEachPlayer([&](AShooterPlayerController* pc)
		{
			AShooterCharacter* body = nullptr;
			if (ReadyInventory(pc, &body) && body && !body->IsDead() && InKingTitanArena(manager, body) == true)
				PodForAscension(pc, "King Titan arena");
		});
	}

	// Genesis 1 Master Controller: the final stage mission sets BossWasKilled? when the boss dies; the ascension
	// follows after the death sequence. Every survivor still on the mission gets the King Titan treatment.
	UClass* g_gen1_final_stage_class = nullptr;
	std::unordered_set<std::uint64_t> g_gen1_handled; // mission actor address ^ death time bits

	void TickGenesisAscension()
	{
		if (!g_gen1_final_stage_class || !g_cfg.store_on_ascension || !g_cfg.travel_prepare_pets || !g_codec || g_tick % 30 != 15)
			return;
		TArray<AActor*, TSizedDefaultAllocator<32>> missions;
		TSubclassOf<AActor> cls;
		cls.uClass = g_gen1_final_stage_class;
		UGameplayStatics::GetAllActorsOfClass(AsaApi::GetApiUtils().GetWorld(), cls, &missions);
		for (auto* mission : missions)
		{
			if (!mission || PetTravel::Read<bool>(mission, L"BossWasKilled?") != true)
				continue;
			const double died_at = PetTravel::Read<double>(mission, L"BossDeathTime").value_or(0.0);
			std::uint64_t bits = 0;
			std::memcpy(&bits, &died_at, sizeof bits);
			if (!g_gen1_handled.insert(reinterpret_cast<std::uintptr_t>(mission) ^ bits).second)
				continue;
			Log::GetLog()->info("LogoutVaults: Master Controller defeated in {}, ascension pending", PetTravel::Blueprint(mission));
			TArray<AShooterCharacter*, TSizedDefaultAllocator<32>> players;
			static_cast<AMissionType*>(mission)->GetAllPlayersOnMission(players);
			for (auto* body : players)
			{
				if (!body || body->IsDead())
					continue;
				auto* controller = body->ControllerField().Get();
				if (controller && controller->ClassField()->IsChildOf(AShooterPlayerController::StaticClass()))
					PodForAscension(static_cast<AShooterPlayerController*>(controller), "Master Controller mission");
			}
		}
	}

	// Lost Colony: the palace tribute holds the pets prepared at the terminal, then the game adds the survivor to the
	// Red-Handed mission. Release follows the mission: respawn after a death, 30 s out of every mission, the
	// ascension download, or no mission within 120 s of the tribute (rejected).
	void TickMissionBossAttempt(BossAttempt& attempt, long long now)
	{
		for (auto& [key, member] : attempt.members)
		{
			if (!member.journal.empty() && !g_boss_held_journals.contains(member.journal))
			{
				member.release = true;
				continue;
			}
			auto* pc = FindOnline(key);
			auto* upload_body = member.ascension.body.Get();
			const bool old_body_gone = !upload_body || !pc || pc->PawnField().Get() != upload_body;
			if (member.ascension.succeeded)
			{
				if (old_body_gone)
				{
					if (!member.release)
						Log::GetLog()->info("LogoutVaults: boss mission pets for {} ready for ascension download recovery", key);
					member.release = true;
					RequestBossRelease(key, member.journal, true);
				}
				continue;
			}
			if (member.ascension.requested && !member.died)
			{
				if (pc && old_body_gone && g_tick % 5 == 0)
					RequestBossRelease(key, member.journal, false, true);
				continue;
			}
			AShooterCharacter* body = nullptr;
			ReadyInventory(pc, &body);
			const bool same_survivor = body && body->GetLinkedPlayerDataID() == member.survivor &&
				(!member.died || member.dead_body.Get() != body);
			const bool in_mission = same_survivor && body->IsInMission();
			if (in_mission && !member.entered)
			{
				member.entered = true;
				Log::GetLog()->info("LogoutVaults: survivor {} is on the boss mission; prepared pets stay held", key);
			}
			if (member.died)
			{
				if (member.respawned && same_survivor && !member.release)
				{
					Log::GetLog()->info("LogoutVaults: survivor {} ready for respawn pet recovery", key);
					member.release = true;
				}
			}
			else if (member.entered && same_survivor && !in_mission && !RecentBossDefeat(key))
			{
				if (!member.out_of_mission_since)
					member.out_of_mission_since = now;
				else if (now - member.out_of_mission_since >= kOutOfMissionSeconds && !member.release)
				{
					Log::GetLog()->info("LogoutVaults: survivor {} left the boss mission; prepared pets ready", key);
					member.release = true;
				}
			}
			else if (in_mission)
				member.out_of_mission_since = 0;
			else if (!member.entered && now >= attempt.requested + 120)
				member.release = true; // the tribute never started the mission
			if (member.release)
				RequestBossRelease(key, member.journal);
		}
		std::erase_if(attempt.members, [](const auto& kv)
		{
			return kv.second.release && !g_boss_held_journals.contains(kv.second.journal);
		});
	}

	void TickBossAttempts(long long now)
	{
		if (g_boss_attempts.empty()) return;
		for (auto& attempt : g_boss_attempts)
		{
			if (attempt.mission)
			{
				TickMissionBossAttempt(attempt, now);
				continue;
			}
			auto* initiator = static_cast<AShooterPlayerController*>(attempt.initiator.Get());
			auto* manager = static_cast<AActor*>(attempt.manager.Get());
			bool can_observe_rejection = false;
			if (initiator && !manager && g_boss_arena_manager && !attempt.arena_generation)
			{
				TArray<AActor*, TSizedDefaultAllocator<32>> candidates;
				TSubclassOf<AActor> cls;
				cls.uClass = g_boss_arena_manager;
				UGameplayStatics::GetAllActorsOfClass(AsaApi::GetApiUtils().GetWorld(), cls, &candidates);
				for (auto* candidate : candidates)
				{
					const auto caster = PetTravel::Read<AShooterPlayerController*>(candidate, L"InstigatedByPC");
					const auto waiting = PetTravel::Read<bool>(candidate, L"bAwaitingIncomingTeleport");
					can_observe_rejection |= caster.has_value() && waiting.has_value();
					const auto active = PetTravel::Read<bool>(candidate, L"bArenaActive");
					const auto generation = PetTravel::Read<double>(candidate, L"LastArenaActivatedTime");
					if (caster == initiator && (waiting == true ||
						(active == true && generation && *generation >= attempt.requested_game_time)))
					{
						manager = candidate;
						attempt.manager = candidate;
						if (waiting == true)
							break;
					}
				}
			}
			bool countdown = false;
			if (initiator && g_boss_teleporter)
				if (auto* body = initiator->GetPlayerCharacter())
				{
					TArray<APrimalBuff*, TSizedDefaultAllocator<32>> buffs;
					body->GetBuffs(&buffs);
					for (auto* buff : buffs)
						if (buff && buff->ClassField()->IsChildOf(g_boss_teleporter) &&
							PetTravel::Read<bool>(buff, L"IsNotActuallyBossTeleporter") == false)
							countdown = true;
				}
			if (countdown && !attempt.first_countdown)
			{
				attempt.first_countdown = now;
				Log::GetLog()->info("LogoutVaults: observed stock boss teleport countdown");
			}
			const auto awaiting = PetTravel::Read<bool>(manager, L"bAwaitingIncomingTeleport");
			can_observe_rejection |= awaiting.has_value();
			if (awaiting == true && !attempt.awaiting_logged)
			{
				attempt.awaiting_logged = true;
				Log::GetLog()->info("LogoutVaults: arena is awaiting the boss teleport");
			}
			const auto generation = PetTravel::Read<double>(manager, L"LastArenaActivatedTime");
			const bool active = PetTravel::Read<bool>(manager, L"bArenaActive") == true;
			if (!attempt.arena_generation && (attempt.first_countdown || attempt.awaiting_logged) &&
				active && generation && *generation > 0 && *generation >= attempt.requested_game_time)
			{
				attempt.arena_generation = *generation;
				attempt.entered_at = now;
				Log::GetLog()->info("LogoutVaults: arena accepted the boss teleport");
			}
			const bool same_arena = attempt.arena_generation > 0 && generation == attempt.arena_generation;
			const auto home = PetTravel::Read<double>(manager, L"TeleportToHomeStartedAtTime");
			if (same_arena && home && *home >= attempt.arena_generation && !attempt.return_logged)
			{
				attempt.return_logged = true;
				Log::GetLog()->info("LogoutVaults: boss completed, waiting for survivors to exit");
			}
			for (auto& [key, member] : attempt.members)
			{
				if (!member.journal.empty() && !g_boss_held_journals.contains(member.journal))
				{
					member.release = true;
					continue;
				}
				auto* pc = FindOnline(key);
				auto* upload_body = member.ascension.body.Get();
				const bool old_body_gone = !upload_body || !pc || pc->PawnField().Get() != upload_body;
				if (member.ascension.succeeded)
				{
					if (old_body_gone)
					{
						if (!member.release)
							Log::GetLog()->info("LogoutVaults: boss arena pets for {} ready for ascension download recovery", key);
						member.release = true;
						RequestBossRelease(key, member.journal, true);
					}
					continue;
				}
				if (member.ascension.requested && !member.died)
				{
					if (pc && old_body_gone && g_tick % 5 == 0)
						RequestBossRelease(key, member.journal, false, true);
					continue;
				}
				AShooterCharacter* body = nullptr;
				ReadyInventory(pc, &body);
				const auto inside = manager && body && (same_arena || member.died || member.teleported_home)
					? PetTravel::InBossArena(manager, body) : std::nullopt;
				const bool same_survivor = body && body->GetLinkedPlayerDataID() == member.survivor &&
					(!member.died || member.dead_body.Get() != body);
				if (!member.entered && same_survivor && inside == true)
				{
					member.entered = true;
					Log::GetLog()->info("LogoutVaults: survivor {} entered boss arena", key);
				}
				if (BossPetReadyToRestore(member.entered, same_survivor, inside == false, member.teleported_home,
					member.died, member.respawned))
				{
					if (!member.release)
						Log::GetLog()->info("LogoutVaults: survivor {} ready for {} pet recovery", key, member.died ? "respawn" : "arena exit");
					member.release = true;
				}
				else if (!member.entered && same_arena && inside == false && now >= attempt.entered_at + kTravelCloseGraceSeconds)
					member.release = true; // this survivor was outside when the arena roster settled
				else if (member.entered && !member.died && same_survivor && inside == false && !RecentBossDefeat(key))
				{
					// Left the arena alive without the game's return teleport (a mod teleporter, for example).
					if (!member.out_of_mission_since)
						member.out_of_mission_since = now;
					else if (now - member.out_of_mission_since >= kOutOfMissionSeconds)
					{
						Log::GetLog()->info("LogoutVaults: survivor {} left the boss arena without the return teleport; pets ready", key);
						member.release = true;
					}
				}
				else if (inside == true)
					member.out_of_mission_since = 0;
				else if (!attempt.arena_generation && initiator && can_observe_rejection && !active && !countdown && awaiting != true &&
					((!attempt.first_countdown && !attempt.awaiting_logged && now >= attempt.requested + 10) ||
					 (!attempt.first_countdown && attempt.awaiting_logged && awaiting == false && now >= attempt.requested + 40) ||
					 (manager && attempt.first_countdown && now >= attempt.first_countdown + 40)))
					member.release = true; // a rejected or aborted activation never entered this arena
				if (member.release)
					RequestBossRelease(key, member.journal);
			}
			std::erase_if(attempt.members, [](const auto& kv)
			{
				return kv.second.release && !g_boss_held_journals.contains(kv.second.journal);
			});
		}
		std::erase_if(g_boss_attempts, [](const BossAttempt& attempt) { return attempt.members.empty(); });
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
		const std::string server = g_server;
		AShooterCharacter* character = nullptr;
		auto* pc = FindOnline(key);
		const std::uint64_t survivor = g_travel_schema_ready && ReadyInventory(pc, &character)
			? character->GetLinkedPlayerDataID() : 0;
		const long long arrived_at = survivor && survivor == p.travel_arrived_survivor ? p.travel_arrived_at : 0;
		const auto cave = g_tek_cave_members.find(key);
		auto* boss = survivor ? FindBossMember(key, survivor) : nullptr;
		// A successful download can be observed on a different server, even if the upload callback was missed.
		const long long ascended_at = survivor && g_cfg.store_on_ascension && g_cfg.travel_prepare_pets &&
			pc->LastTransferWasDownloadingAscendedCharacterField() &&
			(cave == g_tek_cave_members.end() || cave->second.ascension.body.Get() != character) &&
			(!boss || boss->ascension.body.Get() != character) ? p.ready_since : 0;
		const bool expedite = g_cfg.travel_save_on_arrival && arrived_at != 0;
		const int lease = g_cfg.lease_seconds;
		std::vector<long long> returned;
		for (const auto& pending : g_travel_acks)
			if (pending.ack.player_key == key)
				returned.insert(returned.end(), pending.ack.done.begin(), pending.ack.done.end());
		const bool block_items = g_block_foreign_items, block_pets = g_block_foreign_pets;
		// The vault command tries them again, which also tells the player why they stay away.
		const std::vector<long long> skip_vaults = manual ? std::vector<long long>{} :
			std::vector<long long>(g_disallowed_pet_vaults.begin(), g_disallowed_pet_vaults.end());
		const auto lookup = [key, session, server, survivor, arrived_at, ascended_at, expedite, lease, block_items, block_pets, skip_vaults,
			returned = std::move(returned)](Db& db)
		{
			StoreUnstored(db);
			const long long now = Now();
			const std::string k = db.Esc(key), me = db.Esc(session), here = db.Esc(server);
			// Free: no other map is returning it, or returned some of it without having saved since.
			const std::string available = "((v.lease_until IS NULL OR v.lease_until<" + std::to_string(now) + " OR v.lease_owner='" + me +
				"') AND (v.returning_on IS NULL OR v.returning_on='" + me + "'))";
			const std::string survivor_id = std::to_string(survivor);
			const std::string travel_join = " LEFT JOIN lv_travel_stage t ON v.id=t.vault_id ";
			const std::string eligible = "(t.vault_id IS NULL OR (t.survivor_id=" + survivor_id +
				" AND NOT EXISTS (SELECT 1 FROM lv_travel_pet_stage held_pet WHERE held_pet.vault_id=t.vault_id AND held_pet.boss_hold=1)" +
				" AND (t.restore_server='" + here + "' OR (t.restore_server IS NULL AND v.server_name='" +
				here + "' AND t.return_at<=" + std::to_string(now) + ") OR (t.restore_server IS NULL AND t.return_at<0))))";
			const std::string same_source = "t.survivor_id=" + survivor_id + " AND v.server_name='" + here + "'";
			// Download rules: a blocked map never claims (or binds) another map's vault, so it stays open for the next map.
			const std::string downloads = block_items ? " AND v.server_name='" + here + "'" : block_pets ?
				" AND (v.server_name='" + here + "' OR NOT EXISTS (SELECT 1 FROM lv_item pi JOIN lv_travel_pet tp ON tp.item_id=pi.id "
				"WHERE pi.vault_id=v.id AND pi.state='pending'))" : std::string{};
			const std::string not_refused = skip_vaults.empty() ? std::string{} : " AND v.id NOT IN (" + IdList(skip_vaults) + ")";
			const std::string awaiting_source = "EXISTS (SELECT 1 FROM lv_item pending "
				"JOIN lv_travel_item_source source ON source.item_id=pending.id "
				"WHERE pending.vault_id=v.id AND pending.state='pending')";
			bool ok = true;
			if (ascended_at && !block_items && !block_pets)
			{
				const std::string hold = " FROM lv_travel_pet_stage p JOIN lv_travel_stage t ON t.vault_id=p.vault_id "
					"JOIN lv_vault v ON v.id=p.vault_id WHERE v.player_key='" + k + "' AND t.survivor_id=" + survivor_id +
					" AND t.restore_server IS NULL AND p.boss_hold=1 AND p.submitted_at>0 AND p.submitted_at<=" + std::to_string(ascended_at) +
					" AND v.state IN ('open','pending_save') AND " + available;
				const auto holds = db.Query("SELECT v.id, v.journal_id" + hold + " LIMIT 2");
				ok = holds.has_value();
				if (holds && holds->size() == 1)
				{
					const auto id = OptI(holds->front(), 0);
					const auto journal = Opt(holds->front(), 1);
					const auto rows = db.Exec("UPDATE lv_travel_pet_stage p JOIN lv_travel_stage t ON t.vault_id=p.vault_id "
						"JOIN lv_vault v ON v.id=p.vault_id SET p.boss_hold=0, p.submitted_at=0, t.return_at=-v.created_at, "
						"t.restore_server='" + here + "' WHERE v.id=" + std::to_string(id) +
						" AND t.restore_server IS NULL AND p.boss_hold=1 AND p.submitted_at>0 AND p.submitted_at<=" +
						std::to_string(ascended_at));
					ok = rows >= 0;
					if (rows > 0)
						g_queue.Post([key, journal]
						{
							if (auto it = g_tek_cave_members.find(key); it != g_tek_cave_members.end() && it->second.journal == journal)
								g_tek_cave_members.erase(it);
							if (g_boss_held_journals.contains(journal))
								ForgetBossHold(key, journal);
							Log::GetLog()->info("LogoutVaults: released boss pet journal {} after ascended survivor {} spawned", journal, key);
						});
				}
			}
			if (ok && arrived_at && !block_items)
			{
				const std::string submitted = "p.submitted_at>0 AND p.submitted_at<=" + std::to_string(arrived_at) +
					" AND t.return_at>=" + std::to_string(arrived_at) + " AND p.boss_hold=0";
				const std::string incoming = "v.player_key='" + k + "' AND t.survivor_id=" + survivor_id +
					" AND t.restore_server IS NULL AND v.server_name<>'" + here + "' AND v.created_at<=" +
					std::to_string(arrived_at) + " AND v.state IN ('open','pending_save') AND " + available;
				const auto pet_rows = db.Query("SELECT v.journal_id FROM lv_travel_pet_stage p JOIN lv_travel_stage t ON t.vault_id=p.vault_id "
					"JOIN lv_vault v ON v.id=p.vault_id WHERE " + incoming + " AND " + submitted + " LIMIT 2");
				const std::string exact_pet = pet_rows && pet_rows->size() == 1
					? " OR (v.journal_id='" + db.Esc(Opt(pet_rows->front(), 0)) + "' AND " + submitted + ")" : "";
				ok = db.Exec("UPDATE lv_travel_stage t JOIN lv_vault v ON v.id=t.vault_id "
					"LEFT JOIN lv_travel_pet_stage p ON p.vault_id=t.vault_id SET t.restore_server='" + here +
					"' WHERE " + incoming + " AND (p.vault_id IS NULL" + exact_pet + ")") >= 0;
			}
			// A cancellation return binds the stage to its source as part of taking the same lease.
			ok = ok && db.Exec("UPDATE lv_vault v" + travel_join + "SET v.lease_owner='" + me +
				"', v.lease_until=" + std::to_string(now + lease) + ", t.restore_server=COALESCE(t.restore_server,'" + here +
				"') WHERE v.player_key='" + k +
				"' AND (v.state='open' OR (v.state='pending_save' AND v.session='" + me + "')) AND " +
				"(" + eligible + " OR (" + same_source + " AND " + awaiting_source + ")) AND " + available + downloads + not_refused +
				" AND (v.survivor_id IS NULL OR v.survivor_id=" + survivor_id + ")") >= 0;
			std::vector<PendingItem> items;
			std::vector<std::string> waiting_maps;
			std::vector<std::string> blocked_maps;
			bool waiting_travel_save = false;
			bool locked_elsewhere = false;
			if (ok)
			{
				auto rows = db.Query("SELECT i.id, i.vault_id, v.created_at, i.slot, i.class_path, i.quantity, i.data, t.survivor_id, v.server_name, "
					"v.journal_id, pet.metadata FROM lv_item i "
					"JOIN lv_vault v ON v.id=i.vault_id" + travel_join + "LEFT JOIN lv_travel_item_source source ON source.item_id=i.id "
					"LEFT JOIN lv_travel_pet pet ON pet.item_id=i.id LEFT JOIN lv_travel_pet_stage ps ON ps.vault_id=v.id "
					"WHERE v.player_key='" + k + "' AND v.lease_owner='" + me + "' AND v.state IN ('open','pending_save') "
					"AND i.state='pending' AND (pet.item_id IS NULL OR ps.boss_hold=0) AND ((source.item_id IS NULL AND " + eligible +
					") OR (source.item_id IS NOT NULL AND " + same_source + "))" +
					(returned.empty() ? "" : " AND i.id NOT IN (" + IdList(returned) + ")") + " ORDER BY v.created_at, v.id, i.id");
				ok = rows.has_value();
				if (rows)
					for (const auto& r : *rows)
					{
						PendingItem item{ OptI(r, 0), OptI(r, 1), OptI(r, 2), static_cast<int>(OptI(r, 3)), Opt(r, 4),
							static_cast<int>(OptI(r, 5)), Opt(r, 6), Opt(r, 7).empty() ? 0 : survivor, Opt(r, 8), Opt(r, 9) };
						if (r.size() > 10 && r[10])
						{
							item.pet = TravelPetFromJson(nlohmann::json::parse(*r[10], nullptr, false));
							if (!item.pet) continue;
						}
						items.push_back(std::move(item));
					}
				const std::string travel_wait = expedite ? "t.restore_server='" + here + "' AND v.server_name<>'" + here +
					"' AND v.created_at<=" + std::to_string(arrived_at) +
					" AND EXISTS (SELECT 1 FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending')" : "0";
				auto wait = db.Query("SELECT DISTINCT IF(v.map_name='', v.server_name, v.map_name), IF(" +
					travel_wait + ",1,0) FROM lv_vault v" +
					travel_join + "WHERE v.player_key='" + k + "' AND v.state='pending_save' AND v.session<>'" + me +
					"' AND " + eligible);
				if (wait)
					for (const auto& r : *wait)
					{
						waiting_maps.push_back(Opt(r, 0));
						waiting_travel_save |= OptI(r, 1) != 0;
					}
				auto other = db.Query("SELECT COUNT(*) FROM lv_vault WHERE player_key='" + k + "' AND state='open' AND ((lease_owner<>'" + me +
					"' AND lease_until>=" + std::to_string(now) + ") OR returning_on<>'" + me + "')");
				locked_elsewhere = other && !other->empty() && OptI(other->front(), 0) > 0;
				// Vaults this map will not take (download rules) are left for the next map; say where they are from.
				if (block_items || block_pets)
				{
					const std::string pets_only = block_items ? std::string{} : " AND EXISTS (SELECT 1 FROM lv_item pi JOIN lv_travel_pet tp "
						"ON tp.item_id=pi.id WHERE pi.vault_id=v.id AND pi.state='pending')";
					auto blocked = db.Query("SELECT DISTINCT IF(v.map_name='', v.server_name, v.map_name) FROM lv_vault v WHERE v.player_key='" +
						k + "' AND v.state IN ('open','pending_save') AND v.server_name<>'" + here +
						"' AND (v.survivor_id IS NULL OR v.survivor_id=" + survivor_id + ") AND EXISTS (SELECT 1 FROM lv_item i "
						"WHERE i.vault_id=v.id AND i.state='pending')" + pets_only + " LIMIT 5");
					if (blocked)
						for (const auto& r : *blocked)
							blocked_maps.push_back(Opt(r, 0));
				}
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
			g_queue.Post([key, ok, items = std::move(items), waiting_maps, blocked_maps, locked_elsewhere,
				waiting_travel_save, arrived_at, survivor]() mutable
			{
				PlayerState& p = g_players[key];
				p.busy = false; // set again below when there is something to return: an error can't leave it set
				AShooterPlayerController* pc = FindOnline(key);
				p.waiting_travel_save = ok && waiting_travel_save && p.travel_arrived_at == arrived_at &&
					p.travel_arrived_survivor == survivor;
				if (p.travel_arrived_at == arrived_at && p.travel_arrived_survivor == survivor)
					p.next_check = Now() + TravelRecheckSeconds(g_cfg.travel_save_on_arrival,
						p.waiting_travel_save, g_cfg.recheck_seconds);
				else if (!p.travel_arrived_at)
					p.next_check = Now() + g_cfg.recheck_seconds;
				if (!ok)
				{
					if (p.travel_arrived_at)
						TraceTravelInventory(pc, "restore_lookup_failed");
					if (pc && (!p.told_unavailable || p.manual))
					{
						p.told_unavailable = true;
						Tell(pc, g_cfg.messages.unavailable);
					}
					return;
				}
				p.told_unavailable = false;
				if (const auto arrival = g_arrivals.find(key); arrived_at && arrival != g_arrivals.end() && arrival->second.at == arrived_at)
					g_arrivals.erase(arrival); // the travel vaults are now bound to this map in the database
				if (!waiting_maps.empty() && pc && (!p.told_waiting || p.manual))
				{
					p.told_waiting = true;
					Tell(pc, Format(g_cfg.messages.waiting_for_save, { { "map", waiting_maps.front() } }));
				}
				if (!blocked_maps.empty() && pc && (!p.told_blocked || p.manual))
				{
					p.told_blocked = true;
					std::string maps;
					for (const auto& m : blocked_maps)
						maps += (maps.empty() ? "" : ", ") + m;
					Tell(pc, Format(g_cfg.messages.blocked_here, { { "map", maps } }));
				}
				if (items.empty())
				{
					if (p.manual && pc && waiting_maps.empty() && blocked_maps.empty())
						Tell(pc, locked_elsewhere ? g_cfg.messages.busy : g_cfg.messages.nothing_waiting);
					return;
				}
				if (!p.manual)
					std::erase_if(items, [&](const PendingItem& i) { return !i.pet && p.notified.contains(i.item_id); });
				if (items.empty())
				{
					PostAck(Ack{ NewId(key), key }); // only failures already reported: give up the hold again
					return;
				}
				p.busy = true;
				SortForRestore(items);
				if (p.travel_arrived_at)
					TraceTravelInventory(pc, "restore_before");
				p.queue = std::move(items);
				p.done.clear();
				p.travel_done.clear();
				p.travel_source_only.clear();
				p.pets_not_here.clear();
				p.pets_disallowed = 0;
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

	unsigned long long ItemIdKey(const FItemNetID& id) { return (static_cast<unsigned long long>(id.ItemID1) << 32) | id.ItemID2; }

	// Item IDs the character already carries or wears. A vault item with one of these IDs is already
	// back (an older save loaded, or something else returned it): adding it again would duplicate it.
	std::unordered_set<unsigned long long> HeldItemIds(UPrimalInventoryComponent* inv)
	{
		std::unordered_set<unsigned long long> ids;
		for (auto* list : { &inv->InventoryItemsField(), &inv->EquippedItemsField() })
			for (UPrimalItem* it : *list)
				if (it)
					if (const unsigned long long k = ItemIdKey(it->ItemIDField()); k != 0)
						ids.insert(k);
		return ids;
	}

	// The item with this ID the character carries or wears, or nullptr.
	UPrimalItem* FindHeldItem(UPrimalInventoryComponent* inv, unsigned long long key)
	{
		if (key == 0)
			return nullptr;
		for (auto* list : { &inv->InventoryItemsField(), &inv->EquippedItemsField() })
			for (UPrimalItem* it : *list)
				if (it && ItemIdKey(it->ItemIDField()) == key)
					return it;
		return nullptr;
	}

	struct SettlingPet
	{
		std::string key;
		FWeakObjectPtr creature;
		TravelPet pet;
		FItemNetID pod_id;
		long long until = 0;
	};
	std::vector<SettlingPet> g_settling_pets;
	constexpr long long kSettlePetSeconds = 120;

	// Puts a pet that is on this map back on the shoulder or into companion mode and removes its empty staging pod.
	// Returns what is still missing, empty when done.
	std::string SettleTravelPet(APrimalDinoCharacter* creature, AShooterCharacter* character, UPrimalInventoryComponent* inv,
		const TravelPet& pet, const FItemNetID& pod_id)
	{
		// Stock TryDeploy clears the contents of the same pod. This pod was created for staging.
		if (PetTravel::IsEmptyVanillaPod(PetTravel::FindItem(inv, pod_id)) &&
			!inv->RemoveItem(&pod_id, false, false, true, false))
			return "ARK did not remove its temporary cryopod";
		if (!creature->MyInventoryComponentField())
			return "ARK has not initialized its inventory";
		if (!PetTravel::RestoreAttachment(creature, character, pet))
			return "ARK has not accepted its original attachment";
		if (pet.attachment == PetAttachment::Companion)
		{
			const auto candidates = PetTravel::FindCandidates(character, inv);
			if (std::ranges::none_of(candidates, [&](const PetTravel::Candidate& candidate)
				{ return candidate.pet.id1 == pet.id1 && candidate.pet.id2 == pet.id2 && candidate.whistle.has_value(); }))
				return "ARK has not confirmed its regenerated whistle";
		}
		return {};
	}

	bool RestoreTravelPet(const PendingItem& item, AShooterCharacter* character, UPrimalInventoryComponent* inv,
		UWorld* world, std::string& error, bool& missing_class, bool& not_here)
	{
		const auto& pet = *item.pet;
		std::unique_ptr<FItemNetInfo, decltype(&Codec::Free)> info(Codec::Decode(item.data, error, &missing_class), &Codec::Free);
		if (!info) return false;
		auto pod_id = info->ItemIDField();
		if (!PetTravel::ItemKey(pod_id))
		{
			error = "the prepared pet pod has no item ID";
			return false;
		}
		auto* creature = APrimalDinoCharacter::FindDinoWithID(world, pet.id1, pet.id2);
		if (!creature)
		{
			if ((pet.attachment == PetAttachment::PrimaryShoulder && character->MountedDinoField().Get()) ||
				(pet.attachment == PetAttachment::SecondaryShoulder && character->SecondaryMountedDinoField().Get()))
			{
				error = "the pet's original shoulder slot is occupied";
				not_here = true;
				return false;
			}
			auto* pod = PetTravel::FindItem(inv, pod_id);
			if (!pod && HasRoomForPod(inv))
				pod = inv->AddItem(info.get(), false, false, true, nullptr, false, false, false, character, false, false, true, false, false, false);
			info.reset();
			auto* pod_data = PetTravel::FindFilledPodData(pod, pet, "");
			if (!pod_data)
			{
				if (pod)
				{
					const auto bad_id = pod->ItemIDField();
					inv->RemoveItem(&bad_id, false, false, true, false);
				}
				error = "could not verify the original filled pet pod";
				return false;
			}
			pod_id = pod->ItemIDField();
			PetTravel::UseTamedDeployment(*pod_data);
			const bool deployed = PetTravel::Deploy(pod, character, error);
			creature = APrimalDinoCharacter::FindDinoWithID(world, pet.id1, pet.id2);
			if (!creature)
			{
				if (PetTravel::FindItem(inv, pod_id) && !inv->RemoveItem(&pod_id, false, false, true, false))
					error = "could not withdraw the original pod after ARK refused deployment";
				else
					not_here = !deployed; // refused and the pod is back in the vault: no copy of the pet is left here
				if (error.empty()) error = "ARK has not confirmed deployment of this pet";
				return false;
			}
		}
		if (!PetTravel::OwnedBy(creature, character))
		{
			error = "a creature with this pet's ID is on this map but does not belong to the player";
			return false;
		}
		// From here on the pet counts as returned, also when it can't go back to its place yet: a second try from the
		// vault would make a copy once the player has put this one into a cryopod.
		if (const std::string waiting = SettleTravelPet(creature, character, inv, pet, pod_id); !waiting.empty())
		{
			Log::GetLog()->info("LogoutVaults: travel pet {}:{} is on this map, not in its original place yet: {}", pet.id1, pet.id2, waiting);
			FWeakObjectPtr weak;
			weak = creature;
			g_settling_pets.push_back({ KeyOf(character->ControllerField()), weak, pet, pod_id, Now() + kSettlePetSeconds });
		}
		return true;
	}

	// Pets that came back but aren't on the shoulder or in companion mode yet: tried again for two minutes.
	void SettlePets(const std::string& key, AShooterPlayerController* pc, long long now)
	{
		AShooterCharacter* character = nullptr;
		auto* inv = ReadyInventory(pc, &character);
		if (!inv)
			return;
		std::erase_if(g_settling_pets, [&](SettlingPet& s)
		{
			if (s.key != key)
				return false;
			auto* creature = static_cast<APrimalDinoCharacter*>(s.creature.Get());
			if (!creature)
				return true; // put into a cryopod, dead or gone
			const std::string waiting = SettleTravelPet(creature, character, inv, s.pet, s.pod_id);
			if (!waiting.empty() && now < s.until)
				return false;
			if (waiting.empty())
				Log::GetLog()->info("LogoutVaults: travel pet {}:{} is back in its original place", s.pet.id1, s.pet.id2);
			else
			{
				Log::GetLog()->warn("LogoutVaults: travel pet {}:{} stays where it is: {}", s.pet.id1, s.pet.id2, waiting);
				Tell(pc, "Your pet is back on this map, but could not return to its original place. Pick it up yourself.");
			}
			return true;
		});
	}

	// Gives back items every frame while a queue is waiting: up to MaxItemsPerTick, and only while the frame's
	// RestoreBudgetMs lasts (always at least one). Filled cryopods cost ~15-25 ms each to add (2026-11-30, B:
	// 5 per one-second tick took up to 120 ms), so large returns become many small steps instead of bursts.
	void StepRestore(const std::string& key, PlayerState& p)
	{
		// Without any way to notice a world save, logout items are recorded at once, as before.
		const bool sees_saves = g_save_hook_installed || !g_save_file.empty();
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
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		const auto started = std::chrono::steady_clock::now();
		std::unordered_set<unsigned long long> held = HeldItemIds(inv); // grows as items are added this tick
		int n = 0;
		bool pet_tick = false;
		double previous_elapsed = 0.0;
		while (!p.queue.empty() && n < g_cfg.max_items_per_tick)
		{
			// Stop when the next item would likely overrun the budget, judged by what the last one cost
			// (filled pods ~10-13 ms each on B, 2026-11-30: three per step reached 27 ms with an 8 ms budget).
			const double elapsed = MsSince(started);
			const double last_item_ms = elapsed - previous_elapsed;
			previous_elapsed = elapsed;
			if (n > 0 && elapsed + last_item_ms > g_cfg.restore_budget_ms)
				break;
			// Deploying a pet costs 30-90 ms of game thread on its own (2026-11-30), so each pet gets a tick
			// of its own: not after other items in this tick, and nothing after it.
			if (n > 0 && p.queue.front().pet && !g_boss_held_journals.contains(p.queue.front().travel_journal))
				break;
			PendingItem item = std::move(p.queue.front());
			p.queue.erase(p.queue.begin());
			++n;
			if (item.travel_survivor_id && character->GetLinkedPlayerDataID() != item.travel_survivor_id)
				continue;
			std::string error;
			bool missing_class = false;
			if (item.pet)
			{
				if (g_boss_held_journals.contains(item.travel_journal))
					continue;
				pet_tick = true;
				bool restored = false, not_here = false;
				try { restored = RestoreTravelPet(item, character, inv, world, error, missing_class, not_here); }
				catch (const std::exception& e) { error = e.what(); }
				if (restored)
				{
					p.done.push_back(item.item_id);
					p.travel_done.push_back(item.item_id);
					KeepCompanionRecovery(key, item.pet->id1, item.pet->id2, item.pet->recovering_since);
					Log::GetLog()->info("LogoutVaults: returned travel pet {}:{} from journal {}",
						item.pet->id1, item.pet->id2, item.travel_journal);
				}
				else
				{
					if (missing_class && Lower(item.travel_source) != Lower(g_server))
					{
						p.travel_source_only.push_back(item.item_id);
						error = "pet pod class unavailable on this map, reclaim this pet on " + item.travel_source;
					}
					else if (not_here)
					{
						p.pets_not_here.push_back(item.item_id);
						if (IsClassDisallowed(error))
						{
							g_disallowed_pet_vaults.insert(item.vault_id);
							++p.pets_disallowed;
						}
					}
					p.failed[item.item_id] = error;
				}
				break;
			}
			UPrimalItem* added = nullptr;
			if (!item.data.empty())
			{
				if (std::unique_ptr<FItemNetInfo, decltype(&Codec::Free)> info(
					Codec::Decode(item.data, error, &missing_class), &Codec::Free); info)
				{
					// A dead hotbar copy left behind by an earlier logout (before slots were emptied at store).
					if (const int ghosts = ClearGhostSlots(inv, info->ItemIDField()); ghosts > 0)
						Log::GetLog()->info("LogoutVaults: {}: emptied {} hotbar slot(s) holding a dead copy of {}", key, ghosts, ShortClassName(item.class_path));
					const unsigned long long item_key = ItemIdKey(info->ItemIDField()); // read now: AddItem may change info
					if (item_key != 0 && held.contains(item_key))
					{
						p.done.push_back(item.item_id);
						if (sees_saves || item.travel_survivor_id) p.travel_done.push_back(item.item_id);
						++p.already;
						continue;
					}
					if (!item.travel_survivor_id && !g_cfg.vault_skins && !MatchesList(item.class_path, g_cfg.accessory_gear) && IsSkinClass(info->ItemArchetypeField().uClass))
					{
						// Stored before skins were left on the character: the game already gave it back.
						p.done.push_back(item.item_id);
						++p.skipped;
						continue;
					}
					const bool equip = item.slot == kSlotEquipped;
					// Hotbar items go back into the inventory WITHOUT a slot: AddItem's AddToSlot flag left them as
					// client-only ghosts on live (2026-11-10: drawn on the hotbar but not usable, not on the body after
					// death). Players re-drag them to the hotbar; re-slotting through the game's own path is the proper fix.
					const bool hotbar = false;
					added = inv->AddItem(info.get(), equip, hotbar, item.travel_survivor_id != 0, nullptr, true, false, false, character, false, false, true, false, false, false);
					if (!added && equip)
					{
						// Refused as a worn item, e.g. CraftControl blocks it on this map: it goes into the inventory instead.
						// The refused attempt may have left it there already, so look before adding it again. Decoded anew:
						// AddItem may have changed the first copy.
						added = FindHeldItem(inv, item_key);
						if (!added)
							if (std::unique_ptr<FItemNetInfo, decltype(&Codec::Free)> unworn(
								Codec::Decode(item.data, error, &missing_class), &Codec::Free); unworn)
								added = inv->AddItem(unworn.get(), false, false, item.travel_survivor_id != 0, nullptr, true, false, false, character, false, false, true, false, false, false);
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
				{
					missing_class = true;
					error = "item class not loaded (mod missing?)";
				}
				else if (!g_cfg.vault_skins && !MatchesList(item.class_path, g_cfg.accessory_gear) && IsSkinClass(archetype.uClass))
				{
					p.done.push_back(item.item_id);
					++p.skipped;
					continue;
				}
				else
				{
					added = UPrimalItem::AddNewItem(archetype, inv, false, false, 0.0f, false, (std::max)(1, item.quantity), false, 0.0f, false,
						TSubclassOf<UPrimalItem>(), 0.0f, false, false, false, true, false, false, world);
					if (!added) error = "inventory full or item refused";
				}
			}
			if (added)
			{
				p.done.push_back(item.item_id);
				if (sees_saves || item.travel_survivor_id) p.travel_done.push_back(item.item_id);
				// Two pending copies of one item (same ID) in one tick: only the first is added.
				if (const unsigned long long k = ItemIdKey(added->ItemIDField()); k != 0)
					held.insert(k);
			}
			else
			{
				if (missing_class && item.travel_survivor_id && Lower(item.travel_source) != Lower(g_server))
				{
					p.travel_source_only.push_back(item.item_id);
					error = "item class unavailable on this map, reclaim this item on " + item.travel_source;
				}
				p.failed[item.item_id] = error;
			}
		}
		const double ms = MsSince(started);
		p.restore_ms += ms;
		p.max_tick_ms = (std::max)(p.max_tick_ms, ms);
		// One item can't be split further, and a pet step is the game's own spawn cost (60-110 ms measured): no
		// warning for either; the summary line reports the slowest step.
		if (ms > g_cfg.slow_ms && !pet_tick && n > 1)
			Log::GetLog()->warn("LogoutVaults: returning {} item(s) to {} took {:.1f} ms in one step (limit {:.1f} ms); lower RestoreBudgetMs",
				n, key, ms, g_cfg.slow_ms);
		if (p.queue.empty())
			FinishRestore(key, p);
	}

	void PostAck(const Ack& a)
	{
		// A lookup or return that is still running keeps its hold on the player's vaults; its own result ends it.
		const auto player = g_players.find(a.player_key);
		const bool release = player == g_players.end() || !player->second.busy;
		std::vector<long long> unsaved;
		for (const auto& pending : g_travel_acks)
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
				std::erase_if(g_travel_acks, [&](const TravelAck& u) { return u.ack.id == a.id; });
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
		a.travel_source_only = std::move(p.travel_source_only);
		a.pets_not_here = std::move(p.pets_not_here);
		const size_t disallowed = static_cast<size_t>(std::exchange(p.pets_disallowed, 0));
		const size_t skipped = static_cast<size_t>(p.skipped), already = static_cast<size_t>(p.already);
		const size_t returned = a.done.size() - (std::min)(skipped + already, a.done.size());
		p.done.clear();
		p.failed.clear();
		p.travel_source_only.clear();
		p.pets_not_here.clear();
		p.skipped = 0;
		p.already = 0;
		const double restore_ms = p.restore_ms, max_tick_ms = p.max_tick_ms;
		p.restore_ms = 0;
		p.max_tick_ms = 0;
		p.busy = false;
		p.next_check = Now() + TravelRecheckSeconds(g_cfg.travel_save_on_arrival, p.waiting_travel_save, g_cfg.recheck_seconds);

		// Record it before anything else. Only items a world save contains count as returned: if the map stops
		// before that, the character comes back without them and the vault still has them.
		const bool any = !a.done.empty() || !a.failed.empty();
		if (!p.travel_done.empty())
		{
			std::erase_if(a.done, [&](long long id) { return std::ranges::find(p.travel_done, id) != p.travel_done.end(); });
			Ack travel{ NewId(key), key, std::move(p.travel_done), {} };
			p.travel_done.clear();
			std::string error;
			if (!WriteFileDurable(AckPath(travel.id, L".tackj"), AckToJson(travel).dump(), error))
				Log::GetLog()->error("LogoutVaults: {}", error);
			g_travel_acks.push_back({ std::move(travel), Now(), false });
		}
		PostAck(a); // also when nothing was returned: it frees the vaults for other maps

		if (AShooterPlayerController* pc = FindOnline(key))
		{
			if (p.travel_arrived_at && any && VerboseTravelLogging())
			{
				TraceTravelInventory(pc, "restore_after");
				p.travel_trace_next_tick = "restore_next_tick";
			}
			if (returned > 0)
				Tell(pc, Format(g_cfg.messages.restored, { { "items", std::to_string(returned) } }));
			size_t new_failures = 0;
			for (const auto& [id, reason] : a.failed)
				if (p.notified.insert(id).second)
					++new_failures;
			if (disallowed > 0 && (p.manual || new_failures > 0))
				Tell(pc, "This map does not allow " + std::to_string(disallowed) + " of your pets. They are safe and come out on the next map that allows them.",
					FLinearColor(1.0f, 0.35f, 0.35f, 1.0f));
			if (a.failed.size() > disallowed && (p.manual || new_failures > 0))
			{
				const auto& reason = a.travel_source_only.empty() ? a.failed.begin()->second : a.failed.at(a.travel_source_only.front());
				Tell(pc, Format(g_cfg.messages.partial, { { "failed", std::to_string(a.failed.size()) }, { "reason", reason },
					{ "command", g_cfg.vault_command } }), FLinearColor(1.0f, 0.35f, 0.35f, 1.0f));
			}
		}
		if (any)
			Log::GetLog()->info("LogoutVaults: {}: {} item(s) returned, {} skin(s) skipped, {} already on the character, {} still pending{} in {:.1f} ms (max {:.1f} ms per tick)",
				key, returned, skipped, already, a.failed.size(), a.failed.empty() ? "" : " (" + a.failed.begin()->second + ")", restore_ms, max_tick_ms);
		if (!a.pets_not_here.empty())
			Log::GetLog()->info("LogoutVaults: {}: {} pet(s) could not come out on this map ({}); they are free for any map again",
				key, a.pets_not_here.size(), a.failed.at(a.pets_not_here.front()));
		if (already > 0)
			Log::GetLog()->warn("LogoutVaults: {}: {} vault item(s) were already on the character (the loaded save still had them); counted as returned, not added again", key, already);
	}

	void CmdVault(AShooterPlayerController* pc, FString*, int, int)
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

	// A world save happened. saved_at = 0: exact (SaveWorld hook, everything so far is in the save);
	// otherwise the save file's write time: only what is older than it by the margin counts.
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
					continue;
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

	struct TravelSaveSnapshot
	{
		std::unordered_set<std::string> journals;
		std::unordered_set<std::string> receipts;
	};

	struct PendingTravelSave
	{
		TravelSaveSnapshot snapshot;
		FWeakObjectPtr game_mode;
		int started_before = 0;
		int started = 0;
		int completed_before = 0;
		std::uint64_t write_before = 0;
		TravelSaveTime requested_at;
		TravelSaveTime confirm_until;
	};
	std::optional<PendingTravelSave> g_pending_travel_save;
	bool g_requesting_travel_save = false; // TickTravelSave is inside its own SaveWorld call

	// These returned items are safe: in a world save, or gone to another map with the character.
	void RecordReturned(TravelAck& pending)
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

	void AfterWorldSave(long long saved_at = 0, bool travel_saved = true, const TravelSaveSnapshot* snapshot = nullptr)
	{
		std::vector<std::string> ids;
		std::vector<UnsavedJournal> keep;
		for (auto& u : g_unsaved)
		{
			const bool included = u.travel ? travel_saved && (!snapshot || snapshot->journals.contains(u.id)) : !snapshot;
			if (included &&
				(saved_at == 0 || u.created_at + kSaveMarginSeconds < saved_at) &&
				RenameExt(JournalPath(u.id, L".lvj"), L".lvs"))
				ids.push_back(u.id);
			else keep.push_back(u);
		}
		g_unsaved.swap(keep);
		PostSavedJournals(std::move(ids));
		if (!snapshot)
		{
			std::error_code ec;
			for (const auto& entry : fs::directory_iterator(JournalDir() / "acks", ec))
				if (entry.path().extension() == L".ackj" && FileUnixTime(entry.path()) >= g_started_at && // older: recovery decides
					(saved_at == 0 || FileUnixTime(entry.path()) + kSaveMarginSeconds < saved_at))
					RenameExt(entry.path(), L".acks");
		}
		if (!travel_saved)
			return;
		for (auto& pending : g_travel_acks)
			if (!pending.submitted && (!snapshot || snapshot->receipts.contains(pending.ack.id)) &&
				(!saved_at || pending.returned_at + kSaveMarginSeconds < saved_at))
				RecordReturned(pending);
	}

	void ObserveSaveFile()
	{
		const auto stamp = FileWriteStamp(g_save_file);
		const auto saved_at = UnixSecondsFromFileStamp(stamp);
		if (saved_at <= g_save_seen)
			return;
		g_save_seen = saved_at;
		if (!g_unsaved.empty() || !g_travel_acks.empty())
			AfterWorldSave(saved_at, !g_pending_travel_save && stamp != g_travel_save_hook_stamp);
	}

	void ResetTravelSaveTracking()
	{
		++g_travel_save_generation;
		g_travel_claim_check_pending = false;
		g_claimed_travel_journals.clear();
		g_first_travel_claim.reset();
		if (g_pending_travel_save)
		{
			const auto stamp = FileWriteStamp(g_save_file);
			if (stamp > g_pending_travel_save->write_before)
				g_travel_save_hook_stamp = stamp;
			g_pending_travel_save.reset();
		}
		for (auto& journal : g_unsaved)
			journal.upload_until = {};
	}

	bool WorldSaveInProgress(AShooterGameMode* gm)
	{
		return gm->bBusySavingWorldField().load() || gm->bIsCurrentlySavingWorldField();
	}

	void StoreLogoutShoulderPets(AShooterGameMode* gm, AShooterPlayerController* pc, bool shutdown,
		std::unordered_set<std::uint64_t>& logout_pods)
	{
		if (!gm || !pc || !g_travel_schema_ready || WorldSaveInProgress(gm))
			return;
		const std::string key = KeyOf(pc);
		AShooterCharacter* character = nullptr;
		auto* inv = ReadyInventory(pc, &character);
		const std::string cryopod = "PrimalItem_WeaponEmptyCryopod";
		if (!inv || !IsEosId(key) || !character->GetLinkedPlayerDataID() || !HasPermission(key) ||
			MatchesList(cryopod, g_cfg.blocked) || MatchesList(cryopod, g_cfg.initial) || g_travel_stages.contains(key))
			return;
		if (std::ranges::any_of(g_boss_held_journals, [&](const auto& hold) { return hold.second == key; }) ||
			!g_preparing_pets.insert(key).second)
			return;
		auto done = [&](const std::string*) { g_preparing_pets.erase(key); };
		const std::unique_ptr<const std::string, decltype(done)> preparing(&key, done);
		const auto pets = PrepareTravelPets(pc, character, inv, &logout_pods);
		size_t stored = 0;
		if (!pets.empty())
			if (auto pending = Store(pc, shutdown, StorePurpose::LogoutShoulderPets, false, &pets))
			{
				const auto journal_id = pending->journal.id;
				stored = FinishStore(*pending);
				if (stored)
					Log::GetLog()->info("LogoutVaults: stored {} shoulder pet(s) at logout in journal {}", stored, journal_id);
			}
		if (stored < logout_pods.size())
			Log::GetLog()->warn("LogoutVaults: {} logout capture pod(s) left on the character because pet storage was incomplete",
				logout_pods.size() - stored);
	}

	void RejectTravelSave(const PendingTravelSave& save, std::uint64_t stamp, const char* reason)
	{
		if (stamp > save.write_before)
			g_travel_save_hook_stamp = stamp;
		// Let the next normal save handle this batch instead of forcing the same save repeatedly.
		for (auto& journal : g_unsaved)
			if (save.snapshot.journals.contains(journal.id))
				journal.upload_until = {};
		Log::GetLog()->warn("LogoutVaults: {} (save {}), travel journals and receipts still pending", reason, save.started);
	}

	void CheckPendingTravelSave(AShooterGameMode* gm)
	{
		if (!g_pending_travel_save)
			return;
		auto& save = *g_pending_travel_save;
		const auto stamp = FileWriteStamp(g_save_file);
		try
		{
			if (!gm || save.game_mode.Get() != gm || gm->WorldSaveStartedCountField() != save.started)
			{
				RejectTravelSave(save, stamp, "primary travel save was superseded");
				g_pending_travel_save.reset();
				return;
			}
			if (WorldSaveInProgress(gm))
				return;
			const auto completed = gm->WorldSaveCompletedCountField();
			if (ConfirmedTravelSave(save.started, gm->WorldSaveStartedCountField(), save.completed_before, completed,
				save.write_before, stamp))
			{
				auto verified = std::move(*g_pending_travel_save);
				g_pending_travel_save.reset();
				g_travel_save_hook_stamp = stamp;
				AfterWorldSave(0, true, &verified.snapshot);
				Log::GetLog()->info("LogoutVaults: verified primary travel save {} after {:.1f} ms ({} journals, {} receipts)",
					verified.started, MsSince(verified.requested_at), verified.snapshot.journals.size(), verified.snapshot.receipts.size());
				return;
			}
			if (std::chrono::steady_clock::now() >= save.confirm_until)
			{
				Log::GetLog()->warn("LogoutVaults: travel save completion count {} to {}, primary file changed: {}",
					save.completed_before, completed, stamp > save.write_before);
				RejectTravelSave(save, stamp, "primary travel save did not confirm");
				g_pending_travel_save.reset();
			}
		}
		catch (const std::exception& e)
		{
			if (g_pending_travel_save)
			{
				RejectTravelSave(*g_pending_travel_save, stamp, "primary travel save could not be checked");
				g_pending_travel_save.reset();
			}
			Log::GetLog()->warn("LogoutVaults: travel save check failed: {}", e.what());
		}
	}

	void TickTravelSave()
	{
		if (!g_cfg.travel_save_on_arrival || !g_travel_upload_installed || !g_travel_schema_ready ||
			!g_save_hook_installed || !g_worker || g_pending_travel_save || g_save_file.empty() || ShuttingDown())
			return;
		const auto now = std::chrono::steady_clock::now();
		// The file watcher normally runs every five ticks. Check again before committing an extra save.
		if (TravelSaveBatchReady(now, g_first_travel_claim, g_last_travel_save_attempt))
			ObserveSaveFile();
		std::vector<std::string> candidates;
		size_t claimed = 0;
		for (const auto& journal : g_unsaved)
		{
			if (!journal.travel || journal.upload_until <= now)
				continue;
			candidates.push_back(journal.id);
			if (g_claimed_travel_journals.contains(journal.id))
				++claimed;
		}
		if (!claimed)
			g_first_travel_claim.reset();
		if (candidates.empty())
		{
			g_claimed_travel_journals.clear();
			return;
		}
		if (TravelSaveBatchReady(now, g_first_travel_claim, g_last_travel_save_attempt))
		{
			try
			{
				auto* gm = AsaApi::GetApiUtils().GetShooterGameMode();
				if (gm && !WorldSaveInProgress(gm) && FileWriteStamp(g_save_file))
				{
					g_last_travel_save_attempt = now;
					const auto started = std::chrono::steady_clock::now();
					// Not forced synchronous: that holds the map until the file is written (2 to 3.4 s on a big map).
					// CheckPendingTravelSave waits for the finished save before anything is released.
					g_requesting_travel_save = true;
					auto done = [](bool* flag) { *flag = false; };
					const std::unique_ptr<bool, decltype(done)> requesting(&g_requesting_travel_save, done);
					gm->SaveWorld(false, false, false);
					Log::GetLog()->info("LogoutVaults: travel save for {} claimed journal(s) held the map for {:.1f} ms", claimed, MsSince(started));
				}
			}
			catch (const std::exception& e)
			{
				g_last_travel_save_attempt = now;
				Log::GetLog()->warn("LogoutVaults: travel save failed: {}", e.what());
			}
			// The save hook may have removed candidates. Check the current list next tick.
			return;
		}
		if (g_travel_claim_check_pending)
			return;
		g_travel_claim_check_pending = true;
		g_worker->Post([candidates = std::move(candidates), session = g_session, server = g_server,
			generation = g_travel_save_generation](Db& db)
		{
			std::string ids;
			for (const auto& id : candidates)
			{
				if (!ids.empty()) ids += ",";
				ids += "'" + db.Esc(id) + "'";
			}
			const auto rows = db.Query("SELECT v.journal_id FROM lv_vault v JOIN lv_travel_stage t ON t.vault_id=v.id "
				"WHERE v.session='" + db.Esc(session) + "' AND v.server_name='" + db.Esc(server) +
				"' AND v.state='pending_save' AND v.journal_id IN (" + ids + ") AND t.restore_server<>v.server_name "
				"AND EXISTS (SELECT 1 FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending')");
			std::unordered_set<std::string> claims;
			if (rows)
				for (const auto& row : *rows)
					claims.insert(Opt(row, 0));
			g_queue.Post([claims = std::move(claims), generation]() mutable
			{
				if (generation != g_travel_save_generation)
					return;
				g_travel_claim_check_pending = false;
				g_claimed_travel_journals = std::move(claims);
				if (g_claimed_travel_journals.empty())
					g_first_travel_claim.reset();
				else if (!g_first_travel_claim)
					g_first_travel_claim = std::chrono::steady_clock::now();
			});
		});
	}

	// Saved journals whose database update failed are retried on later saves.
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
			(g_codec ? "available (" + Codec::EngineVersions() + ")" : "NOT available - " + g_codec_why + "; nothing is stored at logout") + ". Vaults:";
		if (rows->empty()) out += " none";
		for (const auto& r : *rows) out += " " + Opt(r, 0) + "=" + Opt(r, 1);
		out += ". Unrecorded restore results: " + std::to_string(g_unacked.size()) + ", unsaved journals: " + std::to_string(g_unsaved.size()) +
			", returns waiting for a world save: " + std::to_string(std::ranges::count(g_travel_acks, false, &TravelAck::submitted));
		out += std::string(". Verbose travel logging: ") + (g_cfg.verbose_travel_logging ? "enabled" : "disabled");
		out += ". Travel staging: ";
		if (g_cfg.travel_structure_blueprint.empty())
			out += "disabled";
		else if (!g_travel_hooks || !g_travel_schema_ready || !g_codec)
			out += "unavailable (check ArkApi.log)";
		else
			out += g_cfg.travel_structure_blueprint;
		out += ". Travel save on arrival: ";
		if (!g_cfg.travel_save_on_arrival)
			out += "disabled";
		else if (!g_save_hook_installed || !g_travel_upload_installed || !g_travel_hooks || g_save_file.empty())
			out += "unavailable (check ArkApi.log and SaveFile)";
		else
			out += "enabled";
		out += ". Travel pet preparation: ";
		if (!g_cfg.travel_prepare_pets)
			out += "disabled";
		else if (!g_boss_hooks || !g_travel_upload_installed || !g_boss_recipe || !g_boss_arena_manager || !g_boss_teleporter)
			out += "unavailable (check ArkApi.log)";
		else
			out += g_cfg.travel_pet_trace_only ? "trace only" : "enabled";
		out += ". Shoulder pets on logout: ";
		if (!g_cfg.store_on_logout || !g_cfg.store_shoulder_pets_on_logout)
			out += "disabled";
		else
			out += g_travel_schema_ready && g_codec ? "enabled" : "unavailable (check ArkApi.log)";
		out += ". Pets held for boss recovery: " + std::to_string(g_boss_held_journals.size());
		out += std::string(". Vaults from other maps: ") + (g_block_foreign_items ? "not returned (item downloads blocked)" :
			g_block_foreign_pets ? "returned except those holding pets (creature downloads blocked)" : "returned");
		if (Lower(g_map) == "genesis")
			out += std::string(". Master Controller tracking: ") + (g_gen1_final_stage_class ? "enabled" : "unavailable");
		out += std::string(". Mission pet hold (Master Controller, Moeder, Lost Colony): ") +
			(!g_cfg.travel_prepare_pets || !g_cfg.store_on_ascension ? "disabled" : g_mission_hooks ? "enabled" : "unavailable (check ArkApi.log)");
		if (g_cfg.travel_prepare_pets && Lower(g_map).find("extinction") != std::string::npos)
			out += std::string(". King Titan tracking: ") + (g_ex_boss_recipe ? "enabled" : "unavailable (check ArkApi.log)");
		if (g_tek_cave_class)
			out += ". Tek Cave pet tracking: " +
				std::string(!g_cfg.travel_prepare_pets || !g_cfg.store_on_ascension ? "disabled" :
					!g_boss_hooks || !g_overseer_teleporter_class ? "unavailable" :
					g_cfg.travel_pet_trace_only ? "trace only" : !g_tek_cave_upload_hooks ? "unavailable" : "enabled") +
				", " + std::to_string(g_tek_cave_members.size()) + " tracked";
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
		if (auto row = db.Query("SELECT v.player_key, v.survivor_id, IF(t.vault_id IS NULL,'',COALESCE(t.restore_server,v.server_name)) FROM lv_vault v "
			"LEFT JOIN lv_travel_stage t ON t.vault_id=v.id WHERE v.id=" + std::to_string(id)); row && !row->empty())
		{
			const std::string key = Opt(row->front(), 0), survivor = Opt(row->front(), 1), only_on = Opt(row->front(), 2);
			if (auto it = g_players.find(key); it != g_players.end())
				it->second.next_check = 0;
			if (!only_on.empty() && Lower(only_on) != Lower(g_server))
				where = "only on " + only_on + " (it belongs to a transfer), when the player is there";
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
		if (n == 0 && !release) return "Vault #" + a[1] + " is not held or open";
		if (release)
		{
			const bool boss_release = n == 0;
			if (boss_release)
			{
				const auto released = db.Exec("UPDATE lv_travel_pet_stage p JOIN lv_travel_stage t ON t.vault_id=p.vault_id "
					"JOIN lv_vault v ON v.id=p.vault_id SET p.boss_hold=0, p.submitted_at=0, t.return_at=UNIX_TIMESTAMP() "
					"WHERE v.id=" + std::to_string(id) + " AND v.server_name='" + db.Esc(g_server) +
					"' AND v.state='open' AND (t.restore_server IS NULL OR t.restore_server=v.server_name) AND p.boss_hold=1");
				if (released < 0) return "Database error: " + db.LastError();
				if (released == 0) return "Vault #" + a[1] + " is not held or is awaiting a confirmed save on its source map";
			}
			if (const auto rows = db.Query("SELECT player_key, journal_id FROM lv_vault WHERE id=" + std::to_string(id)); rows && !rows->empty())
			{
				const auto key = Opt(rows->front(), 0);
				if (boss_release)
				{
					const auto journal = Opt(rows->front(), 1);
					if (auto it = g_tek_cave_members.find(key); it != g_tek_cave_members.end() && it->second.journal == journal)
						g_tek_cave_members.erase(it);
					if (g_boss_held_journals.contains(journal))
						ForgetBossHold(key, journal);
					Log::GetLog()->info("LogoutVaults: admin released stranded boss pet journal {} for {}", journal, key);
				}
				if (auto it = g_players.find(key); it != g_players.end())
					it->second.next_check = 0; // online here: returned within a few seconds
			}
			return "Vault #" + a[1] + " released: returned at the player's next login (or now, if online)";
		}
		return "Vault #" + a[1] + " dismissed";
	}

	std::string CmdPending(const std::vector<std::string>& a)
	{
		if (a.size() < 2) return "Usage: LogoutVaults.Pending <EOS id>";
		const std::string key = Lower(a[1]);
		Db& db = AdminDb();
		auto rows = db.Query("SELECT v.id, v.state, v.created_at, IF(v.map_name='', v.server_name, v.map_name), "
			"(SELECT COUNT(*) FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending'), "
			"IF(p.boss_hold=1,IF(t.return_at=" + std::to_string(kTekCaveHeldReturnAt) + ",1,2),0), v.survivor_id, t.restore_server FROM lv_vault v "
			"LEFT JOIN lv_travel_stage t ON t.vault_id=v.id LEFT JOIN lv_travel_pet_stage p ON p.vault_id=v.id WHERE v.player_key='" + db.Esc(key) +
			"' AND v.state IN ('pending_save','open','held') ORDER BY v.created_at");
		if (!rows) return "Database error: " + db.LastError();
		if (rows->empty()) return "Nothing waiting for " + key;
		const std::uint64_t survivor = OnlineSurvivor(key);
		std::string out = "Waiting for " + key + ":";
		for (const auto& r : *rows)
		{
			const auto hold = OptI(r, 5);
			out += "\n#" + Opt(r, 0) + " " + Opt(r, 1) + " from " + Opt(r, 3) + ", " + Opt(r, 4) + " item(s)" +
				(hold == 1 ? " (Tek Cave hold)" : hold == 2 ? " (Boss arena hold)" : "");
			if (survivor && !Opt(r, 6).empty() && Opt(r, 6) != std::to_string(survivor))
				out += " (belongs to another character of this player)";
			if (const auto bound = Opt(r, 7); !hold && !bound.empty() && Lower(bound) != Lower(g_server))
				out += " (from a transfer, returns on " + bound + ")";
		}
		return out;
	}

	// Travel vaults return where the game completes a character download, otherwise on their source map. A character put
	// back by hand (profile from a backup) completes none, so its vaults wait elsewhere: this assigns them to this map.
	std::string CmdDeliver(const std::vector<std::string>& a)
	{
		if (a.size() < 2) return "Usage: LogoutVaults.Deliver <EOS id> (on the map the player is on)";
		const std::string key = Lower(a[1]);
		if (!IsEosId(key)) return "Not an EOS id: " + a[1];
		if (!g_travel_schema_ready) return "Travel staging is not available (see LogoutVaults.Status)";
		if (g_block_foreign_items) return "This map does not return vaults from other maps (item downloads blocked)";
		const std::uint64_t survivor = OnlineSurvivor(key);
		if (!survivor) return "The player must be on this map with a living character";
		Db& db = AdminDb();
		const std::string here = db.Esc(g_server);
		// Only this character's vaults, no boss or Tek Cave holds, nothing another map is returning right now, and only
		// with items this map may hand out (items whose class was missing elsewhere are reclaimed on their source map).
		const std::string tables = "lv_vault v JOIN lv_travel_stage t ON t.vault_id=v.id LEFT JOIN lv_travel_pet_stage p ON p.vault_id=v.id";
		const std::string match = " WHERE v.player_key='" + db.Esc(key) + "' AND t.survivor_id=" + std::to_string(survivor) +
			" AND v.state IN ('open','pending_save') AND v.server_name<>'" + here + "' AND COALESCE(t.restore_server,'')<>'" + here +
			"' AND COALESCE(p.boss_hold,0)=0 AND (v.lease_until IS NULL OR v.lease_until<" + std::to_string(Now()) + ") AND v.returning_on IS NULL"
			" AND EXISTS (SELECT 1 FROM lv_item i LEFT JOIN lv_travel_item_source s ON s.item_id=i.id "
			"WHERE i.vault_id=v.id AND i.state='pending' AND s.item_id IS NULL)" +
			(g_block_foreign_pets ? " AND NOT EXISTS (SELECT 1 FROM lv_item pi JOIN lv_travel_pet tp ON tp.item_id=pi.id WHERE pi.vault_id=v.id AND pi.state='pending')" : "");
		const auto rows = db.Query("SELECT v.id, v.state, IF(v.map_name='', v.server_name, v.map_name), "
			"(SELECT COUNT(*) FROM lv_item i WHERE i.vault_id=v.id AND i.state='pending') FROM " + tables + match + " ORDER BY v.created_at");
		if (!rows) return "Database error: " + db.LastError();
		if (rows->empty()) return "No travel vault of this character is waiting for another map (see LogoutVaults.Pending)";
		std::string ids, out;
		bool unsaved = false;
		for (const auto& r : *rows)
		{
			ids += (ids.empty() ? "" : ",") + std::to_string(OptI(r, 0));
			out += "\n#" + Opt(r, 0) + " from " + Opt(r, 2) + ", " + Opt(r, 3) + " item(s)";
			unsaved |= Opt(r, 1) == "pending_save";
		}
		// The conditions again: another map may have taken one since the list was read.
		const long long n = db.Exec("UPDATE " + tables + " SET t.restore_server='" + here + "'" + match + " AND v.id IN (" + ids + ")");
		if (n < 0) return "Database error: " + db.LastError();
		if (auto it = g_players.find(key); it != g_players.end())
			it->second.next_check = 0;
		Log::GetLog()->info("LogoutVaults: admin assigned {} travel vault(s) of {} to this map", n, key);
		return std::to_string(n) + " of " + std::to_string(rows->size()) + " travel vault(s) will return here within a few seconds" +
			(unsaved ? " (after the next save of their source map)" : "") + ":" + out;
	}

	// One-time import from other vault tables (same MariaDB server). Idempotent: vaults are
	// matched on their source id, and items are only added to imported vaults that have none yet.
	std::string CmdImport(const std::vector<std::string>& a)
	{
		const auto& im = g_cfg.import;
		if (im.database.empty()) return "Import.Database is empty in config.json";
		if (!IsSafeIdentifier(im.database) || !IsSafeIdentifier(im.vault_table) || !IsSafeIdentifier(im.item_table))
			return "Import names may only contain letters, digits and _";
		const bool dry = a.size() < 2 || Lower(a[1]) != "run";
		const std::string vt = im.database + "." + im.vault_table, it = im.database + "." + im.item_table;
		const std::string later = "EXISTS (SELECT 1 FROM " + vt + " l WHERE l.eosid=v.eosid AND l.vaulttype=1 AND l.dtinsert>v.dtinsert)";
		const std::string state = "CASE WHEN v.vaulttype=1 AND NOT " + later + " THEN 'open' ELSE 'held' END";
		const std::string from = " FROM " + vt + " v WHERE v.deleted='N' AND v.vaulttype IN (0,1) AND NOT EXISTS (SELECT 1 FROM lv_vault x WHERE x.source_vault_id=v.id)";
		Db& db = AdminDb();
		if (dry)
		{
			auto rows = db.Query("SELECT " + state + " AS s, COUNT(*), SUM((SELECT COUNT(*) FROM " + it + " i WHERE i.vaultid=v.id))" + from + " GROUP BY s");
			if (!rows) return "Database error: " + db.LastError();
			std::string out = "Dry run (nothing changed). Would import:";
			if (rows->empty()) out += " nothing (already imported, or no open vaults)";
			for (const auto& r : *rows) out += " " + Opt(r, 0) + "=" + Opt(r, 1) + " vault(s)/" + Opt(r, 2) + " item(s)";
			return out + ". Run LogoutVaults.Import run to import.";
		}
		DbTransaction transaction(db);
		if (!transaction) return "Database error: " + db.LastError();
		const long long vaults = db.Exec("INSERT INTO lv_vault (player_key, state, created_at, server_name, map_name, source, source_vault_id, note) SELECT LOWER(v.eosid), " +
			state + ", IFNULL(v.dtinsert,0), IFNULL(v.serverinkey,''), IFNULL(v.serverinkey,''), 'import', v.id, "
			"CONCAT('imported: type ', v.vaulttype, ' ', IFNULL(v.vaultname,''), ' serverin ', IFNULL(v.serverin,''))" + from);
		const long long items = vaults < 0 ? -1 : db.Exec("INSERT INTO lv_item (vault_id, slot, class_path, quantity, data) SELECT n.id, IFNULL(i.slot,-1), "
			"IFNULL(i.blueprint, SUBSTRING_INDEX(IFNULL(i.itemname,''), '_C_', 1)), IFNULL(i.qtd,1), IF(i.itemdata IS NULL, NULL, UNHEX(i.itemdata)) FROM " + it +
			" i JOIN lv_vault n ON n.source_vault_id=i.vaultid WHERE n.source='import' AND NOT EXISTS (SELECT 1 FROM lv_item y WHERE y.vault_id=n.id)");
		if (vaults < 0 || items < 0)
			return "Import failed: " + db.LastError();
		if (!transaction.Commit())
			return "Import commit could not be confirmed. Check the imported vaults before retrying. Database error: " + db.LastError();
		Log::GetLog()->info("LogoutVaults: imported {} vault(s) with {} item(s)", vaults, items);
		return "Imported " + std::to_string(vaults) + " vault(s) with " + std::to_string(items) + " item(s). Held vaults: LogoutVaults.Held";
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
			if (cmd == "logoutvaults.deliver") return CmdDeliver(a);
			if (cmd == "logoutvaults.import") return CmdImport(a);
		}
		catch (const std::exception& e)
		{
			return std::string("Error: ") + e.what();
		}
		return {};
	}

	const wchar_t* kCommands[] = { L"LogoutVaults.Status", L"LogoutVaults.Held", L"LogoutVaults.Show", L"LogoutVaults.Release",
		L"LogoutVaults.Dismiss", L"LogoutVaults.Pending", L"LogoutVaults.Reopen", L"LogoutVaults.Deliver",
		L"LogoutVaults.Import" };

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
		const FString msg = ToF(Dispatch(ToStd(*cmd)));
		AsaApi::GetApiUtils().SendServerMessage(pc, FLinearColor(0.4f, 1.0f, 0.4f, 1.0f), L"{}", *msg);
	}
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------

DECLARE_HOOK(AShooterGameMode_Logout, void, AShooterGameMode*, AController*);
DECLARE_HOOK(LogoutNetCleanup, void, AShooterPlayerController*, UNetConnection*);
DECLARE_HOOK(ShoulderClear, void, APrimalCharacter*, bool, bool);
DECLARE_HOOK(AShooterGameMode_SaveWorld, void, AShooterGameMode*, bool, bool, bool);
DECLARE_HOOK(TravelInventoryOpen, void, AShooterPlayerController*, UPrimalInventoryComponent*);
DECLARE_HOOK(TravelPromptResult, void, AShooterPlayerController*, bool);
DECLARE_HOOK(ItemNotifyEditText, void, UPrimalItem*, AShooterPlayerController*);
DECLARE_HOOK(ControllerProcessEvent, void, AShooterPlayerController*, UFunction*, void*);
DECLARE_HOOK(UploadCharacterData, void, AShooterPlayerController*, UPrimalInventoryComponent*);
DECLARE_HOOK(TravelInventoryClose, void, AShooterPlayerController*, UPrimalInventoryComponent*);
DECLARE_HOOK(TravelDownloadComplete, void, AShooterPlayerController*, bool, int, const FString*);
DECLARE_HOOK(TravelUploadRequest, void, AShooterPlayerController*, UPrimalInventoryComponent*, int);
DECLARE_HOOK(BossCraft, void, AShooterPlayerController*, UPrimalInventoryComponent*, FItemNetID);
DECLARE_HOOK(MissionTeleport, bool, AActor*, APrimalCharacter*, UE::Math::TVector<double>, bool, UE::Math::TRotator<double>, bool, bool, bool);
DECLARE_HOOK(MissionReverseTeleport, bool, AActor*, APrimalCharacter*);
DECLARE_HOOK(MissionAddPlayer, bool, AActor*, AShooterCharacter*, bool);

void MaybeStageMissionPets(AActor* mission, APrimalCharacter* character)
{
	if (g_alive && g_world_ready && g_cfg.travel_prepare_pets && g_cfg.store_on_ascension && !g_cfg.travel_pet_trace_only &&
		g_codec && g_travel_schema_ready && mission && character &&
		character->ClassField()->IsChildOf(AShooterCharacter::StaticClass()) && IsAscensionMission(mission))
	{
		auto* body = static_cast<AShooterCharacter*>(character);
		auto* controller = body->ControllerField().Get();
		if (!body->IsDead() && controller && controller->ClassField()->IsChildOf(AShooterPlayerController::StaticClass()))
			StageMissionPets(static_cast<AShooterPlayerController*>(controller), body, mission);
	}
}

// AMissionType.AddPlayerToMission: HLN-A / the palace terminal adds the survivor before any teleport. Shoulder pets
// count against the mission's creature cap, so they are vaulted here, before the survivor goes in.
bool Hook_MissionAddPlayer(AActor* mission, AShooterCharacter* character, bool force)
{
	const bool added = MissionAddPlayer_original(mission, character, force);
	try { if (added) MaybeStageMissionPets(mission, character); }
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: mission pet hold failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: mission pet hold failed: {}", "unknown exception"); }
	return added;
}

// AMissionType.TeleportCharacterForMission: shoulder pets are cleared inside; pod them before it runs.
bool Hook_MissionTeleport(AActor* mission, APrimalCharacter* character, UE::Math::TVector<double> location, bool override_rotation,
	UE::Math::TRotator<double> rotation, bool force_return_location, bool was_mounted, bool skip_dino_checks)
{
	try { MaybeStageMissionPets(mission, character); }
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: mission pet hold failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: mission pet hold failed: {}", "unknown exception"); }
	return MissionTeleport_original(mission, character, location, override_rotation, rotation, force_return_location, was_mounted, skip_dino_checks);
}

// AMissionType.ReverseTeleportCharacter: the survivor is back at the start point; the held pets can return.
bool Hook_MissionReverseTeleport(AActor* mission, APrimalCharacter* character)
{
	const bool ok = MissionReverseTeleport_original(mission, character);
	try
	{
		if (ok && character && character->ClassField()->IsChildOf(AShooterCharacter::StaticClass()))
			if (auto* member = FindTekCaveMember(static_cast<AShooterCharacter*>(character));
				member && member->mission && !member->died && !member->release && !member->ascension.requested && !member->ascension.succeeded &&
				(!member->ascends || (PetTravel::Read<bool>(mission, L"BossWasKilled?") != true && !RecentBossDefeat(KeyOf(character->ControllerField())))))
			{
				member->release = true;
				Log::GetLog()->info("LogoutVaults: {} returned from the mission; held pets ready", KeyOf(character->ControllerField()));
			}
	}
	catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: mission return observation failed: {}", e.what()); }
	catch (...) { Log::GetLog()->warn("LogoutVaults: mission return observation failed: {}", "unknown exception"); }
	return ok;
}
DECLARE_HOOK(BossDeath, bool, AShooterCharacter*, float, const FDamageEvent*, AController*, AActor*);
DECLARE_HOOK(BossRespawn, void, AShooterGameMode*, AController*);
DECLARE_HOOK(BossPlayerTeleport, void, UObject*, FFrame*, void*);
DECLARE_HOOK(AscensionDataUploadResult, void, AShooterPlayerController*, bool);
DECLARE_HOOK(AscensionItemsUploadResult, void, AShooterPlayerController*, bool);

void Hook_AscensionDataUploadResult(AShooterPlayerController* pc, bool success)
{
	try { ObserveBossUploadResult(pc, success); }
	catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: boss ascension upload observation failed: {}", e.what()); }
	catch (...) { Log::GetLog()->warn("LogoutVaults: boss ascension upload observation failed: {}", "unknown exception"); }
	AscensionDataUploadResult_original(pc, success);
}

void Hook_AscensionItemsUploadResult(AShooterPlayerController* pc, bool success)
{
	try { ObserveBossUploadResult(pc, success); }
	catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: boss ascension upload observation failed: {}", e.what()); }
	catch (...) { Log::GetLog()->warn("LogoutVaults: boss ascension upload observation failed: {}", "unknown exception"); }
	AscensionItemsUploadResult_original(pc, success);
}

void Hook_BossCraft(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal, FItemNetID recipe)
{
	try
	{
		if (!BeginBossAttempt(pc, terminal, recipe))
			return;
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->warn("LogoutVaults: could not inspect boss activation: {}", e.what());
		if (std::ranges::any_of(g_travel_stages, [terminal](auto& kv)
			{ return kv.second.has_pets && kv.second.terminal.Get() == terminal; }))
		{
			Tell(pc, "Boss summon paused. Close the terminal and wait for the prepared pets to recover.");
			return;
		}
	}
	catch (...)
	{
		Log::GetLog()->warn("LogoutVaults: could not inspect boss activation: {}", "unknown exception");
		if (std::ranges::any_of(g_travel_stages, [terminal](auto& kv)
			{ return kv.second.has_pets && kv.second.terminal.Get() == terminal; }))
		{
			Tell(pc, "Boss summon paused. Close the terminal and wait for the prepared pets to recover.");
			return;
		}
	}
	BossCraft_original(pc, terminal, recipe);
}

bool Hook_BossDeath(AShooterCharacter* character, float damage, const FDamageEvent* event, AController* killer, AActor* causer)
{
	std::string key;
	std::vector<BossMember*> arena_members;
	FWeakObjectPtr dying;
	std::string tek_cave_key;
	FWeakObjectPtr tek_cave_body;
	try
	{
		if (const auto* member = FindTekCaveMember(character); member && !member->release && !member->ascension.succeeded)
		{
			bool inside = member->in_overseer_arena || member->mission;
			auto* manager = static_cast<AActor*>(g_tek_cave_manager.Get());
			if (!inside && member->generation == g_tek_cave_generation)
				if (const auto occupants = GetTekCaveOccupants(manager))
					inside = occupants->Contains(character);
			if (inside)
			{
				tek_cave_key = KeyOf(character->ControllerField());
				tek_cave_body = character;
			}
		}
	}
	catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: Tek Cave death observation failed: {}", e.what()); }
	catch (...) { Log::GetLog()->warn("LogoutVaults: Tek Cave death observation failed (unknown exception)"); }
	if (character && !g_boss_attempts.empty())
	{
		try
		{
			key = KeyOf(character->ControllerField());
			dying = character;
			const auto survivor = character->GetLinkedPlayerDataID();
			for (auto& attempt : g_boss_attempts)
			{
				const auto member = attempt.members.find(key);
				auto* manager = static_cast<AActor*>(attempt.manager.Get());
				if (attempt.mission)
				{
					if (member != attempt.members.end() && member->second.survivor == survivor && member->second.entered &&
						!member->second.release && character->IsInMission())
						arena_members.push_back(&member->second);
					continue;
				}
				if (manager && member != attempt.members.end() && member->second.survivor == survivor &&
					!member->second.teleported_home && attempt.arena_generation > 0 &&
					PetTravel::Read<double>(manager, L"LastArenaActivatedTime") == attempt.arena_generation &&
					PetTravel::InBossArena(manager, character) == true)
					arena_members.push_back(&member->second);
			}
		}
		catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: boss death observation failed: {}", e.what()); }
		catch (...) { Log::GetLog()->warn("LogoutVaults: boss death observation failed (unknown exception)"); }
	}
	std::string death_key;
	try
	{
		if (StoreDeath(character))
			death_key = KeyOf(character->ControllerField());
	}
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: death recovery failed, items stay with ARK: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: death recovery failed (unknown exception), items stay with ARK"); }
	const bool died = BossDeath_original(character, damage, event, killer, causer);
	if (died && !tek_cave_key.empty())
		if (const auto it = g_tek_cave_members.find(tek_cave_key); it != g_tek_cave_members.end())
		{
			it->second.died = true;
			it->second.dead_body = tek_cave_body;
			Log::GetLog()->info("LogoutVaults: confirmed Tek Cave/Overseer death for {}", tek_cave_key);
		}
	if (!died && !death_key.empty())
	{
		// ARK did not kill the character after all: give the saved items straight back.
		Log::GetLog()->info("LogoutVaults: death of {} did not happen; returning the saved items now", death_key);
		g_last_death_store.erase(death_key);
		g_players[death_key].next_check = 0;
	}
	if (died)
		for (auto* member : arena_members)
		{
			member->entered = true;
			member->died = true;
			member->dead_body = dying;
			Log::GetLog()->info("LogoutVaults: confirmed arena death for survivor {}", key);
		}
	return died;
}

void Hook_BossRespawn(AShooterGameMode* gm, AController* player)
{
	BossRespawn_original(gm, player);
	if (player && (g_cfg.death.enabled || g_cfg.store_on_ascension))
		try
		{
			// A death or ascension vault becomes returnable once the new body is ready; look again straight away.
			if (const auto key = KeyOf(player); IsEosId(key))
				if (const auto it = g_players.find(key); it != g_players.end())
					it->second.next_check = 0;
		}
		catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: respawn check failed: {}", e.what()); }
		catch (...) { Log::GetLog()->warn("LogoutVaults: respawn check failed (unknown exception)"); }
	if (!player || g_boss_attempts.empty()) return;
	try
	{
		const auto key = KeyOf(player);
		for (auto& attempt : g_boss_attempts)
			if (auto it = attempt.members.find(key); it != attempt.members.end() && it->second.died)
				it->second.respawned = true;
	}
	catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: boss respawn observation failed: {}", e.what()); }
	catch (...) { Log::GetLog()->warn("LogoutVaults: boss respawn observation failed (unknown exception)"); }
}

void Hook_BossPlayerTeleport(UObject* actor, FFrame* stack, void* result)
{
	AActor* returning_manager = nullptr;
	double returning_generation = 0;
	std::uint64_t returning_survivor = 0;
	std::string key;
	std::string entering_overseer;
	try
	{
		if (actor && stack && g_overseer_teleporter_class && !g_tek_cave_members.empty() &&
			actor->ClassField()->IsChildOf(AShooterCharacter::StaticClass()))
		{
			auto* character = static_cast<AShooterCharacter*>(actor);
			if (const auto* member = FindTekCaveMember(character); member && !member->died && !member->release)
			{
				static const auto do_teleport = PetTravel::ReflectionName(L"DoTeleport");
				for (auto* frame = stack; frame; frame = frame->PreviousFrameField())
				{
					auto* caller = frame->ObjectField();
					auto* node = frame->NodeField();
					if (caller && node && node->NameField() == do_teleport &&
						caller->ClassField()->IsChildOf(g_overseer_teleporter_class))
					{
						entering_overseer = KeyOf(character->ControllerField());
						break;
					}
				}
			}
		}
		if (actor && stack && !g_boss_attempts.empty() && actor->ClassField()->IsChildOf(AShooterCharacter::StaticClass()))
		{
			auto* character = static_cast<AShooterCharacter*>(actor);
			if (!character->IsDead())
			{
				key = KeyOf(character->ControllerField());
				const auto survivor = character->GetLinkedPlayerDataID();
			for (auto& attempt : g_boss_attempts)
				{
					const auto member = attempt.members.find(key);
					auto* manager = static_cast<AActor*>(attempt.manager.Get());
					if (!manager || attempt.arena_generation <= 0 || member == attempt.members.end() ||
						!member->second.entered || member->second.died || member->second.release || member->second.survivor != survivor)
						continue;
					const auto generation = PetTravel::Read<double>(manager, L"LastArenaActivatedTime");
					const auto home = PetTravel::Read<double>(manager, L"TeleportToHomeStartedAtTime");
					if (generation != attempt.arena_generation || !home || *home < attempt.arena_generation)
						continue;
					auto* return_function = manager->ClassField()->FindFunctionByName(
						PetTravel::ReflectionName(L"TeleportBackToHome"), EIncludeSuperFlag::IncludeSuper);
					if (!return_function)
						continue;
				// The arena picks a random landing offset. Identify its return by the calling Blueprint.
					for (auto* frame = stack; frame; frame = frame->PreviousFrameField())
					{
						if (frame->ObjectField() == manager && frame->NodeField() == return_function)
						{
							returning_manager = manager;
							returning_generation = attempt.arena_generation;
							returning_survivor = survivor;
							Log::GetLog()->info("LogoutVaults: matched stock boss return teleport call for {}", key);
							break;
						}
					}
					if (returning_manager)
						break;
				}
			}
		}
	}
	catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: boss return observation failed: {}", e.what()); }
	catch (...) { Log::GetLog()->warn("LogoutVaults: boss return observation failed: {}", "unknown exception"); }
	BossPlayerTeleport_original(actor, stack, result);
	if (!entering_overseer.empty())
		if (const auto it = g_tek_cave_members.find(entering_overseer); it != g_tek_cave_members.end())
		{
			it->second.in_overseer_arena = result && *static_cast<const bool*>(result);
			Log::GetLog()->info("LogoutVaults: Overseer entry teleport for {} {}",
				entering_overseer, it->second.in_overseer_arena ? "succeeded" : "failed");
		}
	if (!returning_manager)
		return;
	if (!result || !*static_cast<const bool*>(result))
	{
		Log::GetLog()->warn("LogoutVaults: stock boss return teleport did not report success for {}", key);
		return;
	}
	Log::GetLog()->info("LogoutVaults: stock boss return teleport succeeded for {}", key);
	for (auto& attempt : g_boss_attempts)
	{
		if (attempt.manager.Get() != returning_manager || attempt.arena_generation != returning_generation)
			continue;
		const auto member = attempt.members.find(key);
		if (member != attempt.members.end() && member->second.survivor == returning_survivor && !member->second.died)
		{
			member->second.teleported_home = true;
			break;
		}
	}
}

void Hook_TravelInventoryOpen(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
{
	FWeakObjectPtr remote, prompt_terminal;
	if (g_travel_hooks && g_alive && terminal && (g_cfg.travel_prepare_pets || !g_cfg.travel_structure_blueprint.empty()))
		remote = terminal;
	if (g_cfg.travel_prompt && terminal)
		prompt_terminal = terminal;
	TravelInventoryOpen_original(pc, terminal);
	try
	{
		if (g_travel_hooks && g_alive && (g_cfg.travel_prepare_pets || !g_cfg.travel_structure_blueprint.empty()))
			if (auto* inv = static_cast<UPrimalInventoryComponent*>(remote.Get()))
				StageTravel(pc, inv);
	}
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: travel staging failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: travel staging failed: {}", "unknown exception"); }
	try
	{
		if (auto* inv = static_cast<UPrimalInventoryComponent*>(prompt_terminal.Get()); inv && g_alive)
			MaybeTravelPrompt(pc, inv, false);
	}
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: travel prompt failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: travel prompt failed: {}", "unknown exception"); }
}

// The game's forced character upload (ascension on every map): the server asks the client to upload its
// character with the client RPC TryToForceUploadCharacter. Its native send thunk has no offset in the AsaApi
// cache, so the call is caught where every controller RPC passes: ProcessEvent (one FName compare per call).
// Store first, then let the request go out.
void Hook_ControllerProcessEvent(AShooterPlayerController* pc, UFunction* function, void* params)
{
	if (pc && function && g_cfg.store_on_ascension)
		try
		{
			static const FName force_upload("TryToForceUploadCharacter");
			static const FName defeated("ClientNotifyDefeatedDino");
			const FName name = function->NameField();
			if (name == defeated)
			{
				g_boss_defeats[KeyOf(pc)] = std::chrono::steady_clock::now();
				Log::GetLog()->info("LogoutVaults: boss defeat reported to {}; an upload within {:.0f} s is treated as ascension",
					KeyOf(pc), kAscensionUploadWindowSeconds);
			}
			else if (name == force_upload)
			{
				const auto key = KeyOf(pc);
				const auto* cave = FindTekCaveMember(pc->GetPlayerCharacter());
				const auto* boss = FindBossMember(key);
				if ((cave && !cave->died && !cave->release) || (boss && !boss->died && !boss->release))
					g_boss_defeats[key] = std::chrono::steady_clock::now(); // wait for the server's actual upload request
				else
				{
					Log::GetLog()->info("LogoutVaults: forced character upload for {} (ascension)", key);
					g_boss_defeats.erase(key);
					StoreForAscension(pc);
				}
			}
		}
		catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: ascension store failed: {}", e.what()); }
		catch (...) { Log::GetLog()->error("LogoutVaults: ascension store failed: {}", "unknown exception"); }
	ControllerProcessEvent_original(pc, function, params);
}

// Data-only character upload (ascension variant that leaves the items behind and loses them).
void Hook_UploadCharacterData(AShooterPlayerController* pc, UPrimalInventoryComponent* inventory)
{
	try { if (RecognizeAscensionUpload(pc, "character data only")) PrepareAscensionUpload(pc); }
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: ascension store failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: ascension store failed: {}", "unknown exception"); }
	UploadCharacterData_original(pc, inventory);
}

// Chibis ask for a name on every equip while unnamed (each transfer / vault return). Skipped when configured;
// players name them with the chibi name command instead. Every other item's edit-text prompt is untouched.
void Hook_ItemNotifyEditText(UPrimalItem* item, AShooterPlayerController* pc)
{
	try
	{
		if (g_cfg.chibi_suppress_name_prompt && item && IsChibi(item))
			return;
	}
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: chibi name prompt check failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: chibi name prompt check failed: {}", "unknown exception"); }
	ItemNotifyEditText_original(item, pc);
}

// The stock "Transfer Survivor" dialog's answer. Answers to a prompt LogoutVaults sent are consumed here (the
// game mode never sees them); every other answer, e.g. a real duplicate-survivor transfer, passes through.
void Hook_TravelPromptResult(AShooterPlayerController* pc, bool accept)
{
	bool ours = false;
	try
	{
		if (pc && g_alive)
			if (const auto it = g_travel_prompts.find(KeyOf(pc)); it != g_travel_prompts.end() && it->second.pending && it->second.shown &&
				Now() - it->second.sent_at <= kTravelPromptAnswerSeconds)
			{
				ours = true;
				it->second.pending = false;
				Log::GetLog()->info("LogoutVaults: travel prompt answer from {}: {}", it->first, accept ? "accept" : "cancel");
				if (accept)
					StageRestrictedForTravel(pc, static_cast<UPrimalInventoryComponent*>(it->second.terminal.Get()));
			}
	}
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: travel prompt answer failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: travel prompt answer failed: {}", "unknown exception"); }
	if (!ours)
		TravelPromptResult_original(pc, accept);
}

void Hook_TravelInventoryClose(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal)
{
	try
	{
		if (pc && terminal && g_cfg.travel_prepare_pets && g_cfg.travel_pet_trace_only && terminal->bIsTributeInventory().Get())
			Log::GetLog()->info("LogoutVaults: pet preparation trace terminal closed for {}", KeyOf(pc));
	}
	catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: terminal close observation failed: {}", e.what()); }
	catch (...) { Log::GetLog()->warn("LogoutVaults: terminal close observation failed: {}", "unknown exception"); }
	TravelInventoryClose_original(pc, terminal);
	try { CloseTravelStage(pc, terminal); }
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: travel close failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: travel close failed: {}", "unknown exception"); }
}

void Hook_TravelDownloadComplete(AShooterPlayerController* pc, bool success, int result, const FString* message)
{
	TraceTravelInventory(pc, success ? "download_before" : "download_failed", result);
	TravelDownloadComplete_original(pc, success, result, message);
	if (success)
		TraceTravelInventory(pc, "download_after", result);
	try
	{
		if (!success || !g_alive || !g_world_ready || !g_travel_hooks || !pc)
			return;
		const std::string key = KeyOf(pc);
		auto* character = pc->GetPlayerCharacter();
		if (!IsEosId(key) || !character)
			return;
		if (const auto survivor = character->GetLinkedPlayerDataID())
		{
			PlayerState& state = g_players[key];
			state.travel_arrived_at = Now();
			state.travel_arrived_survivor = survivor;
			g_arrivals[key] = { state.travel_arrived_at, survivor };
			state.waiting_travel_save = false;
			state.next_check = 0;
			if (VerboseTravelLogging())
				state.travel_trace_next_tick = "arrival_ready";
		}
	}
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: tracking travel arrival failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: tracking travel arrival failed: {}", "unknown exception"); }
}

void Hook_TravelUploadRequest(AShooterPlayerController* pc, UPrimalInventoryComponent* terminal, int for_club_ark)
{
	bool ascension = false;
	try
	{
		ascension = !for_club_ark && RecognizeAscensionUpload(pc, "character and items");
		if (ascension)
			PrepareAscensionUpload(pc);
	}
	catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: ascension store failed: {}", e.what()); }
	catch (...) { Log::GetLog()->error("LogoutVaults: ascension store failed: {}", "unknown exception"); }
	if (ascension)
	{
		TravelUploadRequest_original(pc, terminal, for_club_ark);
		return;
	}
	try
	{
		if (pc && !for_club_ark && !RecordTravelUpload(pc, terminal))
		{
			TraceTravelInventory(pc, "upload_rejected");
			return;
		}
		// This RPC is not only travel: mods and the client also send it with no travel terminal open (seen at login
		// on the Island test server, 2026-11-30). Only a request made while a tribute inventory is open is travel.
		bool at_terminal = false;
		if (pc)
			for (auto& entry : pc->RemoteViewingInventoriesField())
				if (auto* inv = static_cast<UPrimalInventoryComponent*>(entry.Get()); inv && inv->bIsTributeInventory().Get())
					at_terminal = true;
		if (at_terminal && !for_club_ark)
			TraceTravelInventory(pc, "upload_before_staging");
		if (pc && !for_club_ark && !at_terminal && (g_cfg.travel_upload_all || !g_cfg.travel_drop_to_bag.empty() || !g_cfg.travel_discard.empty() || g_cfg.travel_drop_unlevelled_chibis))
		{
			// not travel: leave the request alone
		}
		else if (pc && !for_club_ark && g_cfg.travel_upload_all)
			StoreAllForTravel(pc);
		else if (pc && !for_club_ark && g_alive && g_world_ready)
			DropTravelJunk(pc);
		if (at_terminal && !for_club_ark)
			TraceTravelInventory(pc, "upload_ready");
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->warn("LogoutVaults: tracking travel upload failed: {}", e.what());
		if (pc)
			if (const auto it = g_travel_stages.find(KeyOf(pc)); it != g_travel_stages.end() && it->second.has_pets)
			{
				Tell(pc, "Could not submit the prepared pet for travel. Try again after recovery.");
				return;
			}
	}
	catch (...)
	{
		Log::GetLog()->warn("LogoutVaults: tracking travel upload failed: {}", "unknown exception");
		if (pc)
			if (const auto it = g_travel_stages.find(KeyOf(pc)); it != g_travel_stages.end() && it->second.has_pets)
			{
				Tell(pc, "Could not submit the prepared pet for travel. Try again after recovery.");
				return;
			}
	}
	TravelUploadRequest_original(pc, terminal, for_club_ark);
}

// Remembers recent shoulder clears (the game takes pets off before some uploads and deaths), so the pet can
// still be captured for ascension or death recovery. The original always runs.
void Hook_ShoulderClear(APrimalCharacter* character, bool from_mounted, bool secondary)
{
	try
	{
		if (character && g_alive && (g_cfg.store_shoulder_pets_on_logout || g_cfg.store_on_ascension ||
			g_cfg.death.KeepsShoulderPets()) &&
			character->ClassField()->IsChildOf(AShooterCharacter::StaticClass()))
			if (auto* pet = (secondary ? character->SecondaryMountedDinoField() : character->MountedDinoField()).Get())
			{
				const PetAttachment slot = secondary ? PetAttachment::SecondaryShoulder : PetAttachment::PrimaryShoulder;
				std::erase_if(g_recent_shoulder_clears, [&](RecentShoulderClear& r) { return r.character.Get() == character && r.slot == slot; });
				RecentShoulderClear recent;
				recent.character = character;
				recent.pet = pet;
				recent.slot = slot;
				recent.at = std::chrono::steady_clock::now();
				AController* controller = character->ControllerField();
				recent.without_controller = !controller;
				g_recent_shoulder_clears.push_back(std::move(recent));
			}
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->warn("LogoutVaults: shoulder slot clear observation failed: {}", e.what());
	}
	catch (...) { Log::GetLog()->warn("LogoutVaults: shoulder slot clear observation failed (unknown exception)"); }
	ShoulderClear_original(character, from_mounted, secondary);
}

void Hook_LogoutNetCleanup(AShooterPlayerController* pc, UNetConnection* connection)
{
	try
	{
		if (pc && g_alive && g_world_ready && g_codec && g_cfg.store_on_logout && g_cfg.store_shoulder_pets_on_logout)
		{
			const bool shutdown = ShuttingDown();
			if (!shutdown || g_cfg.store_on_shutdown)
			{
				// ARK can clear both shoulder slots during controller cleanup, before game-mode logout.
				const auto [it, added] = g_disconnect_pets.try_emplace(pc);
				if (added)
				{
					it->second.controller = pc;
					StoreLogoutShoulderPets(AsaApi::GetApiUtils().GetShooterGameMode(), pc, shutdown, it->second.pods);
				}
			}
		}
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->error("LogoutVaults: shoulder pet storage before controller cleanup failed: {}", e.what());
	}
	catch (...)
	{
		Log::GetLog()->error("LogoutVaults: shoulder pet storage before controller cleanup failed: {}", "unknown exception");
	}
	LogoutNetCleanup_original(pc, connection);
}

void Hook_AShooterGameMode_Logout(AShooterGameMode* gm, AController* exiting)
{
	std::optional<PendingStore> pending;
	try
	{
		auto* pc = static_cast<AShooterPlayerController*>(exiting);
		auto disconnect = g_disconnect_pets.extract(pc);
		if (g_alive && g_world_ready && g_codec && g_cfg.store_on_logout)
		{
			const bool shutdown = ShuttingDown();
			if (!shutdown || g_cfg.store_on_shutdown)
			{
				std::unordered_set<std::uint64_t> logout_pods;
				if (disconnect)
					logout_pods = std::move(disconnect.mapped().pods);
				else if (g_cfg.store_shoulder_pets_on_logout)
				{
					try { StoreLogoutShoulderPets(gm, pc, shutdown, logout_pods); }
					catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: shoulder pet logout storage failed: {}", e.what()); }
					catch (...) { Log::GetLog()->error("LogoutVaults: shoulder pet logout storage failed: {}", "unknown exception"); }
				}
				pending = Store(pc, shutdown, StorePurpose::Logout, true, nullptr, logout_pods.empty() ? nullptr : &logout_pods);
			}
		}
		if (exiting)
		{
			const std::string key = KeyOf(exiting);
			if (auto it = g_players.find(key); it != g_players.end())
			{
				it->second.travel_arrived_at = 0;
				it->second.travel_arrived_survivor = 0;
				it->second.travel_trace_next_tick = nullptr;
				it->second.waiting_travel_save = false;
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
			{
				g_arrivals.erase(key);
				for (auto& pending : g_travel_acks)
					if (!pending.submitted && pending.ack.player_key == key)
						RecordReturned(pending);
			}
		}
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->error("LogoutVaults: logout hook error: {}", e.what());
	}
	catch (...)
	{
		Log::GetLog()->error("LogoutVaults: logout hook error: {}", "unknown exception");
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
			Log::GetLog()->error("LogoutVaults: logout hook error after logout: {}", "unknown exception");
		}
	}
}

void Hook_AShooterGameMode_SaveWorld(AShooterGameMode* gm, bool force_sync, bool force_even_if_disabled, bool as_backup)
{
	const bool primary_sync = force_sync && !as_backup;
	std::optional<PendingTravelSave> observation;
	if (g_alive && g_world_ready && g_cfg.travel_save_on_arrival)
	{
		try
		{
			CheckPendingTravelSave(gm);
			if ((primary_sync || (g_requesting_travel_save && !as_backup)) && gm && !WorldSaveInProgress(gm) &&
				(!g_unsaved.empty() || !g_travel_acks.empty()))
			{
				PendingTravelSave save;
				save.write_before = FileWriteStamp(g_save_file);
				if (save.write_before)
				{
					save.game_mode = gm;
					save.started_before = gm->WorldSaveStartedCountField();
					save.completed_before = gm->WorldSaveCompletedCountField();
					save.requested_at = std::chrono::steady_clock::now();
					for (const auto& journal : g_unsaved)
						if (journal.travel)
							save.snapshot.journals.insert(journal.id);
					for (const auto& pending : g_travel_acks)
						if (!pending.submitted)
							save.snapshot.receipts.insert(pending.ack.id);
					if (!save.snapshot.journals.empty() || !save.snapshot.receipts.empty())
						observation = std::move(save);
				}
			}
		}
		catch (const std::exception& e)
		{
			Log::GetLog()->warn("LogoutVaults: cannot inspect travel save: {}", e.what());
		}
		catch (...)
		{
			Log::GetLog()->warn("LogoutVaults: cannot inspect travel save: {}", "unknown exception");
		}
	}

	AShooterGameMode_SaveWorld_original(gm, force_sync, force_even_if_disabled, as_backup);
	try
	{
		if (!g_alive || !g_world_ready)
			return;
		if (!g_cfg.travel_save_on_arrival)
		{
			AfterWorldSave(0, primary_sync);
			return;
		}

		// The engine can finish its native write and advance the completion counter after SaveWorld returns.
		if (observation)
		{
			observation->started = gm->WorldSaveStartedCountField();
			if (static_cast<long long>(observation->started) == static_cast<long long>(observation->started_before) + 1)
			{
				if (g_pending_travel_save)
					RejectTravelSave(*g_pending_travel_save, observation->write_before, "primary travel save was superseded");
				observation->confirm_until = std::chrono::steady_clock::now() + std::chrono::seconds(force_sync ? 15 : 60);
				g_pending_travel_save = std::move(observation);
			}
			else
				RejectTravelSave(*observation, FileWriteStamp(g_save_file), "primary travel save did not start");
		}
		AfterWorldSave(0, false);
		CheckPendingTravelSave(gm);
	}
	catch (const std::exception& e)
	{
		Log::GetLog()->error("LogoutVaults: save hook error: {}", e.what());
	}
	catch (...)
	{
		Log::GetLog()->error("LogoutVaults: save hook error: {}", "unknown exception");
	}
}

// ---------------------------------------------------------------------------------------------
// Timer, config, load / unload
// ---------------------------------------------------------------------------------------------

namespace
{
	const char* kHookLogout = "AShooterGameMode.Logout(AController*)";
	const char* kHookLogoutNetCleanup = "AShooterPlayerController.OnNetCleanup(UNetConnection*)";
	const char* kHookShoulderClear = "APrimalCharacter.ClearMountedDino(bool,bool)";
	const char* kHookTravelPromptResult = "AShooterPlayerController.ServerTransferredPlayerConfirmationResult_Implementation(bool)";
	const char* kHookItemNotifyEditText = "UPrimalItem.NotifyEditText(AShooterPlayerController*)";
	// TryToForceUploadCharacter is a client RPC: the server only sends it and the client runs the
	// _Implementation (seen 2026-12-01: that hook never fired on the server, and the send thunk has no offset).
	const char* kHookForceUpload = "AShooterPlayerController.ProcessEvent(UFunction*,void*)";
	const char* kHookUploadData = "AShooterPlayerController.ServerUploadCharacterDataToArk_Implementation(UPrimalInventoryComponent*)";
	const char* kHookSave = "AShooterGameMode.SaveWorld(bool,bool,bool)";
	const char* kHookTravelOpen = "AShooterPlayerController.ServerActorViewRemoteInventory_Implementation(UPrimalInventoryComponent*)";
	const char* kHookTravelClose = "AShooterPlayerController.ServerActorCloseRemoteInventory_Implementation(UPrimalInventoryComponent*)";
	const char* kHookTravelArrival = "AShooterPlayerController.ClientOnEndDownloadTransferredPlayerCharacter(bool,int,FString&)";
	const char* kHookTravelUpload = "AShooterPlayerController.ServerUploadCurrentCharacterAndItems_Implementation(UPrimalInventoryComponent*,int)";
	const char* kHookBossCraft = "AShooterPlayerController.ServerCraftItem_Implementation(UPrimalInventoryComponent*,FItemNetID)";
	const char* kHookBossDeath = "AShooterCharacter.Die(float,FDamageEvent&,AController*,AActor*)";
	const char* kHookBossRespawn = "AShooterGameMode.RestartPlayer(AController*)";
	const char* kHookBossTeleport = "AActor.execK2_TeleportTo(UObject*,FFrame&,void*const)";
	const char* kHookMissionTeleport = "AMissionType.TeleportCharacterForMission(APrimalCharacter*,UE::Math::TVector<double>,bool,UE::Math::TRotator<double>,bool,bool,bool)";
	const char* kHookMissionReverseTeleport = "AMissionType.ReverseTeleportCharacter(APrimalCharacter*)";
	const char* kHookMissionAddPlayer = "AMissionType.AddPlayerToMission(AShooterCharacter*,bool)";
	const char* kHookAscensionDataUploadResult = "AShooterPlayerController.OnCharacterDataUploadedToArk(bool)";
	const char* kHookAscensionItemsUploadResult = "AShooterPlayerController.OnCurrentCharacterAndItemsUploaded(bool)";

	void ResolveBossBlueprints()
	{
		if (g_cfg.travel_prepare_pets && g_cfg.store_on_ascension && Lower(g_map) == "theisland" && !g_tek_cave_class)
			try
			{
				g_tek_cave_class = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/PrimalEarth/CoreBlueprints/BossTribute/DungeonArenaManager_TekCave.DungeonArenaManager_TekCave'"));
				g_overseer_teleporter_class = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/PrimalEarth/CoreBlueprints/BossTribute/BossTeleporter_EndBoss.BossTeleporter_EndBoss'"));
				if (!g_tek_cave_class || !g_overseer_teleporter_class)
					Log::GetLog()->warn("LogoutVaults: Tek Cave manager or Overseer teleporter Blueprint unavailable");
			}
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: Tek Cave Blueprint load failed: {}", e.what()); }
		if (g_cfg.travel_prepare_pets && g_boss_hooks && Lower(g_map).find("extinction") != std::string::npos && !g_ex_boss_recipe)
			try
			{
				g_ex_boss_recipe = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/Extinction/CoreBlueprints/Items/Tribute/PrimalItem_BossTributeEX.PrimalItem_BossTributeEX'"));
				g_ex_boss_arena_manager = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/Extinction/CoreBlueprints/Tribute/BossArenaManager_FZ.BossArenaManager_FZ'"));
				if (!g_ex_boss_recipe || !g_ex_boss_arena_manager)
				{
					Log::GetLog()->warn("LogoutVaults: King Titan Blueprints unavailable; King Titan fights are not tracked");
					g_ex_boss_recipe = g_ex_boss_arena_manager = nullptr;
				}
			}
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: King Titan Blueprint load failed: {}", e.what()); }
		if (g_cfg.travel_prepare_pets && g_cfg.store_on_ascension && Lower(g_map) == "genesis" && !g_gen1_final_stage_class)
			try
			{
				g_gen1_final_stage_class = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/Genesis/Missions/VRBattle/MissionType_VRBattle_FinalStage.MissionType_VRBattle_FinalStage'"));
				if (!g_gen1_final_stage_class)
					Log::GetLog()->warn("LogoutVaults: Master Controller final stage Blueprint unavailable; its ascension is not tracked");
			}
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: Master Controller Blueprint load failed: {}", e.what()); }
		if (!g_cfg.travel_prepare_pets || !g_boss_hooks || (g_boss_recipe && g_boss_teleporter && g_boss_arena_manager))
			return;
		try
		{
			g_boss_recipe = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/PrimalEarth/CoreBlueprints/Items/Armor/Cloth/PrimalItem_BossTributeGeneric.PrimalItem_BossTributeGeneric'"));
			g_boss_teleporter = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/PrimalEarth/CoreBlueprints/BossTribute/BossTeleporter.BossTeleporter'"));
			g_boss_arena_manager = UVictoryCore::BPLoadClass(ToF("Blueprint'/Game/PrimalEarth/CoreBlueprints/BossTribute/BossArenaManager.BossArenaManager'"));
		}
		catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: pet travel Blueprint load failed: {}", e.what()); }
		if (!g_boss_recipe || !g_boss_teleporter || !g_boss_arena_manager)
			Log::GetLog()->warn("LogoutVaults: stock boss Blueprint classes could not be resolved. Pet preparation is unavailable.");
	}

	DbConfig ToDbConfig(const DbSettings& s) { return DbConfig{ s.host, s.port, s.user, s.password, s.database, s.ssl }; }

	void OnWorldReady()
	{
		g_game_thread_id.store(GetCurrentThreadId(), std::memory_order_relaxed);
		g_map = MapName();
		g_server = !g_cfg.server_name.empty() ? g_cfg.server_name : g_map;
		g_started_at = Now();
		g_session = g_server + ":" + std::to_string(g_started_at) + ":" + std::to_string(GetCurrentProcessId());
		g_codec = Codec::Available(g_codec_why);
		if (!g_codec)
			Log::GetLog()->warn("LogoutVaults: {}. Nothing is stored at logout; only items that can be rebuilt from class + quantity are returned.", g_codec_why);
		std::error_code ec;
		fs::create_directories(JournalDir() / "acks", ec);
		for (const auto& entry : fs::directory_iterator(JournalDir(), ec))
			if (entry.path().extension() == L".lvboss")
				g_boss_held_journals.try_emplace(WideToUtf8(entry.path().stem().wstring()));
		ResolveBossBlueprints();
		ReadDownloadRules();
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

	void TickRestore(float)
	{
		if (!g_alive || !g_world_ready)
			return;
		try { ShowDueTravelPrompts(); }
		catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: travel prompt failed: {}", e.what()); }
		std::vector<std::string> waiting;
		for (const auto& [key, p] : g_players)
			if (!p.queue.empty())
				waiting.push_back(key);
		for (const auto& key : waiting)
			if (const auto it = g_players.find(key); it != g_players.end() && !it->second.queue.empty())
			{
				try { StepRestore(key, it->second); }
				catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: returning items to {} failed: {}", key, e.what()); }
				catch (...) { Log::GetLog()->error("LogoutVaults: returning items to {} failed (unknown exception)", key); }
				// The error came with the last item: finish, or this player's vaults stay blocked on this map.
				if (it->second.busy && it->second.queue.empty())
					try { FinishRestore(key, it->second); }
					catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: recording the items returned to {} failed: {}", key, e.what()); }
			}
	}

	void Tick()
	{
		if (!g_alive)
			return;
		std::erase_if(g_disconnect_pets, [](auto& entry) { return !entry.second.controller.Get(); });
		std::erase_if(g_recent_shoulder_clears, [now = std::chrono::steady_clock::now()](RecentShoulderClear& r)
			{ return !r.character.Get() || !r.pet.Get() || std::chrono::duration<double>(now - r.at).count() >
				(g_cfg.store_on_ascension ? kAscensionShoulderClearSeconds : kRecentShoulderClearSeconds); });
		if (!g_world_ready)
		{
			if (AsaApi::GetApiUtils().GetStatus() != AsaApi::ServerStatus::Ready || !AsaApi::GetApiUtils().GetWorld())
				return;
			g_world_ready = true;
			OnWorldReady();
		}
		++g_tick;
		g_queue.Drain();
		const long long now = Now();
		if (g_travel_schema_ready)
		{
			try { TickKingTitanAscension(); }
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: King Titan observation failed: {}", e.what()); }
			try { TickGenesisAscension(); }
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: Master Controller observation failed: {}", e.what()); }
			try { TickBossAttempts(now); }
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: boss observation failed. Holds remain pending: {}", e.what()); }
			try { TickTekCave(); }
			catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: Tek Cave observation failed. Holds remain pending: {}", e.what()); }
		}
		if (g_tick % 60 == 0 && (!g_travel_schema_ready || !g_recovered))
			PostSchemaAndRecovery();

		std::unordered_set<std::string> online;
		ForEachPlayer([&](AShooterPlayerController* pc)
		{
			const std::string key = KeyOf(pc);
			if (!IsEosId(key))
				return;
			online.insert(key);
			PlayerState& p = g_players[key];
			AShooterCharacter* character = nullptr;
			if (!ReadyInventory(pc, &character)) { p.ready_since = 0; return; }
			if (p.ready_since == 0) p.ready_since = now;
			if (const auto* phase = std::exchange(p.travel_trace_next_tick, nullptr);
				phase && character->GetLinkedPlayerDataID() == p.travel_arrived_survivor)
				TraceTravelInventory(pc, phase);
			if (const auto stage = g_travel_stages.find(key); stage != g_travel_stages.end())
			{
				if (!g_boss_held_journals.contains(stage->second.journal_id))
				{
					if (now >= stage->second.return_at)
					{
						g_travel_stages.erase(stage);
						p.next_check = 0;
					}
					else if (stage->second.has_pets && !stage->second.pet_submitted_at && !stage->second.terminal.Get() &&
						stage->second.return_at > now + kTravelCloseGraceSeconds)
						CloseTravelStage(pc, nullptr);
				}
			}
			if (const auto arrival = g_arrivals.find(key); !p.travel_arrived_at && arrival != g_arrivals.end() &&
				arrival->second.survivor == character->GetLinkedPlayerDataID())
			{
				p.travel_arrived_at = arrival->second.at;
				p.travel_arrived_survivor = arrival->second.survivor;
			}
			if (g_tick % 5 == 0 && !g_settling_pets.empty())
				try { SettlePets(key, pc, now); }
				catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: settling returned pets failed: {}", e.what()); }
			if (!g_companion_recovery.empty())
				try { ResumeCompanionRecovery(key, pc, now); }
				catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: companion recovery failed: {}", e.what()); }
			if (!p.queue.empty()) return; // returned every frame by TickRestore
			if (!p.busy && now - p.ready_since >= g_cfg.restore_delay_seconds && now >= p.next_check)
				StartRestore(key, false);
		});
		std::erase_if(g_players, [&](const auto& kv) { return !online.contains(kv.first) && !kv.second.busy; });
		std::erase_if(g_travel_prompts, [&](const auto& kv) { return !online.contains(kv.first); });
		std::erase_if(g_settling_pets, [&](const SettlingPet& s) { return !online.contains(s.key); });
		std::erase_if(g_companion_recovery, [&](const CompanionRecoveryTime& r) { return now - r.since > kCompanionRecoveryMaxAge; });
		std::erase_if(g_travel_stages, [&](const auto& kv)
		{
			return !online.contains(kv.first) && !g_boss_held_journals.contains(kv.second.journal_id);
		});

		if (g_tick % 10 == 0)
			for (const Ack& a : std::vector<Ack>(g_unacked))
				PostAck(a);
		if (g_pending_travel_save)
			CheckPendingTravelSave(AsaApi::GetApiUtils().GetShooterGameMode());
		// Any save of this map (autosave, shutdown save, saveworld) changes the save file.
		if (g_tick % 5 == 0)
		{
			if (g_save_file.empty() && g_tick % 60 == 0)
				g_save_file = FindSaveFile();
			ObserveSaveFile();
		}
		TickTravelSave();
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
		auto& chat = g_registrations->chat;
		const std::wstring w = Utf8ToWide(g_cfg.vault_command);
		chat.push_back(PluginGuards::ChatCommand(FString(w.c_str()), &CmdVault));
		if (!g_cfg.chibi_name_command.empty())
		{
			const std::wstring c = Utf8ToWide(g_cfg.chibi_name_command);
			chat.push_back(PluginGuards::ChatCommand(FString(c.c_str()), &CmdChibiName));
		}
		if (g_cfg.travel_prompt && !g_cfg.travel_prompt_command.empty())
		{
			const std::wstring t = Utf8ToWide(g_cfg.travel_prompt_command);
			chat.push_back(PluginGuards::ChatCommand(FString(t.c_str()), &CmdTravelPrompt));
		}
	}

	void UnregisterChatCommands()
	{
		g_registrations->chat.clear();
	}

	// Disables the hooks installed after the first `first`, newest first.
	void RemoveInstalledHooks(std::size_t first = 0)
	{
		auto& hooks = g_registrations->hooks;
		while (hooks.size() > first)
			hooks.pop_back();
	}

	// Installs a hook and keeps its guard. Throws if SetHook fails; the callers treat that as the
	// hook (or its whole optional group) being unavailable.
	template <typename T>
	bool InstallHook(const char* name, LPVOID detour, T** original)
	{
		g_registrations->hooks.emplace_back(name, detour, original);
		return true;
	}

	template <typename Install>
	bool InstallOptionalHooks(const char* feature, Install install)
	{
		const auto first = g_registrations->hooks.size();
		try { if (install()) return true; }
		catch (const std::exception& e) { Log::GetLog()->warn("LogoutVaults: {} hook setup failed: {}", feature, e.what()); }
		catch (...) { Log::GetLog()->warn("LogoutVaults: {} hook setup failed", feature); }
		RemoveInstalledHooks(first);
		Log::GetLog()->warn("LogoutVaults: {} hooks unavailable", feature);
		return false;
	}

	void InstallHooks()
	{
		InstallHook(kHookLogout, &Hook_AShooterGameMode_Logout, &AShooterGameMode_Logout_original); // required: throws if unavailable
		const bool logout_net_cleanup = InstallOptionalHooks("controller cleanup", [] {
			return InstallHook(kHookLogoutNetCleanup, &Hook_LogoutNetCleanup, &LogoutNetCleanup_original);
		});
		if (g_cfg.store_shoulder_pets_on_logout || g_cfg.store_on_ascension ||
			g_cfg.death.KeepsShoulderPets())
			InstallOptionalHooks("shoulder slot observation", [] {
				return InstallHook(kHookShoulderClear, &Hook_ShoulderClear, &ShoulderClear_original);
			});
		g_travel_prompt_installed = g_cfg.travel_prompt && InstallOptionalHooks("travel prompt answer", [] {
			return InstallHook(kHookTravelPromptResult, &Hook_TravelPromptResult, &TravelPromptResult_original);
		});
		g_cfg.travel_prompt = g_travel_prompt_installed;

		bool upload_data = false;
		if (g_cfg.store_on_ascension)
		{
			g_cfg.store_on_ascension = InstallOptionalHooks("forced ascension upload", [] {
				return InstallHook(kHookForceUpload, &Hook_ControllerProcessEvent, &ControllerProcessEvent_original);
			});
			if (g_cfg.store_on_ascension)
				upload_data = InstallOptionalHooks("data-only ascension upload", [] {
					return InstallHook(kHookUploadData, &Hook_UploadCharacterData, &UploadCharacterData_original);
				});
		}
		if (g_cfg.chibi_suppress_name_prompt)
			InstallOptionalHooks("chibi name prompt", [] {
				return InstallHook(kHookItemNotifyEditText, &Hook_ItemNotifyEditText, &ItemNotifyEditText_original);
			});
		if (g_cfg.store_shoulder_pets_on_logout && !logout_net_cleanup)
			Log::GetLog()->warn("LogoutVaults: shoulder pets may detach before game-mode logout without the controller cleanup hook");
		// World saves also commit ordinary logout journals. Travel staging owns only its terminal and arrival hooks.
		g_save_hook_installed = InstallOptionalHooks("world save", [] {
			return InstallHook(kHookSave, &Hook_AShooterGameMode_SaveWorld, &AShooterGameMode_SaveWorld_original);
		});
		g_travel_hooks = InstallOptionalHooks("travel staging", [] {
			return InstallHook(kHookTravelOpen, &Hook_TravelInventoryOpen, &TravelInventoryOpen_original) &&
				InstallHook(kHookTravelClose, &Hook_TravelInventoryClose, &TravelInventoryClose_original) &&
				InstallHook(kHookTravelArrival, &Hook_TravelDownloadComplete, &TravelDownloadComplete_original);
		});
		g_travel_upload_installed = InstallOptionalHooks("travel upload", [] {
			return InstallHook(kHookTravelUpload, &Hook_TravelUploadRequest, &TravelUploadRequest_original);
		});
		if (g_cfg.travel_save_on_arrival && (!g_save_hook_installed || !g_travel_upload_installed))
			Log::GetLog()->warn("LogoutVaults: travel save hooks incomplete, source saves will not be triggered");
		// Death storage and respawn restoration also run outside bosses.
		const bool death = InstallOptionalHooks("death recovery", [] {
			return InstallHook(kHookBossDeath, &Hook_BossDeath, &BossDeath_original);
		});
		const bool respawn = InstallOptionalHooks("respawn recovery", [] {
			return InstallHook(kHookBossRespawn, &Hook_BossRespawn, &BossRespawn_original);
		});
		g_mission_hooks = g_cfg.travel_prepare_pets && g_cfg.store_on_ascension && death && respawn &&
			InstallOptionalHooks("mission pet hold", [] {
				return InstallHook(kHookMissionAddPlayer, &Hook_MissionAddPlayer, &MissionAddPlayer_original) &&
					InstallHook(kHookMissionTeleport, &Hook_MissionTeleport, &MissionTeleport_original) &&
					InstallHook(kHookMissionReverseTeleport, &Hook_MissionReverseTeleport, &MissionReverseTeleport_original);
			});
		g_boss_hooks = death && respawn && InstallOptionalHooks("boss activation and teleport", [] {
			return InstallHook(kHookBossCraft, &Hook_BossCraft, &BossCraft_original) &&
				InstallHook(kHookBossTeleport, &Hook_BossPlayerTeleport, &BossPlayerTeleport_original);
		});
		// Either result callback can settle a regular boss hold. Tek Cave requires both upload paths and results.
		const bool ascension_data_result = g_cfg.store_on_ascension && InstallOptionalHooks("ascension data result", [] {
			return InstallHook(kHookAscensionDataUploadResult, &Hook_AscensionDataUploadResult, &AscensionDataUploadResult_original);
		});
		const bool ascension_items_result = g_cfg.store_on_ascension && InstallOptionalHooks("ascension items result", [] {
			return InstallHook(kHookAscensionItemsUploadResult, &Hook_AscensionItemsUploadResult, &AscensionItemsUploadResult_original);
		});
		g_tek_cave_upload_hooks = upload_data && g_travel_upload_installed && ascension_data_result && ascension_items_result;
		if (g_cfg.travel_prepare_pets && !g_boss_hooks)
			Log::GetLog()->warn("LogoutVaults: pet preparation requires all four boss lifecycle hooks");
	}

	void ResetHookFlags()
	{
		g_travel_prompt_installed = false;
		g_save_hook_installed = false;
		g_travel_hooks = false;
		g_travel_upload_installed = false;
		g_boss_hooks = false;
		g_mission_hooks = false;
		g_tek_cave_upload_hooks = false;
	}

	void UnregisterRuntimeCommands()
	{
		UnregisterChatCommands();
		g_registrations->runtime.clear();
	}

	bool Start()
	{
		try
		{
			RemoveInstalledHooks();
			InstallHooks();
			auto& runtime = g_registrations->runtime;
			for (const wchar_t* c : kCommands)
			{
				runtime.push_back(PluginGuards::RconCommand(c, &OnRcon));
				runtime.push_back(PluginGuards::ConsoleCommand(c, &OnConsole));
			}
			RegisterChatCommands();
			g_world_ready = false;
			g_travel_schema_ready = false;
			g_recovered = false;
			g_tick = 0;
			runtime.push_back(PluginGuards::TimerCallback(L"LogoutVaults_Tick", &Tick));
			runtime.push_back(PluginGuards::TickCallback(L"LogoutVaults_Restore", &TickRestore));
			g_alive = true;
			return true;
		}
		catch (const std::exception& e) { Log::GetLog()->error("LogoutVaults: startup failed: {}", e.what()); }
		catch (...) { Log::GetLog()->error("LogoutVaults: startup failed"); }
		g_alive = false;
		ResetHookFlags();
		RemoveInstalledHooks();
		UnregisterRuntimeCommands();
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
		if (db_changed || next.travel_save_on_arrival != g_cfg.travel_save_on_arrival)
			ResetTravelSaveTracking();
		UnregisterChatCommands();
		g_cfg = std::move(next);
		if (g_world_ready)
			ResolveBossBlueprints();
		RegisterChatCommands();
		if (db_changed)
		{
			g_admin_db.reset();
			if (g_world_ready && g_worker)
			{
				g_travel_schema_ready = false;
				g_recovered = false;
				g_worker->Stop();
				g_worker = std::make_unique<DbWorker>(ToDbConfig(g_cfg.db));
				g_worker->Start();
				PostSchemaAndRecovery();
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

	// Engine functions for item serialization, looked up first, before anything is registered: a name
	// missing from the offsets cache is handled by AsaApi (skip or stop, see ItemCodec.h).
	Codec::ResolveAtLoad();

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
	g_alive = false;
	ResetHookFlags();
	g_registrations.reset(); // removes every hook, command and callback
	g_boss_defeats.clear();
	g_travel_prompts.clear();

	// DbWorker's destructor drains and joins. The DLL must stay loaded until every queued job and the
	// worker thread have exited. Pending restores keep their leases until expiry.
	g_worker.reset();
	g_queue.Clear();
	g_admin_db.reset();
	g_unstored.clear();
	g_players.clear();
	g_disallowed_pet_vaults.clear();
	g_arrivals.clear();
	g_settling_pets.clear();
	g_companion_recovery.clear();
	g_disconnect_pets.clear();
	g_recent_shoulder_clears.clear();
	g_travel_stages.clear();
	g_boss_attempts.clear();
	g_tek_cave_members.clear();
	g_tek_cave_seen.clear();
	g_tek_cave_manager = FWeakObjectPtr{};
	g_tek_cave_generation = 0;
	g_tek_cave_door_closed = false;
	g_boss_held_journals.clear();
	g_boss_release_requested.clear();
	g_travel_acks.clear();
}
