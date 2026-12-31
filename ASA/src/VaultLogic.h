#pragma once
// LogoutVaults game-free logic: settings, item classification, restore order, blob header and the
// tagged-property scanner used for admin listings, journal files, import classification and message
// formatting. No game, server API or Windows code here (only the json.hpp that ships with AsaApi and
// AseApi), so it compiles and is unit-tested on any machine.

#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace LogoutVaults
{
	// -----------------------------------------------------------------------------------------
	// Text helpers
	// -----------------------------------------------------------------------------------------

	inline std::string Lower(std::string s)
	{
		for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return s;
	}

	inline std::string Trim(const std::string& s)
	{
		size_t b = 0, e = s.size();
		while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
		while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
		return s.substr(b, e - b);
	}

	// Canonicalize Unreal's asset and generated-class reference forms without dropping the package path.
	inline std::string TravelBlueprintPath(std::string path)
	{
		path = Trim(path);
		if (const auto quote = path.find('\''); quote != std::string::npos)
		{
			if (path.back() != '\'' || quote == path.size() - 1) return {};
			path = path.substr(quote + 1, path.size() - quote - 2);
		}
		else if (const auto space = path.find(' '); space != std::string::npos)
		{
			if (path.substr(0, space) != "BlueprintGeneratedClass") return {};
			path = path.substr(space + 1);
		}
		if (path.empty() || path.front() != '/' || path.find_first_of(" *?\\\t\r\n'") != std::string::npos)
			return {};
		const auto slash = path.rfind('/');
		if (slash == 0 || slash == path.size() - 1)
			return {};
		auto dot = path.rfind('.');
		if (dot == std::string::npos)
		{
			dot = path.size();
			path += "." + path.substr(slash + 1);
		}
		if (dot <= slash + 1 || dot == path.size() - 1) return {};
		path = Lower(path);
		if (path.ends_with("_c")) path.resize(path.size() - 2);
		return path.size() > dot + 1 ? path : std::string{};
	}

	using TravelSaveTime = std::chrono::steady_clock::time_point;

	inline bool TravelSaveBatchReady(TravelSaveTime now, std::optional<TravelSaveTime> first_claim,
		std::optional<TravelSaveTime> last_attempt)
	{
		return first_claim && now - *first_claim >= std::chrono::seconds(2) &&
			(!last_attempt || now - *last_attempt >= std::chrono::seconds(30));
	}

	inline bool ConfirmedTravelSave(int expected_start, int observed_start, int completed_before, int completed_after,
		std::uint64_t write_before, std::uint64_t write_after)
	{
		return observed_start == expected_start && completed_after > completed_before &&
			write_before != 0 && write_after > write_before;
	}

	inline int TravelRecheckSeconds(bool expedite, bool waiting_for_travel_save, int normal_interval)
	{
		return expedite && waiting_for_travel_save ? 2 : normal_interval;
	}

	inline std::vector<std::string> Words(const std::string& text)
	{
		std::vector<std::string> out;
		std::string cur;
		for (char c : text)
		{
			if (std::isspace(static_cast<unsigned char>(c))) { if (!cur.empty()) out.push_back(cur); cur.clear(); }
			else cur.push_back(c);
		}
		if (!cur.empty()) out.push_back(cur);
		return out;
	}

	// UTF-8 <-> UTF-16 (wchar_t on Windows). Invalid input bytes become U+FFFD.
	inline std::wstring Utf8ToWide(const std::string& in)
	{
		std::wstring out;
		size_t i = 0;
		while (i < in.size())
		{
			const unsigned char c = static_cast<unsigned char>(in[i]);
			uint32_t cp = 0xFFFD;
			size_t n = 1;
			if (c < 0x80) cp = c;
			else if ((c >> 5) == 0x6 && i + 1 < in.size()) { cp = ((c & 0x1F) << 6) | (in[i + 1] & 0x3F); n = 2; }
			else if ((c >> 4) == 0xE && i + 2 < in.size()) { cp = ((c & 0x0F) << 12) | ((in[i + 1] & 0x3F) << 6) | (in[i + 2] & 0x3F); n = 3; }
			else if ((c >> 3) == 0x1E && i + 3 < in.size()) { cp = ((c & 0x07) << 18) | ((in[i + 1] & 0x3F) << 12) | ((in[i + 2] & 0x3F) << 6) | (in[i + 3] & 0x3F); n = 4; }
			i += n;
			if (sizeof(wchar_t) == 2 && cp > 0xFFFF)
			{
				cp -= 0x10000;
				out.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
				out.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
			}
			else
				out.push_back(static_cast<wchar_t>(cp));
		}
		return out;
	}

	inline std::string WideToUtf8(const std::wstring& in)
	{
		std::string out;
		for (size_t i = 0; i < in.size(); ++i)
		{
			uint32_t cp = static_cast<uint32_t>(in[i]);
			if (sizeof(wchar_t) == 2 && cp >= 0xD800 && cp <= 0xDBFF && i + 1 < in.size())
			{
				const uint32_t lo = static_cast<uint32_t>(in[i + 1]);
				if (lo >= 0xDC00 && lo <= 0xDFFF) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); ++i; }
			}
			if (cp < 0x80) out.push_back(static_cast<char>(cp));
			else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
			else if (cp < 0x10000) { out.push_back(static_cast<char>(0xE0 | (cp >> 12))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
			else { out.push_back(static_cast<char>(0xF0 | (cp >> 18))); out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
		}
		return out;
	}

	inline std::string HexEncode(const std::string& bytes)
	{
		static const char* digits = "0123456789abcdef";
		std::string out;
		out.reserve(bytes.size() * 2);
		for (unsigned char b : bytes) { out.push_back(digits[b >> 4]); out.push_back(digits[b & 0xF]); }
		return out;
	}

	inline std::optional<std::string> HexDecode(const std::string& hex)
	{
		if (hex.size() % 2 != 0)
			return std::nullopt;
		auto val = [](char c) -> int
		{
			if (c >= '0' && c <= '9') return c - '0';
			if (c >= 'a' && c <= 'f') return c - 'a' + 10;
			if (c >= 'A' && c <= 'F') return c - 'A' + 10;
			return -1;
		};
		std::string out;
		out.reserve(hex.size() / 2);
		for (size_t i = 0; i < hex.size(); i += 2)
		{
			const int hi = val(hex[i]), lo = val(hex[i + 1]);
			if (hi < 0 || lo < 0)
				return std::nullopt;
			out.push_back(static_cast<char>((hi << 4) | lo));
		}
		return out;
	}

	// Replaces {name} placeholders. Unknown placeholders are left as they are.
	inline std::string Format(std::string text, const std::map<std::string, std::string>& values)
	{
		for (const auto& [key, value] : values)
		{
			const std::string token = "{" + key + "}";
			for (size_t pos = text.find(token); pos != std::string::npos; pos = text.find(token, pos + value.size()))
				text.replace(pos, token.size(), value);
		}
		return text;
	}

	// -----------------------------------------------------------------------------------------
	// Player keys
	// -----------------------------------------------------------------------------------------

	// ASA: EOS product user id, 32 hex digits (stored lower case).
	inline bool IsEosId(const std::string& key)
	{
		if (key.size() != 32) return false;
		return std::all_of(key.begin(), key.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
	}

	// ASE: SteamID64, 17 decimal digits starting with 7656.
	inline bool IsSteamId(const std::string& key)
	{
		if (key.size() != 17 || key.rfind("7656", 0) != 0) return false;
		return std::all_of(key.begin(), key.end(), [](char c) { return c >= '0' && c <= '9'; });
	}

	// -----------------------------------------------------------------------------------------
	// Settings
	// -----------------------------------------------------------------------------------------

	struct DbSettings
	{
		std::string host = "127.0.0.1";
		unsigned int port = 3306;
		std::string user;
		std::string password;
		std::string database = "logoutvaults";
		bool ssl = false;
	};

	struct ImportSettings
	{
		std::string database;                 // database of the vault tables to import (same MariaDB server), empty = import disabled
		std::string vault_table;
		std::string item_table;
	};

	struct Messages
	{
		std::string sender = "[LogoutVaults]";
		std::string restored = "Returned {items} item(s) from your logout vault.";
		std::string partial = "{failed} item(s) could not be returned yet: {reason}. They stay in your vault; use {command} or rejoin to try again.";
		std::string waiting_for_save = "Your items from {map} are still being saved. They will be returned within a few minutes.";
		std::string blocked_here = "This map does not accept transfers from other maps. Your stored items from {map} are safe and return when you join a map that does.";
		std::string nothing_waiting = "No items are waiting in your logout vault.";
		std::string busy = "Your vault is being returned on another server or is busy. Try again in a minute.";
		std::string unavailable = "The vault service is not available right now. Items waiting in it are safe and are returned once it is back.";
	};

	// Death recovery: at death, the item categories a player's permission
	// groups allow are vaulted instead of left on the corpse, and returned when the player respawns.
	struct DeathSettings
	{
		bool enabled = false;
		std::vector<std::string> equipped_groups{ "Default" };   // equipped armor
		std::vector<std::string> hotbar_groups{ "Default" };     // hotbar slots
		std::vector<std::string> inventory_groups;               // everything else carried
		std::vector<std::string> shoulder_pet_groups;            // shoulder pets podded at death, back on the shoulders after respawn
		std::vector<std::string> excluded;                       // never saved at death (stays on the corpse)
		int cooldown_seconds = 30;                               // no new save this soon after the last one
		bool void_keeps_everything = true;                       // ASA, Dragontopia: a death over the void keeps all categories and shoulder pets

		// Whether some death can keep shoulder pets, so pets the game takes off the shoulder are worth remembering.
		bool KeepsShoulderPets() const { return enabled && (void_keeps_everything || !shoulder_pet_groups.empty()); }
	};

	enum class CompanionRecovery { Disabled, VeilwynOnly, SupportedCompanions };

	struct Settings
	{
		DbSettings db;
		ImportSettings import;
		std::string server_name;              // required, unique per map in the cluster
		std::string save_file;                // this map's .ark save file; empty = found under Saved\SavedArks
		bool store_on_logout = true;
		bool store_on_shutdown = false;       // see README: only safe if the shutdown saves after players are logged out
		bool store_shoulder_pets_on_logout = false;
		// Ascension: the game force-uploads the character to ARK data (inventory and shoulder pets are lost). Everything
		// is stored just before that upload and returned when the downloaded character spawns, on any map.
		bool store_on_ascension = false;
		std::string travel_structure_blueprint; // exact actor class reference, empty disables staging
		bool travel_save_on_arrival = false;
		bool travel_upload_all = false;       // vault the whole inventory when the player confirms travel
		std::vector<std::string> travel_drop_to_bag; // dropped on the ground at the terminal when travelling (junk)
		std::vector<std::string> travel_discard;     // removed when travelling, never dropped: items the game re-grants
		int travel_drop_bag_seconds = 900;            // lifetime of the bag the travel junk is dropped in
		bool travel_drop_unlevelled_chibis = false;  // also drop chibi skins that never earned XP
		// Travel prompt: at any stock travel terminal, a player carrying items the client will not transfer is
		// asked (stock "Transfer Survivor" Accept/Cancel dialog, explained first); Accept stages those items.
		bool travel_prompt = false;
		std::string travel_prompt_text = "You are carrying items that cannot transfer (Element, trophies, ...). On the next prompt: ACCEPT packs them to travel with you, CANCEL keeps them on you.";
		int travel_prompt_reask_seconds = 30;   // no new prompt at the same terminal this soon after the last one
		std::string travel_prompt_command = "/travel"; // shows the prompt again at an open travel terminal
		// AsaApiUtils notification spot: the mod has TopLeft / TopCenter / TopRight containers only (0/1/2).
		std::string travel_prompt_position = "Right";
		double travel_prompt_scale = 1.0;
		double travel_prompt_seconds = 12.0;
		double travel_prompt_delay_seconds = 3.0; // explanation first, stock prompt this much later
		// Chibi naming: the chibi BP asks for a name on every non-save equip while the name is empty, so each
		// transfer / vault return of an unnamed chibi pops the dialog. Suppress it and name via chat instead.
		bool chibi_suppress_name_prompt = false;
		std::string chibi_name_command = "/chibiname";
		int chibi_name_max_length = 24;
		bool travel_prepare_pets = false;
		CompanionRecovery travel_companion_recovery = CompanionRecovery::Disabled;
		bool travel_pet_trace_only = false;
		bool vault_skins = false;             // skins and cosmetics: the game gives unlocked ones back at login, so vaulting them duplicates them
		// Real gear the game counts as a cosmetic because of its accessory slot, and does not give back: vaulted like armor.
		std::vector<std::string> accessory_gear{ "PrimalItemArmor_Tek_SulfurJetpack" };
		std::string required_permission;      // empty = everyone is vaulted
		std::vector<std::string> blocked;     // never vaulted, stays on the character
		std::vector<std::string> initial;     // starter items, not vaulted
		DeathSettings death;
		int restored_retention_days = 7;      // restored vaults are purged after this many days (0 = keep)
		int open_vault_max_age_days = 0;      // open vaults older than this expire (0 = never)
		int lease_seconds = 120;
		int restore_delay_seconds = 5;        // after the character is ready
		int recheck_seconds = 60;             // look again for vaults of online players that had none
		int max_items_per_tick = 25;
		double restore_budget_ms = 8.0;        // game-thread time per frame for returning items (at least one item)
		double slow_ms = 50.0;                // warn when one store or one restore tick takes longer on the game thread
		bool verbose_travel_logging = false;
		std::string vault_command = "/vault";
		Messages messages;
		std::vector<std::string> warnings;
	};

	namespace detail
	{
		template <typename T>
		inline void Read(const nlohmann::json& j, const char* key, T& out, std::vector<std::string>& warnings, const std::string& where)
		{
			if (!j.is_object() || !j.contains(key)) return;
			try { out = j.at(key).get<T>(); }
			catch (...) { warnings.push_back(where + key + " has the wrong type, default used"); }
		}

		inline void ReadList(const nlohmann::json& j, const char* key, std::vector<std::string>& out, std::vector<std::string>& warnings)
		{
			if (!j.contains(key)) return;
			if (!j.at(key).is_array()) { warnings.push_back(std::string(key) + " must be a list of strings"); return; }
			out.clear();
			for (const auto& v : j.at(key))
			{
				if (v.is_string() && !Trim(v.get<std::string>()).empty()) out.push_back(Trim(v.get<std::string>()));
				else warnings.push_back(std::string(key) + " contains an entry that is not a text, skipped");
			}
		}
	}

	inline Settings ParseSettings(const nlohmann::json& j)
	{
		Settings s;
		auto& w = s.warnings;
		if (!j.is_object()) { w.push_back("config.json is not an object"); return s; }

		if (j.contains("Database"))
		{
			const auto& d = j.at("Database");
			detail::Read(d, "Host", s.db.host, w, "Database.");
			detail::Read(d, "Port", s.db.port, w, "Database.");
			detail::Read(d, "User", s.db.user, w, "Database.");
			detail::Read(d, "Password", s.db.password, w, "Database.");
			detail::Read(d, "Name", s.db.database, w, "Database.");
			detail::Read(d, "Ssl", s.db.ssl, w, "Database.");
		}
		if (j.contains("Import"))
		{
			const auto& im = j.at("Import");
			detail::Read(im, "Database", s.import.database, w, "Import.");
			detail::Read(im, "VaultTable", s.import.vault_table, w, "Import.");
			detail::Read(im, "ItemTable", s.import.item_table, w, "Import.");
		}
		detail::Read(j, "ServerName", s.server_name, w, "");
		detail::Read(j, "SaveFile", s.save_file, w, "");
		detail::Read(j, "StoreOnLogout", s.store_on_logout, w, "");
		detail::Read(j, "StoreOnShutdown", s.store_on_shutdown, w, "");
		detail::Read(j, "StoreShoulderPetsOnLogout", s.store_shoulder_pets_on_logout, w, "");
		detail::Read(j, "StoreOnAscension", s.store_on_ascension, w, "");
		detail::Read(j, "TravelStructureBlueprint", s.travel_structure_blueprint, w, "");
		detail::Read(j, "TravelSaveOnArrival", s.travel_save_on_arrival, w, "");
		detail::Read(j, "TravelUploadAll", s.travel_upload_all, w, "");
		detail::ReadList(j, "TravelDropToBag", s.travel_drop_to_bag, w);
		detail::ReadList(j, "TravelDiscard", s.travel_discard, w);
		detail::Read(j, "TravelDropBagSeconds", s.travel_drop_bag_seconds, w, "");
		detail::Read(j, "TravelDropUnlevelledChibis", s.travel_drop_unlevelled_chibis, w, "");
		if (j.contains("TravelPrompt") && j.at("TravelPrompt").is_object())
		{
			const auto& tp = j.at("TravelPrompt");
			detail::Read(tp, "Enabled", s.travel_prompt, w, "TravelPrompt.");
			detail::Read(tp, "Text", s.travel_prompt_text, w, "TravelPrompt.");
			detail::Read(tp, "ReaskSeconds", s.travel_prompt_reask_seconds, w, "TravelPrompt.");
			detail::Read(tp, "Command", s.travel_prompt_command, w, "TravelPrompt.");
			detail::Read(tp, "NotificationPosition", s.travel_prompt_position, w, "TravelPrompt.");
			detail::Read(tp, "NotificationScale", s.travel_prompt_scale, w, "TravelPrompt.");
			detail::Read(tp, "NotificationSeconds", s.travel_prompt_seconds, w, "TravelPrompt.");
			detail::Read(tp, "PromptDelaySeconds", s.travel_prompt_delay_seconds, w, "TravelPrompt.");
		}
		if (j.contains("ChibiNaming") && j.at("ChibiNaming").is_object())
		{
			const auto& cn = j.at("ChibiNaming");
			detail::Read(cn, "SuppressNamePrompt", s.chibi_suppress_name_prompt, w, "ChibiNaming.");
			detail::Read(cn, "Command", s.chibi_name_command, w, "ChibiNaming.");
			detail::Read(cn, "MaxLength", s.chibi_name_max_length, w, "ChibiNaming.");
		}
		detail::Read(j, "TravelPreparePets", s.travel_prepare_pets, w, "");
		bool recover_companions = false;
		if (j.contains("TravelRecoverIncapacitatedCompanions"))
		{
			detail::Read(j, "TravelRecoverIncapacitatedCompanions", recover_companions, w, "");
			if (recover_companions)
				s.travel_companion_recovery = CompanionRecovery::SupportedCompanions;
		}
		else
		{
			detail::Read(j, "TravelRecoverIncapacitatedVeilwyn", recover_companions, w, "");
			if (recover_companions)
				s.travel_companion_recovery = CompanionRecovery::VeilwynOnly;
		}
		detail::Read(j, "VaultSkins", s.vault_skins, w, "");
		detail::ReadList(j, "AccessoryGearToKeep", s.accessory_gear, w);
		detail::Read(j, "RequiredPermission", s.required_permission, w, "");
		detail::ReadList(j, "Blocked", s.blocked, w);
		detail::ReadList(j, "Initial", s.initial, w);
		if (j.contains("DeathRecovery"))
		{
			const auto& d = j.at("DeathRecovery");
			if (!d.is_object()) w.push_back("DeathRecovery must be an object, death recovery stays off");
			else
			{
				detail::Read(d, "Enabled", s.death.enabled, w, "DeathRecovery.");
				detail::ReadList(d, "EquippedGroups", s.death.equipped_groups, w);
				detail::ReadList(d, "HotbarGroups", s.death.hotbar_groups, w);
				detail::ReadList(d, "InventoryGroups", s.death.inventory_groups, w);
				detail::ReadList(d, "ShoulderPetGroups", s.death.shoulder_pet_groups, w);
				detail::ReadList(d, "Excluded", s.death.excluded, w);
				detail::Read(d, "CooldownSeconds", s.death.cooldown_seconds, w, "DeathRecovery.");
				detail::Read(d, "VoidKeepsEverything", s.death.void_keeps_everything, w, "DeathRecovery.");
			}
		}
		detail::Read(j, "RestoredRetentionDays", s.restored_retention_days, w, "");
		detail::Read(j, "OpenVaultMaxAgeDays", s.open_vault_max_age_days, w, "");
		detail::Read(j, "LeaseSeconds", s.lease_seconds, w, "");
		detail::Read(j, "RestoreDelaySeconds", s.restore_delay_seconds, w, "");
		detail::Read(j, "RecheckSeconds", s.recheck_seconds, w, "");
		detail::Read(j, "MaxItemsPerTick", s.max_items_per_tick, w, "");
		detail::Read(j, "RestoreBudgetMs", s.restore_budget_ms, w, "");
		detail::Read(j, "VaultCommand", s.vault_command, w, "");
		if (j.contains("Diagnostics"))
		{
			const auto& diagnostics = j.at("Diagnostics");
			detail::Read(diagnostics, "SlowMs", s.slow_ms, w, "Diagnostics.");
			detail::Read(diagnostics, "TravelPetTraceOnly", s.travel_pet_trace_only, w, "Diagnostics.");
			detail::Read(diagnostics, "VerboseTravelLogging", s.verbose_travel_logging, w, "Diagnostics.");
		}
		if (j.contains("Messages"))
		{
			const auto& m = j.at("Messages");
			detail::Read(m, "Sender", s.messages.sender, w, "Messages.");
			detail::Read(m, "Restored", s.messages.restored, w, "Messages.");
			detail::Read(m, "Partial", s.messages.partial, w, "Messages.");
			detail::Read(m, "WaitingForSave", s.messages.waiting_for_save, w, "Messages.");
			detail::Read(m, "BlockedHere", s.messages.blocked_here, w, "Messages.");
			detail::Read(m, "NothingWaiting", s.messages.nothing_waiting, w, "Messages.");
			detail::Read(m, "Busy", s.messages.busy, w, "Messages.");
			detail::Read(m, "Unavailable", s.messages.unavailable, w, "Messages.");
		}

		s.server_name = Trim(s.server_name);
		if (!Trim(s.travel_structure_blueprint).empty())
		{
			s.travel_structure_blueprint = TravelBlueprintPath(s.travel_structure_blueprint);
			if (s.travel_structure_blueprint.empty())
				w.push_back("TravelStructureBlueprint must be a full Blueprint asset path, travel staging is disabled");
		}
		else
			s.travel_structure_blueprint.clear();
		if (s.server_name.empty())
			w.push_back("ServerName is empty: set a unique name per map (the map name is used until then)");
		if (s.server_name.size() > 64) { s.server_name.resize(64); w.push_back("ServerName longer than 64 characters, cut"); }
		auto clamp = [&](int& v, int lo, int hi, const char* name)
		{
			if (v < lo || v > hi) { w.push_back(std::string(name) + " out of range (" + std::to_string(lo) + "-" + std::to_string(hi) + "), clamped"); v = (std::max)(lo, (std::min)(hi, v)); }
		};
		clamp(s.restored_retention_days, 0, 3650, "RestoredRetentionDays");
		clamp(s.open_vault_max_age_days, 0, 3650, "OpenVaultMaxAgeDays");
		clamp(s.lease_seconds, 30, 3600, "LeaseSeconds");
		clamp(s.restore_delay_seconds, 0, 120, "RestoreDelaySeconds");
		clamp(s.recheck_seconds, 10, 3600, "RecheckSeconds");
		clamp(s.max_items_per_tick, 1, 500, "MaxItemsPerTick");
		clamp(s.death.cooldown_seconds, 0, 3600, "DeathRecovery.CooldownSeconds");
		clamp(s.travel_prompt_reask_seconds, 0, 3600, "TravelPrompt.ReaskSeconds");
		clamp(s.chibi_name_max_length, 1, 64, "ChibiNaming.MaxLength");
		clamp(s.travel_drop_bag_seconds, 60, 86400, "TravelDropBagSeconds");
		if (s.travel_prompt_scale < 0.5 || s.travel_prompt_scale > 3.0) { w.push_back("TravelPrompt.NotificationScale out of range (0.5-3), clamped"); s.travel_prompt_scale = (std::max)(0.5, (std::min)(3.0, s.travel_prompt_scale)); }
		if (s.travel_prompt_delay_seconds < 0.0 || s.travel_prompt_delay_seconds > 15.0) { w.push_back("TravelPrompt.PromptDelaySeconds out of range (0-15), clamped"); s.travel_prompt_delay_seconds = (std::max)(0.0, (std::min)(15.0, s.travel_prompt_delay_seconds)); }
		if (s.travel_prompt_seconds < 2.0 || s.travel_prompt_seconds > 60.0) { w.push_back("TravelPrompt.NotificationSeconds out of range (2-60), clamped"); s.travel_prompt_seconds = (std::max)(2.0, (std::min)(60.0, s.travel_prompt_seconds)); }
		if (s.travel_prompt_position != "Left" && s.travel_prompt_position != "Center" && s.travel_prompt_position != "Right")
		{
			w.push_back("TravelPrompt.NotificationPosition must be Left, Center or Right; using Right");
			s.travel_prompt_position = "Right";
		}
		if (s.restore_budget_ms < 1.0 || s.restore_budget_ms > 100.0) { w.push_back("RestoreBudgetMs out of range (1-100), clamped"); s.restore_budget_ms = (std::max)(1.0, (std::min)(100.0, s.restore_budget_ms)); }
		if (s.slow_ms < 0.1 || s.slow_ms > 10000.0) { w.push_back("Diagnostics.SlowMs out of range (0.1-10000), clamped"); s.slow_ms = (std::max)(0.1, (std::min)(10000.0, s.slow_ms)); }
		if (!s.vault_command.empty() && s.vault_command[0] != '/')
			s.vault_command = "/" + s.vault_command;
		if (s.store_on_shutdown)
			w.push_back("StoreOnShutdown is on: only safe if the server saves the world after players are logged out (see README)");
		return s;
	}

	// -----------------------------------------------------------------------------------------
	// Item classes and slots
	// -----------------------------------------------------------------------------------------

	// "BlueprintGeneratedClass /Game/X/PrimalItem_Foo.PrimalItem_Foo_C", "Blueprint'/Game/X/PrimalItem_Foo.PrimalItem_Foo'",
	// "/Game/X/PrimalItem_Foo.PrimalItem_Foo_C" and "PrimalItem_Foo_C_2144740940" (object name) -> "PrimalItem_Foo".
	inline std::string ShortClassName(std::string path)
	{
		path = Trim(path);
		if (!path.empty() && path.back() == '\'') path.pop_back();
		size_t cut = path.find_last_of("./' ");
		if (cut != std::string::npos) path = path.substr(cut + 1);
		// Object instance name: Name_C_<digits>
		const size_t inst = path.rfind("_C_");
		if (inst != std::string::npos && inst + 3 < path.size() &&
			std::all_of(path.begin() + static_cast<long>(inst + 3), path.end(), [](char c) { return c >= '0' && c <= '9'; }))
			path.resize(inst);
		if (path.size() > 2 && path.compare(path.size() - 2, 2, "_C") == 0)
			path.resize(path.size() - 2);
		return path;
	}

	// A list entry matches when it appears in the short class name, case ignored ("BeeHive" matches
	// PrimalItemStructure_BeeHive and BeeHive_CS).
	// An entry matches when it appears in the class name. An entry containing '/' is a content path instead and is
	// matched against the full blueprint path (e.g. "/Game/Packs/AAA/" = every class in that folder).
	// Dragontopia's void detector buff, and the floating bags a death there leaves. Those are supply crates with
	// their own short decay: the death cache lifetime doesn't apply to them, and the map doesn't save them.
	inline bool IsVoidBuffClass(const std::string& cls)
	{
		return Lower(ShortClassName(cls)).starts_with("buff_voiddetected");
	}
	inline bool IsVoidBagClass(const std::string& cls)
	{
		const std::string name = Lower(ShortClassName(cls));
		return name.starts_with("inventorydrop_balloon") || name.starts_with("deathitemcache_balloon");
	}

	inline bool MatchesList(const std::string& class_path, const std::vector<std::string>& list)
	{
		const std::string name = Lower(ShortClassName(class_path));
		const std::string path = Lower(class_path);
		for (const auto& entry : list)
		{
			if (entry.empty()) continue;
			const std::string needle = Lower(entry);
			if ((needle.find('/') != std::string::npos ? path : name).find(needle) != std::string::npos)
				return true;
		}
		return false;
	}

	// The stock cryopod's answer when the map doesn't allow the creature's class (seen on Aberration, 2026-12-30).
	inline bool IsClassDisallowed(const std::string& reason)
	{
		return Lower(reason).find("disallowed") != std::string::npos;
	}

	constexpr int kSlotInventory = -1;
	constexpr int kSlotEquipped = 99;
	constexpr int kHotbarSlots = 10;

	inline int SlotCode(bool equipped, int hotbar_index)
	{
		if (equipped) return kSlotEquipped;
		if (hotbar_index >= 0 && hotbar_index < kHotbarSlots) return hotbar_index;
		return kSlotInventory;
	}

	inline const char* SlotName(int slot)
	{
		if (slot == kSlotEquipped) return "equipped";
		if (slot >= 0 && slot < kHotbarSlots) return "hotbar";
		return "inventory";
	}

	// -----------------------------------------------------------------------------------------
	// Restore order
	// -----------------------------------------------------------------------------------------

	enum class PetAttachment { Companion = 1, PrimaryShoulder, SecondaryShoulder };

	inline bool BossPetReadyToRestore(bool entered, bool ready_survivor, bool outside, bool returned_home,
		bool died_in_arena, bool respawned)
	{
		return entered && ready_survivor && outside && (died_in_arena ? respawned : returned_home);
	}

	struct TravelPet
	{
		std::string creature_class;
		std::uint32_t id1 = 0;
		std::uint32_t id2 = 0;
		PetAttachment attachment = PetAttachment::Companion;
		long long recovering_since = 0; // UTC, when this companion ran out of health; 0 = not recovering
	};

	inline nlohmann::json TravelPetToJson(const TravelPet& pet)
	{
		nlohmann::json out{ {"Class", pet.creature_class}, {"DinoID1", pet.id1}, {"DinoID2", pet.id2},
			{"Attachment", static_cast<int>(pet.attachment)} };
		if (pet.recovering_since > 0)
			out["RecoveringSince"] = pet.recovering_since;
		return out;
	}

	inline std::optional<TravelPet> TravelPetFromJson(const nlohmann::json& in)
	{
		try
		{
			const auto& id1 = in.at("DinoID1");
			const auto& id2 = in.at("DinoID2");
			if (!id1.is_number_unsigned() || !id2.is_number_unsigned() ||
				id1.get<std::uint64_t>() > UINT32_MAX || id2.get<std::uint64_t>() > UINT32_MAX)
				return std::nullopt;
			TravelPet pet{in.at("Class").get<std::string>(), in.at("DinoID1").get<std::uint32_t>(),
				in.at("DinoID2").get<std::uint32_t>(), static_cast<PetAttachment>(in.at("Attachment").get<int>())};
			// Optional: a bad value only loses the recovery time, never the pet.
			if (const auto since = in.find("RecoveringSince"); since != in.end() && since->is_number_integer() &&
				pet.attachment == PetAttachment::Companion)
				pet.recovering_since = (std::max)(0LL, since->get<long long>());
			if (!TravelBlueprintPath(pet.creature_class).empty() && (pet.id1 || pet.id2) &&
				pet.attachment >= PetAttachment::Companion && pet.attachment <= PetAttachment::SecondaryShoulder)
				return pet;
		}
		catch (const nlohmann::json::exception&) {}
		return std::nullopt;
	}

	struct PendingItem
	{
		long long item_id = 0;
		long long vault_id = 0;
		long long vault_created = 0;
		int slot = kSlotInventory;
		std::string class_path;
		int quantity = 1;
		std::string data; // serialized item, empty = rebuild from class_path + quantity
		std::uint64_t travel_survivor_id = 0;
		std::string travel_source;
		std::string travel_journal;
		std::optional<TravelPet> pet;
	};

	inline int SlotRank(int slot)
	{
		if (slot == kSlotEquipped) return 0;
		if (slot >= 0 && slot < kHotbarSlots) return 1;
		return 2;
	}

	// Oldest vault first; inside a vault equipped items first (so they go back on), then hotbar, then the rest.
	inline void SortForRestore(std::vector<PendingItem>& items)
	{
		std::stable_sort(items.begin(), items.end(), [](const PendingItem& a, const PendingItem& b)
		{
			if (a.vault_created != b.vault_created) return a.vault_created < b.vault_created;
			if (a.vault_id != b.vault_id) return a.vault_id < b.vault_id;
			if (SlotRank(a.slot) != SlotRank(b.slot)) return SlotRank(a.slot) < SlotRank(b.slot);
			return a.item_id < b.item_id;
		});
	}

	// -----------------------------------------------------------------------------------------
	// Serialized item blobs
	// -----------------------------------------------------------------------------------------

	// Header in front of every serialized item: magic, licensee file version, UE4 file version, UE5 file
	// version of the engine that wrote it (all little-endian uint32). The reader applies these versions,
	// so rows from older engine versions keep loading. The magic says how object references are stored:
	//   kBlobMagic      0x01BEDEAD  imported rows, written with the game's save-file archive:
	//                               object = int32 kind (-1 none, 0 + int32 save-object id, 1 + "Class /Path").
	//                               ConvertSaveArchiveObjects turns them into kBlobMagicText rows before reading.
	//                               Rows written before UE 5.8 carry 0x01BEDEAD, 7, 522, 1013.
	//   kBlobMagicText  "LVT1"      rows written by this plugin: object = path string ("" for none).
	constexpr uint32_t kBlobMagic = 0x01BEDEADu;
	constexpr uint32_t kBlobMagicText = 0x3154564Cu; // "LVT1"
	constexpr uint32_t kBlobFormat = 7;
	constexpr size_t kBlobHeaderSize = 16;

	struct BlobHeader
	{
		uint32_t magic = kBlobMagic;
		uint32_t format = kBlobFormat; // licensee file version
		uint32_t ue4 = 0;
		uint32_t ue5 = 0;
	};

	inline uint32_t ReadU32(const std::string& b, size_t at)
	{
		uint32_t v = 0;
		for (int i = 3; i >= 0; --i) v = (v << 8) | static_cast<unsigned char>(b[at + static_cast<size_t>(i)]);
		return v;
	}

	inline void WriteU32(std::string& b, uint32_t v)
	{
		for (int i = 0; i < 4; ++i) b.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
	}

	inline std::optional<BlobHeader> ParseBlobHeader(const std::string& bytes)
	{
		if (bytes.size() < kBlobHeaderSize) return std::nullopt;
		BlobHeader h{ ReadU32(bytes, 0), ReadU32(bytes, 4), ReadU32(bytes, 8), ReadU32(bytes, 12) };
		if (h.magic != kBlobMagic && h.magic != kBlobMagicText) return std::nullopt;
		return h;
	}

	inline std::string MakeBlobHeader(uint32_t ue4, uint32_t ue5, uint32_t magic = kBlobMagic, uint32_t licensee = kBlobFormat)
	{
		std::string b;
		WriteU32(b, magic);
		WriteU32(b, licensee);
		WriteU32(b, ue4);
		WriteU32(b, ue5);
		return b;
	}

	// Items can name an actor of the map they were stored on, a filled cryopod its owner's body. Looking that up on
	// another map made the engine load the whole other map file, 0.3 to 1.1 s for everyone (2026-12-26), and never found
	// anything. Points such references at a package that doesn't exist, keeping the length. Those `keep` returns true for
	// (the actor is on this map) stay. Returns how many were changed.
	template <typename Keep>
	size_t BlankActorReferences(std::string& blob, Keep&& keep)
	{
		const auto printable = [&](size_t i) { const auto c = static_cast<unsigned char>(blob[i]); return c > ' ' && c < 127; };
		size_t changed = 0;
		for (size_t at = blob.find(":PersistentLevel."); at != std::string::npos; at = blob.find(":PersistentLevel.", at + 1))
		{
			size_t start = at, end = at;
			while (start > 0 && printable(start - 1)) --start;
			while (end < blob.size() && printable(end)) ++end;
			if (end - start < 2 || blob[start] != '/' || keep(blob.substr(start, end - start)))
				continue;
			blob[start + 1] = '_'; // "/_ame/Maps/...": no content folder has that name, so nothing is loaded
			++changed;
		}
		return changed;
	}

	// Walks the top-level tagged properties of a serialized item (UE5 tags with complete type names)
	// and returns the value of a StrProperty, e.g. CustomItemName ("Empty Dinoball", or the creature
	// name in a filled Dino Depot ball). Read only, for admin listings; never used to rebuild items.
	inline std::optional<std::string> FindStrProperty(const std::string& bytes, const std::string& wanted)
	{
		if (!ParseBlobHeader(bytes)) return std::nullopt;
		size_t p = kBlobHeaderSize;
		auto readI32 = [&](int32_t& out) -> bool
		{
			if (p + 4 > bytes.size()) return false;
			out = static_cast<int32_t>(ReadU32(bytes, p));
			p += 4;
			return true;
		};
		auto readName = [&](std::string& out) -> bool
		{
			int32_t n = 0;
			if (!readI32(n)) return false;
			if (n == 0) { out.clear(); return true; }
			if (n < 0 || static_cast<size_t>(n) > bytes.size() - p) return false; // UTF-16 names not expected here
			out.assign(bytes, p, static_cast<size_t>(n - 1));
			p += static_cast<size_t>(n);
			return true;
		};
		// FPropertyTypeName: name, then count of inner parameters, each a type name.
		std::function<bool(int)> skipType = [&](int depth) -> bool
		{
			if (depth > 8) return false;
			std::string name;
			int32_t count = 0;
			if (!readName(name) || !readI32(count) || count < 0 || count > 8) return false;
			for (int32_t i = 0; i < count; ++i)
				if (!skipType(depth + 1)) return false;
			return true;
		};
		for (int guard = 0; guard < 512; ++guard)
		{
			std::string name;
			if (!readName(name)) return std::nullopt;
			if (name == "None") return std::nullopt;
			const size_t type_at = p;
			std::string type;
			if (!readName(type)) return std::nullopt;
			p = type_at;
			if (!skipType(0)) return std::nullopt;
			int32_t size = 0;
			if (!readI32(size) || size < 0) return std::nullopt;
			if (p >= bytes.size()) return std::nullopt;
			const unsigned char flags = static_cast<unsigned char>(bytes[p++]);
			if (flags & 0x01) { int32_t idx = 0; if (!readI32(idx)) return std::nullopt; }
			if (static_cast<size_t>(size) > bytes.size() - p) return std::nullopt;
			if (name == wanted && type == "StrProperty")
			{
				const size_t value_at = p;
				int32_t n = 0;
				if (!readI32(n)) return std::nullopt;
				if (n == 0) return std::string();
				if (n > 0 && static_cast<size_t>(n) <= bytes.size() - p) return std::string(bytes, p, static_cast<size_t>(n - 1));
				if (n < 0 && static_cast<size_t>(-n) * 2 <= bytes.size() - p) // UTF-16
				{
					std::wstring ws;
					for (int32_t i = 0; i < -n - 1; ++i)
						ws.push_back(static_cast<wchar_t>(static_cast<unsigned char>(bytes[p + i * 2]) | (static_cast<unsigned char>(bytes[p + i * 2 + 1]) << 8)));
					return WideToUtf8(ws);
				}
				p = value_at;
				return std::nullopt;
			}
			p += static_cast<size_t>(size);
		}
		return std::nullopt;
	}


	// Rewrites an imported row (kBlobMagic) into this plugin's format (kBlobMagicText):
	// every object reference in the tagged properties - top level, inside tagged structs and in arrays -
	// becomes a path string. Names, soft references and everything else are the same in both formats and
	// are copied byte for byte; native structs (vectors, colors) are copied as they are. Save-file object
	// ids (kind 0 with an id) can't be resolved outside that save and become empty references.
	namespace detail
	{
		struct TypeName
		{
			std::string name;
			std::vector<TypeName> params;
		};

		class BlobReader
		{
		public:
			BlobReader(const std::string& b, size_t p, size_t end) : b_(b), p_(p), end_(end) {}
			const std::string& Buf() const { return b_; }
			size_t Pos() const { return p_; }
			bool AtEnd() const { return p_ == end_; }
			bool I32(int32_t& v)
			{
				if (end_ - p_ < 4) return false;
				v = static_cast<int32_t>(ReadU32(b_, p_));
				p_ += 4;
				return true;
			}
			bool U8(unsigned char& v)
			{
				if (p_ >= end_) return false;
				v = static_cast<unsigned char>(b_[p_++]);
				return true;
			}
			bool Skip(size_t n)
			{
				if (end_ - p_ < n) return false;
				p_ += n;
				return true;
			}
			// FString: int32 length (negative = UTF-16), then the characters with a terminator.
			bool Str(std::string& utf8)
			{
				int32_t n = 0;
				if (!I32(n)) return false;
				if (n == 0) { utf8.clear(); return true; }
				if (n > 0)
				{
					if (static_cast<size_t>(n) > end_ - p_) return false;
					utf8.assign(b_, p_, static_cast<size_t>(n - 1));
					p_ += static_cast<size_t>(n);
					return true;
				}
				if (n < -(1 << 24) || static_cast<size_t>(-n) * 2 > end_ - p_) return false;
				std::wstring w;
				for (int32_t i = 0; i < -n - 1; ++i)
					w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(b_[p_ + static_cast<size_t>(i) * 2]) |
						(static_cast<unsigned char>(b_[p_ + static_cast<size_t>(i) * 2 + 1]) << 8)));
				p_ += static_cast<size_t>(-n) * 2;
				utf8 = WideToUtf8(w);
				return true;
			}
			bool Type(TypeName& t, int depth = 0)
			{
				if (depth > 8) return false;
				int32_t count = 0;
				if (!Str(t.name) || !I32(count) || count < 0 || count > 8) return false;
				t.params.resize(static_cast<size_t>(count));
				for (auto& param : t.params)
					if (!Type(param, depth + 1)) return false;
				return true;
			}
		private:
			const std::string& b_;
			size_t p_, end_;
		};

		inline void PutStr(std::string& out, const std::string& s)
		{
			if (s.empty()) { WriteU32(out, 0); return; }
			if (std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
			{
				WriteU32(out, static_cast<uint32_t>(s.size() + 1));
				out += s;
				out.push_back('\0');
				return;
			}
			const std::wstring w = Utf8ToWide(s);
			WriteU32(out, static_cast<uint32_t>(-static_cast<int32_t>(w.size() + 1)));
			for (wchar_t c : w) { out.push_back(static_cast<char>(c & 0xFF)); out.push_back(static_cast<char>((c >> 8) & 0xFF)); }
			out.push_back('\0');
			out.push_back('\0');
		}

		struct ConvertStats { int converted = 0; int unresolved = 0; };

		// One object reference: kind + data in, path string out.
		inline bool ConvertObject(BlobReader& r, std::string& out, ConvertStats& stats)
		{
			int32_t kind = 0;
			if (!r.I32(kind)) return false;
			if (kind == -1) { PutStr(out, ""); return true; }
			if (kind == 0)
			{
				int32_t id = 0;
				if (!r.I32(id)) return false;
				if (id != -1) ++stats.unresolved;
				PutStr(out, "");
				return true;
			}
			if (kind == 1)
			{
				std::string full;
				if (!r.Str(full)) return false;
				const size_t space = full.find(' '); // "BlueprintGeneratedClass /Path.X_C" -> "/Path.X_C"
				PutStr(out, space == std::string::npos ? full : full.substr(space + 1));
				++stats.converted;
				return true;
			}
			return false;
		}

		bool ConvertTagged(BlobReader& r, std::string& out, ConvertStats& stats, int depth);

		inline bool ConvertValue(const std::string& b, const TypeName& type, size_t from, size_t to, std::string& out, ConvertStats& stats, int depth)
		{
			if (type.name == "ObjectProperty")
			{
				BlobReader r(b, from, to);
				return ConvertObject(r, out, stats) && r.AtEnd();
			}
			if (type.name == "StructProperty")
			{
				BlobReader r(b, from, to);
				std::string tmp;
				ConvertStats s = stats;
				if (ConvertTagged(r, tmp, s, depth + 1) && r.AtEnd()) { out += tmp; stats = s; return true; }
				out.append(b, from, to - from); // native struct (Vector, Color, ...)
				return true;
			}
			if (type.name == "ArrayProperty" && !type.params.empty())
			{
				BlobReader r(b, from, to);
				int32_t count = 0;
				if (!r.I32(count) || count < 0) return false;
				const std::string& inner = type.params[0].name;
				if (inner == "ObjectProperty" || (inner == "StructProperty" && count > 0))
				{
					std::string elems;
					ConvertStats s = stats;
					bool ok = true;
					for (int32_t i = 0; ok && i < count; ++i)
						ok = inner == "ObjectProperty" ? ConvertObject(r, elems, s) : ConvertTagged(r, elems, s, depth + 1);
					if (ok && r.AtEnd())
					{
						WriteU32(out, static_cast<uint32_t>(count));
						out += elems;
						stats = s;
						return true;
					}
					if (inner == "ObjectProperty") return false;
					// Native struct elements (colors, vectors): copied raw below.
				}
			}
			out.append(b, from, to - from); // everything else is identical in both formats
			return true;
		}

		// A tagged property list up to and including its "None" terminator.
		inline bool ConvertTagged(BlobReader& r, std::string& out, ConvertStats& stats, int depth)
		{
			if (depth > 16) return false;
			const std::string& b = r.Buf();
			for (int guard = 0; guard < 4096; ++guard)
			{
				const size_t name_at = r.Pos();
				std::string name;
				if (!r.Str(name) || name.empty()) return false;
				if (name == "None") { out.append(b, name_at, r.Pos() - name_at); return true; }
				TypeName type;
				if (!r.Type(type)) return false;
				const size_t head_end = r.Pos();
				int32_t size = 0;
				unsigned char flags = 0;
				if (!r.I32(size) || size < 0 || !r.U8(flags)) return false;
				const size_t extras_at = r.Pos();
				if ((flags & 0x01) && !r.Skip(4)) return false;  // array index
				if ((flags & 0x02) && !r.Skip(16)) return false; // property guid
				if (flags & 0x04) return false;                  // property extensions: not used by items
				const size_t value_at = r.Pos();
				if (!r.Skip(static_cast<size_t>(size))) return false;
				std::string value;
				if (!ConvertValue(b, type, value_at, value_at + static_cast<size_t>(size), value, stats, depth)) return false;
				out.append(b, name_at, head_end - name_at);
				WriteU32(out, static_cast<uint32_t>(value.size()));
				out.push_back(static_cast<char>(flags));
				out.append(b, extras_at, value_at - extras_at);
				out += value;
			}
			return false;
		}
	}

	struct ConvertResult
	{
		std::string blob;     // kBlobMagicText row, same versions as the input
		int converted = 0;    // object references rewritten
		int unresolved = 0;   // save-file object ids dropped
	};

	inline std::optional<ConvertResult> ConvertSaveArchiveObjects(const std::string& blob, std::string& error)
	{
		const auto h = ParseBlobHeader(blob);
		if (!h) { error = "not a serialized item (bad header)"; return std::nullopt; }
		if (h->magic != kBlobMagic) { error = "row is not in the save-archive format"; return std::nullopt; }
		detail::BlobReader r(blob, kBlobHeaderSize, blob.size());
		ConvertResult out;
		out.blob = MakeBlobHeader(h->ue4, h->ue5, kBlobMagicText, h->format);
		detail::ConvertStats stats;
		if (!detail::ConvertTagged(r, out.blob, stats, 0) || !r.AtEnd())
		{
			error = "row could not be converted (unexpected layout)";
			return std::nullopt;
		}
		out.converted = stats.converted;
		out.unresolved = stats.unresolved;
		return out;
	}

	// -----------------------------------------------------------------------------------------
	// Journal files (written before items leave the character, removed once the database has them)
	// -----------------------------------------------------------------------------------------

	struct JournalItem
	{
		int slot = kSlotInventory;
		std::string class_path;
		int quantity = 1;
		std::string data;
		std::optional<TravelPet> pet;
	};

	struct Journal
	{
		std::string id;          // unique, also stored as lv_vault.journal_id
		std::string player_key;
		long long created_at = 0;
		std::string server_name;
		std::string map_name;
		std::string session;     // server session that wrote it
		std::vector<JournalItem> items;
		std::uint64_t survivor_id = 0;  // the character (player data ID) the items belong to; 0 = unknown (older journals)
		std::uint64_t travel_survivor_id = 0;
		long long travel_return_at = 0;
		bool death = false;      // written by death recovery: an unsaved one rolls back like a logout journal
	};

	inline nlohmann::json JournalToJson(const Journal& j)
	{
		nlohmann::json out = { { "Version", 1 }, { "Id", j.id }, { "PlayerKey", j.player_key }, { "CreatedAt", j.created_at },
			{ "ServerName", j.server_name }, { "MapName", j.map_name }, { "Session", j.session }, { "Items", nlohmann::json::array() } };
		if (j.survivor_id)
			out["SurvivorId"] = j.survivor_id;
		if (j.travel_survivor_id)
		{
			out["TravelSurvivorId"] = j.travel_survivor_id;
			out["TravelReturnAt"] = j.travel_return_at;
		}
		if (j.death)
			out["Death"] = true;
		for (const auto& i : j.items)
		{
			nlohmann::json item = { { "Slot", i.slot }, { "Class", i.class_path }, { "Quantity", i.quantity }, { "Data", HexEncode(i.data) } };
			if (i.pet)
				item["TravelPet"] = TravelPetToJson(*i.pet);
			out["Items"].push_back(std::move(item));
		}
		return out;
	}

	inline std::optional<Journal> JournalFromJson(const nlohmann::json& in, std::string& error)
	{
		try
		{
			if (in.value("Version", 0) != 1) { error = "unknown journal version"; return std::nullopt; }
			Journal j;
			j.id = in.at("Id").get<std::string>();
			j.player_key = in.at("PlayerKey").get<std::string>();
			j.created_at = in.at("CreatedAt").get<long long>();
			j.server_name = in.value("ServerName", "");
			j.map_name = in.value("MapName", "");
			j.session = in.value("Session", "");
			j.travel_survivor_id = in.value("TravelSurvivorId", std::uint64_t{});
			j.travel_return_at = in.value("TravelReturnAt", 0LL);
			j.survivor_id = in.value("SurvivorId", j.travel_survivor_id);
			j.death = in.value("Death", false);
			if ((j.travel_survivor_id == 0) != (j.travel_return_at == 0))
			{
				error = "incomplete travel journal";
				return std::nullopt;
			}
			for (const auto& i : in.at("Items"))
			{
				JournalItem item;
				item.slot = i.at("Slot").get<int>();
				item.class_path = i.at("Class").get<std::string>();
				item.quantity = i.at("Quantity").get<int>();
				auto data = HexDecode(i.at("Data").get<std::string>());
				if (!data) { error = "bad item data"; return std::nullopt; }
				item.data = std::move(*data);
				if (i.contains("TravelPet"))
				{
					item.pet = TravelPetFromJson(i.at("TravelPet"));
					if (!item.pet || !j.travel_survivor_id || item.quantity != 1 || item.data.empty())
					{
						error = "invalid travel pet item";
						return std::nullopt;
					}
				}
				j.items.push_back(std::move(item));
			}
			if (j.id.empty() || j.player_key.empty()) { error = "missing id or player"; return std::nullopt; }
			return j;
		}
		catch (const std::exception& e)
		{
			error = e.what();
			return std::nullopt;
		}
	}

	// -----------------------------------------------------------------------------------------
	// Import from another vault table
	// -----------------------------------------------------------------------------------------

	enum class ImportAs { Skip, Open, Held };

	// vault_type 1 = logout vault, 0 = chat vault; deleted 'S' = already restored.
	// An open logout vault whose player logged out again later was skipped by a login (stranded): its
	// items may already have been replaced by an admin, so it is held for review instead of returned.
	inline ImportAs ClassifyImport(int vault_type, char deleted, bool player_logged_out_later)
	{
		if (deleted != 'N' && deleted != 'n') return ImportAs::Skip;
		if (vault_type == 1) return player_logged_out_later ? ImportAs::Held : ImportAs::Open;
		if (vault_type == 0) return ImportAs::Held;
		return ImportAs::Skip;
	}

	// Only letters, digits and underscore: database and table names are put into SQL text.
	inline bool IsSafeIdentifier(const std::string& name)
	{
		if (name.empty() || name.size() > 64) return false;
		return std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
	}

	// -----------------------------------------------------------------------------------------
	// Retention
	// -----------------------------------------------------------------------------------------

	// Unix time before which restored vaults are purged, or 0 when retention is off.
	inline long long RestoredPurgeBefore(long long now, int days) { return days > 0 ? now - static_cast<long long>(days) * 86400 : 0; }

	// Unix time before which open vaults expire, or 0 when they never expire.
	inline long long OpenExpireBefore(long long now, int days) { return days > 0 ? now - static_cast<long long>(days) * 86400 : 0; }
}
