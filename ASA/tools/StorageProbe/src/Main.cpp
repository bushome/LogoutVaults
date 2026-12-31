// Temporary, standalone ASA observer with explicit admin-only stock buff and item trials.
// Only use of the issued diagnostic item is intercepted. Remove the plugin after investigation.
#include <API/ARK/Ark.h>
#include <Logger/Logger.h>
#include <json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

class FObjectReplicator;
class FFieldNetCache;
static_assert(sizeof(FName) == 8, "The test build's RPC name lookup writes an eight-byte FName");

namespace
{
	using Json = nlohmann::json;
	using Clock = std::chrono::steady_clock;
	namespace fs = std::filesystem;
	char g_handoff_server = '\0';
	fs::path g_handoff_dir;
	std::string g_watch;
	Clock::time_point g_until{};
	std::string g_last_sample;
	std::string g_run;
	Clock::time_point g_started = Clock::now();
	std::uint64_t g_sequence = 0;
	std::uint64_t g_call = 0;
	bool g_complete = false;
	bool g_controller_trace_installed = false;
	bool g_item_trial_hook_installed = false;
	std::size_t g_picker_hooks = 0;
	std::size_t g_companion_upload_hooks = 0;
	std::atomic<DWORD> g_game_thread = 0;
	FWeakObjectPtr g_trace_target{};
	FWeakObjectPtr g_trial_buff{};
	FWeakObjectPtr g_trial_item{};
	constexpr auto kTrialBuffPath = L"/Game/PrimalEarth/CoreBlueprints/Buffs/Buff_TekArmor_Helmet.Buff_TekArmor_Helmet_C";
	constexpr auto kTrialSeedPath = L"/Game/PrimalEarth/CoreBlueprints/Items/Consumables/Seeds/PrimalItemConsumable_Seed_Test.PrimalItemConsumable_Seed_Test_C";
	constexpr auto kTrialBuffItemPath = L"/Game/PrimalEarth/CoreBlueprints/Items/Consumables/BaseBPs/PrimalItemConsumableBuff_TestBuff.PrimalItemConsumableBuff_TestBuff_C";
	constexpr auto kTrialItemName = L"Prepare Transfer";
	std::unordered_set<const UFunction*> g_traced_functions;
	std::vector<std::pair<const UClass*, FName>> g_traced_rpcs;
	std::vector<std::pair<const UPrimalItem*, bool>> g_traced_item_checks;
	bool g_wheel_query_seen = false;
	constexpr std::size_t kTraceLimit = 128;
	constexpr std::size_t kStorageHookCount = 11;
	constexpr std::size_t kPickerHookCount = 5;
	constexpr std::size_t kCompanionUploadHookCount = 4;
	struct Hook { const char* name; LPVOID detour; };
	std::vector<Hook> g_hooks;

	bool Watching() { return !g_watch.empty() && Clock::now() < g_until; }
	bool OnGameThread() { return g_game_thread.load(std::memory_order_relaxed) == GetCurrentThreadId(); }
	AShooterPlayerController* WatchedController()
	{
		if (!OnGameThread() || !Watching()) return nullptr;
		return static_cast<AShooterPlayerController*>(g_trace_target.Get());
	}
	std::string ObjectClass(UObject* object)
	{
		auto* object_class = object ? object->ClassField() : nullptr;
		return object_class ? object_class->NameField().ToString().ToString() : "";
	}
	std::string Key(AController* pc)
	{
		std::string key = pc ? AsaApi::IApiUtils::GetEOSIDFromController(pc).ToString() : "";
		for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return key;
	}
	std::uint64_t Address(const void* p) { return reinterpret_cast<std::uintptr_t>(p); }
	std::string ItemId(const FItemNetID& id)
	{
		return std::to_string(id.ItemID1) + ":" + std::to_string(id.ItemID2);
	}
	Json Items(UPrimalInventoryComponent* inv)
	{
		if (!inv) return nullptr;
		Json result = { {"inventory", Json::array()}, {"equipped", Json::array()}, {"hotbar", Json::array()} };
		const bool on_game_thread = OnGameThread();
		auto append = [&](const char* category, auto& list, bool measure_weight)
		{
			for (int i = 0; i < list.Num(); ++i)
			{
				UPrimalItem* item = list[i];
				Json entry = { {"index", i} };
				if (item)
				{
					entry["id"] = ItemId(item->ItemIDField());
					entry["quantity"] = item->ItemQuantityField();
					entry["class"] = item->ClassField()->NameField().ToString().ToString();
					entry["held"] = inv->InventoryItemsField().Contains(item) || inv->EquippedItemsField().Contains(item);
					if (on_game_thread && measure_weight && !item->bIsEngram().Get())
						entry["stack_weight"] = item->GetItemWeightForInventory(false, false, inv);
				}
				result[category].push_back(std::move(entry));
			}
		};
		append("inventory", inv->InventoryItemsField(), true);
		append("equipped", inv->EquippedItemsField(), true);
		append("hotbar", inv->ItemSlotsField(), false);
		return result;
	}
	Json Pet(APrimalDinoCharacter* pet)
	{
		if (!pet) return nullptr;
		return { {"actor", Address(pet)}, {"class", pet->ClassField()->NameField().ToString().ToString()},
			{"items", Items(pet->MyInventoryComponentField())} };
	}
	Json Snapshot(AShooterPlayerController* pc, AShooterCharacter* body)
	{
		Json result = { {"controller", Address(pc)}, {"body", Address(body)} };
		if (pc)
		{
			result["transferring"] = pc->bIsTransferringCharacterField();
			result["current_body"] = Address(pc->GetPlayerCharacter());
		}
		if (body)
		{
			result["dead"] = body->IsDead();
			if (auto* status = OnGameThread() ? body->MyCharacterStatusComponentField() : nullptr)
			{
				constexpr auto weight = EPrimalCharacterStatusValue::Weight;
				result["carried_weight"] = status->CurrentStatusValuesField()()[weight];
				result["replicated_carried_weight"] = status->ReplicatedCurrentStatusValuesField()()[weight];
				result["weight_limit"] = status->MaxStatusValuesField()()[weight];
			}
			result["items"] = Items(body->MyInventoryComponentField());
			result["shoulder_primary"] = Pet(body->MountedDinoField().Get());
			result["shoulder_secondary"] = Pet(body->SecondaryMountedDinoField().Get());
		}
		return result;
	}
	void Emit(const char* event, const char* phase, std::uint64_t call, Json details)
	{
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		FString map;
		if (world) world->GetMapName(&map);
		Json row = { {"run", g_run}, {"seq", ++g_sequence}, {"call", call},
			{"utc_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::system_clock::now().time_since_epoch()).count()},
			{"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
				Clock::now() - g_started).count()},
			{"map", map.ToString()}, {"eos", g_watch}, {"event", event}, {"phase", phase}, {"details", std::move(details)} };
		Log::GetLog()->info("LVStorageProbe {}", row.dump(-1, ' ', false, Json::error_handler_t::replace));
	}
	// Observation failures must not prevent or repeat the original gameplay call.
	void ObservationError() noexcept
	{
		try { Log::GetLog()->warn("LVStorageProbe: observation failed; gameplay call still forwarded"); }
		catch (...) {}
	}
	void ConfigureHandoffTrial()
	{
		wchar_t executable[32768];
		const auto length = GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));
		if (!length || length >= std::size(executable)) return;
		const fs::path install = fs::path(executable).parent_path().parent_path().parent_path().parent_path();
		const auto name = install.filename();
		if (_wcsicmp(name.c_str(), L"test") == 0)
			g_handoff_server = 'A';
		else if (_wcsicmp(name.c_str(), L"test2") == 0)
			g_handoff_server = 'B';
		else
			return;
		g_handoff_dir = install.parent_path() / L"shared" / L"LVStorageProbeHandoffTest";
	}

	std::uint64_t SurvivorId(AShooterPlayerController* pc)
	{
		auto* body = pc ? pc->GetPlayerCharacter() : nullptr;
		return body && !body->IsDead() ? body->GetLinkedPlayerDataID() : 0;
	}

	std::string HandoffAction(AShooterPlayerController* pc, const std::string& action)
	{
		const auto survivor = SurvivorId(pc);
		if (!survivor)
		{
			Emit("handoff_trial", "identity_unavailable", 0, { {"action", action} });
			return "The watched survivor needs a live body and a survivor ID.";
		}
		const char other_server = g_handoff_server == 'A' ? 'B' : 'A';
		const std::string marker_prefix = g_watch + "-" + std::to_string(survivor) + "-from-";
		const auto local_marker = g_handoff_dir / (marker_prefix + g_handoff_server + ".pending");
		const auto incoming_marker = g_handoff_dir / (marker_prefix + other_server + ".pending");
		const std::string server(1, g_handoff_server);
		Json details = { {"survivor_id", survivor}, {"server", server} };
		// An empty directory is the entire marker. Create and remove are each one filesystem operation.
		if (action == "arm")
		{
			fs::create_directory(g_handoff_dir);
			const bool created = fs::create_directory(local_marker);
			Emit("handoff_trial", created ? "armed" : "already_pending", 0, std::move(details));
			return created ? "Transfer marker prepared. Diagnostic only." : "A transfer marker is already pending.";
		}
		if (action == "status")
		{
			const bool local_pending = fs::is_directory(local_marker);
			const bool incoming_pending = fs::is_directory(incoming_marker);
			const bool pending = local_pending || incoming_pending;
			details["pending"] = pending;
			details["local_pending"] = local_pending;
			details["incoming_pending"] = incoming_pending;
			Emit("handoff_trial", "status", 0, std::move(details));
			return pending ? "Transfer marker is pending." : "No transfer marker is pending.";
		}

		const bool arrival = action == "arrival";
		const bool removed = fs::remove(arrival ? incoming_marker : local_marker);
		details["source"] = std::string(1, arrival ? other_server : g_handoff_server);
		Emit("handoff_trial", removed ? (arrival ? "arrived" : "cancelled") : "no_marker", 0, std::move(details));
		if (!removed) return arrival ? "" : "No transfer marker was found.";
		return arrival ? "Server " + server + " confirmed the transfer marker and cleared it." : "Transfer marker cancelled.";
	}

	void ObserveHandoffArrival(FWeakObjectPtr& controller) noexcept
	{
		if (!OnGameThread() || !Watching() || !g_handoff_server) return;
		try
		{
			auto* pc = static_cast<AShooterPlayerController*>(controller.Get());
			if (!pc || Key(pc) != g_watch) return;
			const auto result = HandoffAction(pc, "arrival");
			if (result.empty()) return;
			const auto reply = FString::FromStringUTF8(result);
			AsaApi::GetApiUtils().SendServerMessage(pc, FLinearColor(0.4f, 1.f, 0.4f, 1.f), L"{}", *reply);
		}
		catch (...) { ObservationError(); }
	}
	template <typename T>
	bool RecordDistinct(std::vector<T>& seen, const T& key, const char* event)
	{
		if (seen.size() >= kTraceLimit || std::find(seen.begin(), seen.end(), key) != seen.end()) return false;
		seen.push_back(key);
		if (seen.size() == kTraceLimit) Emit(event, "limit", 0, { {"distinct_records", kTraceLimit} });
		return true;
	}
	void ResetTraces()
	{
		g_traced_functions.clear();
		g_traced_rpcs.clear();
		g_traced_item_checks.clear();
		g_wheel_query_seen = false;
	}
	struct Scope
	{
		const char* event = "";
		std::uint64_t call = 0;
		FWeakObjectPtr pc{};
		FWeakObjectPtr body{};
	};
	thread_local std::uint64_t g_active_upload_call = 0;
	struct UploadScope
	{
		explicit UploadScope(std::uint64_t call) : previous(std::exchange(g_active_upload_call, call)) {}
		~UploadScope() { g_active_upload_call = previous; }
		const std::uint64_t previous;
	};
	Scope Begin(const char* event, AShooterPlayerController* pc, AShooterCharacter* body = nullptr) noexcept
	{
		Scope s;
		try
		{
			if (!Watching() || !pc || Key(pc) != g_watch) return s;
			if (!body) body = pc->GetPlayerCharacter();
			s.event = event;
			s.pc = pc;
			s.body = body;
			s.call = ++g_call;
			Emit(event, "before", s.call, Snapshot(pc, body));
		}
		catch (...) { ObservationError(); }
		return s;
	}
	Scope BeginCharacter(const char* event, AShooterCharacter* body) noexcept
	{
		try
		{
			if (!Watching() || !body) return {};
			AController* controller = body->ControllerField().Get();
			if (!controller || !controller->bIsPlayerController().Get()) return {};
			return Begin(event, static_cast<AShooterPlayerController*>(controller), body);
		}
		catch (...) { ObservationError(); return {}; }
	}
	void End(Scope& s, int result = -1, int failure_code = -1) noexcept
	{
		if (!s.call) return;
		try
		{
			// The original can destroy/unpossess a body or controller. Resolve weak handles afresh.
			Json snapshot = Snapshot(static_cast<AShooterPlayerController*>(s.pc.Get()),
				static_cast<AShooterCharacter*>(s.body.Get()));
			if (result != -1) snapshot["result"] = result;
			if (failure_code != -1) snapshot["failure_code"] = failure_code;
			Emit(s.event, "after", s.call, std::move(snapshot));
		}
		catch (...) { ObservationError(); }
	}
}

// Dialog trial: can the server open the stock "Transfer Survivor" Accept/Cancel dialog on demand, and does
// the answer come back? Players we sent it to have their answer consumed here (the game mode never sees it).
namespace
{
	std::mutex g_dialog_mutex;
	std::vector<std::pair<AShooterPlayerController*, Clock::time_point>> g_dialog_pending;
	bool g_dialog_hook_installed = false;
}

DECLARE_HOOK(TransferConfirmResult, void, AShooterPlayerController*, bool);
void HookTransferConfirmResult(AShooterPlayerController* pc, bool accept)
{
	bool ours = false;
	try
	{
		{
			std::lock_guard lock(g_dialog_mutex);
			const auto now = Clock::now();
			std::erase_if(g_dialog_pending, [now](const auto& p) { return p.second < now; });
			const auto it = std::find_if(g_dialog_pending.begin(), g_dialog_pending.end(), [pc](const auto& p) { return p.first == pc; });
			ours = it != g_dialog_pending.end();
			if (ours) g_dialog_pending.erase(it);
		}
		if (ours)
		{
			const std::string key = pc ? Key(pc) : std::string();
			Log::GetLog()->info("LVStorageProbe: dialog trial answer from {}: {}", key, accept ? "ACCEPT" : "CANCEL");
			Emit("dialog_trial", accept ? "accept" : "cancel", 0, { {"eos", key} });
			if (pc)
				AsaApi::GetApiUtils().SendServerMessage(pc, FLinearColor(0.4f, 1.f, 0.4f, 1.f),
					accept ? L"LVStorageProbe: received ACCEPT" : L"LVStorageProbe: received CANCEL");
		}
	}
	catch (...) { ObservationError(); }
	if (!ours)
		TransferConfirmResult_original(pc, accept);
}

DECLARE_HOOK(Death, bool, AShooterCharacter*, float, const FDamageEvent*, AController*, AActor*);
bool HookDeath(AShooterCharacter* self, float damage, const FDamageEvent* event, AController* killer, AActor* causer)
{
	auto scope = BeginCharacter("death", self);
	const bool result = Death_original(self, damage, event, killer, causer);
	End(scope, result);
	return result;
}
DECLARE_HOOK(ReadyToUpload, bool, AShooterCharacter*, UWorld*);
bool HookReadyToUpload(AShooterCharacter* self, UWorld* world)
{
	auto scope = BeginCharacter("ready_to_upload", self);
	const bool result = ReadyToUpload_original(self, world);
	End(scope, result);
	return result;
}
DECLARE_HOOK(UploadRequest, void, AShooterPlayerController*, UPrimalInventoryComponent*, int);
void HookUploadRequest(AShooterPlayerController* self, UPrimalInventoryComponent* inv, int club)
{
	auto scope = Begin("upload_request", self);
	{
		const UploadScope upload(scope.call);
		UploadRequest_original(self, inv, club);
	}
	End(scope);
}
DECLARE_HOOK(UploadData, void, AShooterPlayerController*, UPrimalInventoryComponent*);
void HookUploadData(AShooterPlayerController* self, UPrimalInventoryComponent* inv)
{
	auto scope = Begin("upload_character_data", self);
	{
		const UploadScope upload(scope.call);
		UploadData_original(self, inv);
	}
	End(scope);
}
DECLARE_HOOK(UploadNotification, void, AShooterPlayerController*, const FString*, FLinearColor, float, float, UTexture2D*, USoundBase*, int);
void HookUploadNotification(AShooterPlayerController* pc, const FString* message, FLinearColor color,
	float scale, float duration, UTexture2D* icon, USoundBase* sound, int priority)
{
	if (g_active_upload_call && message)
		try
		{
			if (pc && pc == WatchedController())
				Emit("upload_notification", "entry", g_active_upload_call, {{"message", message->ToString()}});
		}
		catch (...) { ObservationError(); }
	UploadNotification_original(pc, message, color, scale, duration, icon, sound, priority);
}
DECLARE_HOOK(CompanionPreventsUpload, bool, APrimalBuff*);
bool HookCompanionPreventsUpload(APrimalBuff* buff)
{
	std::string companion;
	try
	{
		if (auto* pc = WatchedController(); pc && buff)
			if (auto* body = pc->GetPlayerCharacter(); body && buff->GetInstigator() == body)
			{
				const auto name = ObjectClass(buff);
				if (name == "Buff_DinoCompanion_Doggo_C" || name == "Buff_DinoCompanion_YoungIceFox_C")
					companion = name;
			}
	}
	catch (...) { ObservationError(); }
	const bool blocks_upload = CompanionPreventsUpload_original(buff);
	if (!companion.empty())
		try { Emit("companion_upload_check", "result", 0, {{"buff", companion}, {"blocks_upload", blocks_upload}}); }
		catch (...) { ObservationError(); }
	return blocks_upload;
}
DECLARE_HOOK(UploadItemsComplete, void, AShooterPlayerController*, bool);
void HookUploadItemsComplete(AShooterPlayerController* pc, bool success)
{
	auto scope = Begin("upload_items_complete", pc);
	UploadItemsComplete_original(pc, success);
	End(scope, success);
}
DECLARE_HOOK(UploadDataComplete, void, AShooterPlayerController*, bool);
void HookUploadDataComplete(AShooterPlayerController* pc, bool success)
{
	auto scope = Begin("upload_data_complete", pc);
	UploadDataComplete_original(pc, success);
	End(scope, success);
}
DECLARE_HOOK(DropRestricted, void, AShooterPlayerController*);
void HookDropRestricted(AShooterPlayerController* self)
{
	auto scope = Begin("drop_restricted", self);
	DropRestricted_original(self);
	End(scope);
}
DECLARE_HOOK(DownloadRequest, void, AShooterPlayerController*, int, int);
void HookDownloadRequest(AShooterPlayerController* self, int spawn, int region)
{
	auto scope = Begin("download_request", self);
	DownloadRequest_original(self, spawn, region);
	End(scope);
}
DECLARE_HOOK(DownloadPlayer, void, AShooterGameMode*, AShooterPlayerController*);
void HookDownloadPlayer(AShooterGameMode* self, AShooterPlayerController* pc)
{
	auto scope = Begin("download_player", pc);
	DownloadPlayer_original(self, pc);
	End(scope);
}
DECLARE_HOOK(DownloadComplete, void, AShooterPlayerController*, bool, int, const FString*);
void HookDownloadComplete(AShooterPlayerController* self, bool success, int code, const FString* message)
{
	auto scope = Begin("download_complete_rpc", self);
	DownloadComplete_original(self, success, code, message);
	End(scope, success, code);
	if (success && scope.call) ObserveHandoffArrival(scope.pc);
}
DECLARE_HOOK(RestartPlayer, void, AShooterGameMode*, AController*);
void HookRestartPlayer(AShooterGameMode* self, AController* pc)
{
	Scope scope;
	try
	{
		if (Watching() && pc && pc->bIsPlayerController().Get())
			scope = Begin("restart_player", static_cast<AShooterPlayerController*>(pc));
	}
	catch (...) { ObservationError(); }
	RestartPlayer_original(self, pc);
	End(scope);
}
DECLARE_HOOK(AscensionItem, void, AShooterPlayerController*, const FItemNetInfo&, unsigned __int64);
void HookAscensionItem(AShooterPlayerController* self, const FItemNetInfo& item, unsigned __int64 owner)
{
	auto scope = Begin("ascension_item_rpc", self);
	AscensionItem_original(self, item, owner);
	End(scope);
}
DECLARE_HOOK(Logout, void, AShooterGameMode*, AController*);
void HookLogout(AShooterGameMode* self, AController* pc)
{
	Scope scope;
	try
	{
		if (Watching() && pc && pc->bIsPlayerController().Get())
			scope = Begin("logout", static_cast<AShooterPlayerController*>(pc));
	}
	catch (...) { ObservationError(); }
	Logout_original(self, pc);
	End(scope);
}

DECLARE_HOOK(ControllerProcessEvent, void, AShooterPlayerController*, UFunction*, void*);
void HookControllerProcessEvent(AShooterPlayerController* self, UFunction* function, void* parameters)
{
	try
	{
		// Only inspect the watched controller on the timer's game thread. The name is sufficient
		// to correlate a reflected call with a marker, so never read its parameters.
		if (self && self == WatchedController() && function &&
			g_traced_functions.size() < kTraceLimit && g_traced_functions.insert(function).second)
		{
			Emit("controller_call", "entry", 0, { {"function", function->NameField().ToString().ToString()} });
			if (g_traced_functions.size() == kTraceLimit)
				Emit("controller_trace", "limit", 0, { {"distinct_functions", kTraceLimit} });
		}
	}
	catch (...) { ObservationError(); }
	ControllerProcessEvent_original(self, function, parameters);
}

// The cache has the legacy receive overload. The unmapped GUID set is forwarded as an
// opaque reference pointer, and the last argument is a 32-bit enum on the test build.
DECLARE_HOOK(ReceiveRpc, bool, FObjectReplicator*, FNetBitReader&, void*, bool&, const FReplicationFlags&,
	const FFieldNetCache*, int);
bool HookReceiveRpc(FObjectReplicator* self, FNetBitReader& reader, void* unmapped, bool& skipped,
	const FReplicationFlags& flags, const FFieldNetCache* field, int behavior)
{
	try
	{
		auto* pc = WatchedController();
		if (pc && field && g_traced_rpcs.size() < kTraceLimit &&
			pc->NetConnectionField().Get() == GetNativeField<UNetConnection*>(self, "FObjectReplicator.Connection"))
		{
			auto* object = GetNativeField<UObject*>(self, "FObjectReplicator.ObjectPtr");
			const UClass* target_class = object ? object->ClassField() : nullptr;
			const auto* variant = GetNativePointerField<const void*>(field, "FFieldNetCache.Field");
			FName name;
			// The native member writes the name to its output slot. Never inspect reader data.
			NativeCall<FName*, FName*>(variant, "FFieldVariant.GetFName()", &name);
			if (RecordDistinct(g_traced_rpcs, { target_class, name }, "inbound_rpc"))
				Emit("inbound_rpc", "entry", 0, { {"function", name.ToString().ToString()},
					{"target_class", ObjectClass(object)} });
		}
	}
	catch (...) { ObservationError(); }
	return ReceiveRpc_original(self, reader, unmapped, skipped, flags, field, behavior);
}

DECLARE_HOOK(ItemReadyToUpload, bool, UPrimalItem*, UWorld*);
bool HookItemReadyToUpload(UPrimalItem* self, UWorld* world)
{
	const bool result = ItemReadyToUpload_original(self, world);
	try
	{
		auto* pc = WatchedController();
		if (pc && g_traced_item_checks.size() < kTraceLimit)
		{
			auto* body = pc->GetPlayerCharacter();
			auto* inventory = self->OwnerInventoryField().Get();
			if (body && inventory && inventory == body->MyInventoryComponentField() &&
				RecordDistinct(g_traced_item_checks, { self, result }, "item_ready_to_upload"))
				Emit("item_ready_to_upload", "after", 0, { {"item_class", ObjectClass(self)},
					{"item_id", ItemId(self->ItemIDField())}, {"ready", result} });
		}
	}
	catch (...) { ObservationError(); }
	return result;
}

DECLARE_HOOK(ServerMultiUse, void, AShooterPlayerController*, UObject*, int);
void HookServerMultiUse(AShooterPlayerController* self, UObject* target, int index)
{
	try
	{
		if (self && self == WatchedController())
			Emit("server_multi_use", "entry", 0, { {"target_class", ObjectClass(target)}, {"use_index", index} });
	}
	catch (...) { ObservationError(); }
	ServerMultiUse_original(self, target, index);
}

// The native container callbacks receive an adjusted interface pointer, so forward it
// untouched. ServerMultiUse above supplies the actual target UObject for class logging.
DECLARE_HOOK(ContainerGetMultiUse, void, void*, APlayerController*, void*, int);
void HookContainerGetMultiUse(void* interface_self, APlayerController* pc, void* entries, int hit)
{
	try
	{
		if (!g_wheel_query_seen && pc && pc == WatchedController())
		{
			g_wheel_query_seen = true;
			Emit("container_multi_use_entries", "entry", 0, Json::object());
		}
	}
	catch (...) { ObservationError(); }
	ContainerGetMultiUse_original(interface_self, pc, entries, hit);
}

DECLARE_HOOK(ContainerTryMultiUse, bool, void*, APlayerController*, int, int);
bool HookContainerTryMultiUse(void* interface_self, APlayerController* pc, int index, int hit)
{
	std::uint64_t call = 0;
	try
	{
		if (pc && pc == WatchedController())
		{
			call = ++g_call;
			Emit("container_try_multi_use", "before", call, { {"use_index", index} });
		}
	}
	catch (...) { ObservationError(); }
	const bool result = ContainerTryMultiUse_original(interface_self, pc, index, hit);
	try
	{
		if (call) Emit("container_try_multi_use", "after", call, { {"result", result} });
	}
	catch (...) { ObservationError(); }
	return result;
}

DECLARE_HOOK(ServerUseInventoryItem, void, UPrimalInventoryComponent*, FItemNetID&, AShooterPlayerController*, int);
void HookServerUseInventoryItem(UPrimalInventoryComponent* inventory, FItemNetID& item_id,
	AShooterPlayerController* pc, int slot_index)
{
	bool handled = false;
	try
	{
		if (pc && pc == WatchedController() && inventory)
		{
			auto* item = static_cast<UPrimalItem*>(g_trial_item.Get());
			auto* body = item ? pc->GetPlayerCharacter() : nullptr;
			if (body && body->MyInventoryComponentField() == inventory && item->OwnerInventoryField().Get() == inventory)
			{
				auto* selected = inventory->FindItem(&item_id, false, false, nullptr);
				if (!selected && slot_index >= 0 && slot_index < inventory->ItemSlotsField().Num())
					selected = inventory->GetItemInSlot(slot_index, false);
				handled = selected == item;
				if (handled)
				{
					Emit("trial_item", "activated", 0, { {"item_id", ItemId(item->ItemIDField())}, {"slot_index", slot_index} });
					const auto reply = FString::FromStringUTF8(g_handoff_server
						? HandoffAction(pc, "arm") : "Prepare Transfer selected. Diagnostic only.");
					AsaApi::GetApiUtils().SendServerMessage(pc, FLinearColor(0.4f, 1.f, 0.4f, 1.f),
						L"{}", *reply);
				}
			}
		}
	}
	catch (...) { ObservationError(); }
	if (!handled) ServerUseInventoryItem_original(inventory, item_id, pc, slot_index);
}

namespace
{
	bool RemoveTrialItem(const char* reason) noexcept
	{
		if (!OnGameThread()) return false;
		try
		{
			auto* item = static_cast<UPrimalItem*>(g_trial_item.Get());
			if (!item) return false;
			auto* inventory = item->OwnerInventoryField().Get();
			if (!inventory || !inventory->InventoryItemsField().Contains(item)) return false;
			const FItemNetID id = item->ItemIDField();
			if (!inventory->RemoveItem(&id, false, false, true, false)) return false;
			g_trial_item = FWeakObjectPtr{};
			Emit("trial_item", "removed", 0, { {"reason", reason}, {"item_id", ItemId(id)} });
			return true;
		}
		catch (...) { ObservationError(); return false; }
	}

	std::string RunItemTrial(const std::string& action, AShooterPlayerController* issuer)
	{
		if (action != "give" && action != "give-buff" && action != "remove")
			return "Usage: LVStorageProbe.Item give|give-buff|remove";
		if (!OnGameThread() || !Watching()) return "Start a watch on the ready test map first.";
		try
		{
			if (issuer && Key(issuer) != g_watch) return "Use the watched survivor's admin console or RCON.";
			if (action == "remove")
				return RemoveTrialItem("admin") ? "Trial item removed." : "No trial item was removed.";
			if (!g_item_trial_hook_installed) return "Item trial hook unavailable. Check ArkApi.log.";
			if (g_trial_item.Get()) return "A trial item already exists. Remove it before giving another.";

			auto* pc = WatchedController();
			auto* body = pc ? pc->GetPlayerCharacter() : nullptr;
			auto* inventory = body && !body->IsDead() ? body->MyInventoryComponentField() : nullptr;
			auto* world = AsaApi::GetApiUtils().GetWorld();
			if (!inventory || !world) return "The watched survivor needs a live inventory.";

			const bool use_buff_item = action == "give-buff";
			const char* carrier = use_buff_item ? "Test Buff Item" : "Berrybush Seed";
			TSubclassOf<UPrimalItem> archetype;
			auto* base = UPrimalItem::StaticClass();
			if (base) archetype.uClass = Globals::StaticLoadClass(base, nullptr,
				use_buff_item ? kTrialBuffItemPath : kTrialSeedPath);
			if (!archetype.uClass)
			{
				Emit("trial_item", "class_unavailable", 0, { {"carrier", carrier} });
				return std::string("The server could not load the stock ") + carrier + " class.";
			}

			auto* item = UPrimalItem::AddNewItem(archetype, inventory, false, true, 0.f, true, 1, false, 0.f, false,
				TSubclassOf<UPrimalItem>(), 0.f, false, false, false, true, true, false, world);
			if (!item || item->OwnerInventoryField().Get() != inventory || !inventory->InventoryItemsField().Contains(item))
			{
				Emit("trial_item", "give_failed", 0, Json::object());
				return "The watched inventory did not receive a trial item.";
			}
			g_trial_item = item;
			item->CustomItemNameField() = kTrialItemName;
			item->UpdatedItem(false, false);
			Emit("trial_item", "given", 0, { {"item_id", ItemId(item->ItemIDField())},
				{"label", "Prepare Transfer"}, {"carrier", carrier}, {"item_class", ObjectClass(item)} });
			return "Given Prepare Transfer. Move it to a hotbar slot and use it once near the terminal.";
		}
		catch (...)
		{
			RemoveTrialItem("give_error");
			ObservationError();
			return "The item trial hit an API error. Check ArkApi.log.";
		}
	}

	bool RemoveTrialBuff(const char* reason) noexcept
	{
		if (!OnGameThread()) return false;
		try
		{
			auto* buff = static_cast<APrimalBuff*>(g_trial_buff.Get());
			if (!buff) return false;
			buff->Deactivate();
			g_trial_buff = FWeakObjectPtr{};
			Emit("trial_buff", "deactivated", 0, { {"reason", reason} });
			return true;
		}
		catch (...) { ObservationError(); return false; }
	}

	std::string RunBuffTrial(const std::string& action, AShooterPlayerController* issuer)
	{
		if (action != "apply" && action != "status" && action != "remove")
			return "Usage: LVStorageProbe.Buff apply|status|remove";
		if (!OnGameThread() || !Watching()) return "Start a watch on the ready test map first.";

		try
		{
			if (issuer && Key(issuer) != g_watch) return "Use the watched survivor's admin console or RCON.";
			if (action == "remove")
				return RemoveTrialBuff("admin") ? "Trial buff deactivated." : "No trial buff was deactivated.";

			auto* pc = WatchedController();
			auto* body = pc ? pc->GetPlayerCharacter() : nullptr;
			if (!body || body->IsDead() || body->GetRidingDino()) return "The watched survivor must be alive and on foot.";

			auto* base = APrimalBuff::StaticClass();
			TSubclassOf<APrimalBuff> buff_class;
			if (base) buff_class.uClass = Globals::StaticLoadClass(base, nullptr, kTrialBuffPath);
			if (!buff_class.uClass)
			{
				Emit("trial_buff", "class_unavailable", 0, Json::object());
				return "The server could not load Buff_TekArmor_Helmet_C by asset path.";
			}

			auto* existing = body->GetBuff(buff_class);
			if (action == "status" || existing)
			{
				const bool owned = existing && existing == g_trial_buff.Get();
				Emit("trial_buff", "status", 0, { {"active", existing != nullptr}, {"trial_owned", owned} });
				if (!existing) return "The Tek Helmet buff is absent from the survivor's active buffs.";
				return owned ? "The probe-applied Tek Helmet buff is active." : "An existing Tek Helmet buff is active. Unequip the helmet before testing a direct grant.";
			}
			if (g_trial_buff.Get()) return "Remove the earlier trial buff before applying another.";

			FWeakObjectPtr survivor{};
			survivor = body;
			auto* added = APrimalBuff::StaticAddBuff(buff_class, body, nullptr, nullptr, false);
			if (added) g_trial_buff = added;
			body = static_cast<AShooterCharacter*>(survivor.Get());
			auto* active = body ? body->GetBuff(buff_class) : nullptr;
			const bool confirmed = added && active == added;
			Emit("trial_buff", "apply", 0, { {"returned_actor", added != nullptr},
				{"active", active != nullptr}, {"trial_owned", confirmed} });
			return confirmed ? "Applied the stock Tek Helmet buff. The server confirms it is active."
				: "The server loaded the class but did not confirm a probe-applied active buff.";
		}
		catch (...)
		{
			ObservationError();
			return "The buff trial hit an API error. Check ArkApi.log.";
		}
	}

	void Sample() noexcept
	{
		try
		{
			if (!Watching())
			{
				RemoveTrialItem("watch_ended");
				RemoveTrialBuff("watch_ended");
				if (OnGameThread()) g_trace_target = FWeakObjectPtr{};
				if (!g_watch.empty()) { Emit("watch", "expired", 0, Json::object()); g_watch.clear(); }
				return;
			}
			if (AsaApi::GetApiUtils().GetStatus() != AsaApi::ServerStatus::Ready) return;
			auto* pc = AsaApi::GetApiUtils().FindPlayerFromEOSID(FString::FromStringUTF8(g_watch));
			if (OnGameThread()) g_trace_target = pc;
			Json snapshot = Snapshot(pc, pc ? pc->GetPlayerCharacter() : nullptr);
			const std::string text = snapshot.dump(-1, ' ', false, Json::error_handler_t::replace);
			if (text != g_last_sample)
			{
				g_last_sample = text;
				Emit("sample", "changed", 0, std::move(snapshot));
			}
		}
		catch (...) { ObservationError(); }
	}
	void TickSample() noexcept
	{
		g_game_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
		Sample();
	}
	std::string HookStatus()
	{
		return std::to_string(g_complete ? kStorageHookCount : 0) + "/" + std::to_string(kStorageHookCount) +
			" storage hooks, controller trace " + (g_controller_trace_installed ? "installed" : "unavailable") +
			", " + std::to_string(g_picker_hooks) + "/" + std::to_string(kPickerHookCount) + " picker hooks" +
			", item trial hook " + (g_item_trial_hook_installed ? "installed" : "unavailable") +
			", " + std::to_string(g_companion_upload_hooks) + "/" + std::to_string(kCompanionUploadHookCount) + " companion upload hooks";
	}
	std::string Dispatch(const std::string& body, AShooterPlayerController* issuer)
	{
		std::istringstream input(body);
		std::string command, arg;
		input >> command >> arg;
		if (command == "LVStorageProbe.Start")
		{
			if (!g_complete) return "Probe hooks incomplete; check ArkApi.log and restart after correcting the missing hook.";
			if (arg.empty()) arg = Key(issuer);
			if (arg.size() != 32 || !std::all_of(arg.begin(), arg.end(), [](unsigned char c) { return std::isxdigit(c) != 0; }))
				return "Usage: LVStorageProbe.Start <32-digit EOS ID> (ID optional in your admin console).";
			for (char& c : arg) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if (arg != g_watch || !Watching())
			{
				RemoveTrialItem("watch_replaced");
				RemoveTrialBuff("watch_replaced");
			}
			g_watch = arg;
			g_until = Clock::now() + std::chrono::minutes(15);
			g_last_sample.clear();
			if (OnGameThread()) ResetTraces();
			Emit("watch", "start", 0, Json::object());
			Sample();
			return "Observing " + g_watch + " for 15 minutes. LVStorageProbe records are in ArkApi.log.";
		}
		if (command == "LVStorageProbe.Stop")
		{
			RemoveTrialItem("watch_stopped");
			RemoveTrialBuff("watch_stopped");
			if (!g_watch.empty()) Emit("watch", "stop", 0, Json::object());
			g_watch.clear();
			g_last_sample.clear();
			if (OnGameThread()) g_trace_target = FWeakObjectPtr{};
			return "Observation stopped.";
		}
		if (command == "LVStorageProbe.Mark")
		{
			if (!Watching()) return "Start observation first.";
			std::string rest;
			std::getline(input, rest);
			if (OnGameThread()) ResetTraces();
			Emit("mark", "admin", 0, { {"label", (arg + rest).substr(0, 200)} });
			return "Marker recorded.";
		}
		if (_stricmp(command.c_str(), "LVStorageProbe.Dialog") == 0)
		{
			AShooterPlayerController* target = issuer;
			if (!arg.empty())
				target = AsaApi::GetApiUtils().FindPlayerFromEOSID(FString::FromStringUTF8(arg));
			if (!target) return "Usage: LVStorageProbe.Dialog <EOS ID of an online player> (ID optional in your admin console).";
			{
				std::lock_guard lock(g_dialog_mutex);
				if (!g_dialog_hook_installed) return "Dialog trial unavailable: the result hook is not installed (see ArkApi.log).";
				g_dialog_pending.emplace_back(target, Clock::now() + std::chrono::minutes(2));
			}
			AsaApi::GetApiUtils().SendServerMessage(target, FLinearColor(1.f, 1.f, 0.4f, 1.f),
				L"LVStorageProbe dialog trial: a Transfer Survivor prompt may appear. Nothing will be transferred; pick Accept or Cancel.");
			target->ClientShowTransferredPlayerConfirmationDialog();
			Log::GetLog()->info("LVStorageProbe: dialog trial sent to {}", Key(target));
			Emit("dialog_trial", "sent", 0, { {"eos", Key(target)} });
			return "Dialog sent to " + Key(target) + ". The answer (if any) is logged within 2 minutes.";
		}
		if (_stricmp(command.c_str(), "LVStorageProbe.Notify") == 0)
		{
			// Raw AsaApiUtils notification, to map the mod's position values: Notify <position> [justification] [chat 0/1]
			if (!issuer) return "Run it from your own admin console.";
			int position = 1, justification = 1, chat = 0;
			if (sscanf_s(arg.c_str(), "%d %d %d", &position, &justification, &chat) < 1)
				return "Usage: LVStorageProbe.Notify <position 0-5> [justification 0-5] [chat 0/1]";
			UWorld* world = AsaApi::GetApiUtils().GetWorld();
			AActor* singleton = nullptr;
			if (ACustomActorList* list = UVictoryCore::GetCustomActorList(world, "ApiUtilsCCA"); list && list->ActorListField().Num() > 0)
				singleton = list->ActorListField()[0];
			if (!singleton)
				if (UClass* cls = UVictoryCore::BPLoadClass("Blueprint'/AsaApiUtils/ApiUtilsSingleton.ApiUtilsSingleton'"))
				{
					TArray<AActor*> actors;
					UGameplayStatics::GetAllActorsOfClass(world, cls, &actors);
					if (actors.Num() > 0) singleton = actors[0];
				}
			if (!singleton) return "AsaApiUtils singleton not found (mod not loaded on this map?).";
			UFunction* add = singleton->ClassPrivateField()->FindFunctionByName(FName("AddNotification"), EIncludeSuperFlag::IncludeSuper);
			if (!add) return "AddNotification not found on the singleton.";
			AddNotification_Params params;
			const std::string text = "LVStorageProbe notify: position " + std::to_string(position) + ", justification " +
				std::to_string(justification) + ", chat " + std::to_string(chat);
			params.Notification.Text = FString::FromStringUTF8(text);
			params.Notification.RecipientEOS.Add(FString::FromStringUTF8(Key(issuer)));
			params.Notification.DisplayTime = 8.0;
			params.Notification.DisplayScale = 1.0;
			params.Notification.TextColor = FLinearColor(1.f, 1.f, 0.4f, 1.f);
			params.Notification.BackgroundColor = FLinearColor(0.f, 0.f, 0.f, 0.6f);
			params.Notification.NotificationScreenPosition = static_cast<Position>(static_cast<unsigned char>(position));
			params.Notification.TextJustification = static_cast<Position>(static_cast<unsigned char>(justification));
			params.Notification.bAddToChat = chat != 0;
			singleton->ProcessEvent(add, &params);
			Log::GetLog()->info("LVStorageProbe: {}", text);
			return text;
		}
		if (command == "LVStorageProbe.Buff") return RunBuffTrial(arg, issuer);
		if (command == "LVStorageProbe.Item") return RunItemTrial(arg, issuer);
		if (_stricmp(command.c_str(), "LVStorageProbe.Handoff") == 0)
		{
			for (char& c : arg) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			try
			{
				if (!g_handoff_server) return "The handoff trial is only available on test and test2.";
				if (!fs::is_directory(g_handoff_dir.parent_path()))
					return "The two test installs need their shared directory.";
				if (arg == "enable")
					return "Handoff trial is ready on Server " + std::string(1, g_handoff_server) + ".";
				if (arg != "arm" && arg != "status" && arg != "cancel")
					return "Usage: LVStorageProbe.Handoff arm|status|cancel";
				if (!OnGameThread()) return "Wait for the test server to be ready.";
				if (!Watching() || (issuer && Key(issuer) != g_watch)) return "Start a watch for this survivor first.";
				return HandoffAction(WatchedController(), arg);
			}
			catch (const std::exception& error)
			{
				Log::GetLog()->warn("LVStorageProbe: handoff command failed: {}", error.what());
				return std::string("Handoff trial failed. ") + error.what();
			}
			catch (...) { return "Handoff trial failed."; }
		}
		return "LVStorageProbe: " + HookStatus() + "; " +
			(Watching() ? "observing " + g_watch : "idle") + ". Diagnostic only. No inventory is staged.";
	}
	void OnRcon(RCONClientConnection* conn, RCONPacket* packet, UWorld*)
	{
		FString reply = FString::FromStringUTF8(Dispatch(packet->Body.ToString(), nullptr));
		conn->SendMessageW(packet->Id, 0, &reply);
	}
	void OnConsole(APlayerController* player, FString* command, bool)
	{
		auto* pc = static_cast<AShooterPlayerController*>(player);
		if (!pc || !command || !pc->bIsAdmin().Get()) return;
		FString reply = FString::FromStringUTF8(Dispatch(command->ToString(), pc));
		AsaApi::GetApiUtils().SendServerMessage(pc, FLinearColor(0.4f, 1.f, 0.4f, 1.f), L"{}", *reply);
	}
	const wchar_t* const kCommands[] = { L"LVStorageProbe.Start", L"LVStorageProbe.Stop", L"LVStorageProbe.Mark",
		L"LVStorageProbe.Status", L"LVStorageProbe.Buff", L"LVStorageProbe.Item", L"LVStorageProbe.Handoff", L"LVStorageProbe.Dialog", L"LVStorageProbe.Notify" };

	template <typename T>
	void Install(const char* name, LPVOID detour, T** original)
	{
		if (AsaApi::GetHooks().SetHook(name, detour, original)) g_hooks.push_back({ name, detour });
		else Log::GetLog()->error("LVStorageProbe: hook unavailable: {}", name);
	}
	void RemoveHooks()
	{
		for (auto hook = g_hooks.rbegin(); hook != g_hooks.rend(); ++hook)
			AsaApi::GetHooks().DisableHook(hook->name, hook->detour);
		g_hooks.clear();
	}
}

extern "C" __declspec(dllexport) void Plugin_Init()
{
	Log::Get().Init("LVStorageProbe");
	g_run = std::to_string(GetCurrentProcessId()) + ":" + std::to_string(
		std::chrono::system_clock::now().time_since_epoch().count());
	g_hooks.reserve(kStorageHookCount + kPickerHookCount + kCompanionUploadHookCount + 3); // do not allocate after a detour has been installed
	try
	{
		Install("AShooterCharacter.Die(float,FDamageEvent&,AController*,AActor*)", &HookDeath, &Death_original);
		Install("AShooterCharacter.IsReadyToUpload(UWorld*)", &HookReadyToUpload, &ReadyToUpload_original);
		Install("AShooterPlayerController.ServerUploadCurrentCharacterAndItems_Implementation(UPrimalInventoryComponent*,int)", &HookUploadRequest, &UploadRequest_original);
		Install("AShooterPlayerController.ServerUploadCharacterDataToArk_Implementation(UPrimalInventoryComponent*)", &HookUploadData, &UploadData_original);
		Install("AShooterPlayerController.ServerDropAllNotReadyForUploadItems_Implementation()", &HookDropRestricted, &DropRestricted_original);
		Install("AShooterPlayerController.ServerDownloadTransferredPlayer_Implementation(int,int)", &HookDownloadRequest, &DownloadRequest_original);
		Install("AShooterGameMode.DownloadTransferredPlayer(AShooterPlayerController*)", &HookDownloadPlayer, &DownloadPlayer_original);
		Install("AShooterPlayerController.ClientOnEndDownloadTransferredPlayerCharacter(bool,int,FString&)", &HookDownloadComplete, &DownloadComplete_original);
		Install("AShooterGameMode.RestartPlayer(AController*)", &HookRestartPlayer, &RestartPlayer_original);
		Install("AShooterPlayerController.ClientUploadAscensionTributeItem(FItemNetInfo&,unsigned__int64)", &HookAscensionItem, &AscensionItem_original);
		Install("AShooterGameMode.Logout(AController*)", &HookLogout, &Logout_original);
	}
	catch (...)
	{
		RemoveHooks();
		Log::GetLog()->error("LVStorageProbe: hook setup failed; observation disabled");
	}
	g_complete = g_hooks.size() == kStorageHookCount;
	if (!g_complete) RemoveHooks();
	if (g_complete)
	{
		try
		{
			Install("AShooterPlayerController.ProcessEvent(UFunction*,void*)", &HookControllerProcessEvent,
				&ControllerProcessEvent_original);
			g_controller_trace_installed = g_hooks.size() == kStorageHookCount + 1;
		}
		catch (...) { Log::GetLog()->warn("LVStorageProbe: controller trace setup failed"); }

		const auto previous_hooks = g_hooks.size();
		try
		{
			Install("FObjectReplicator.ReceivedRPC(FNetBitReader&,TSet<FNetworkGUID,DefaultKeyFuncs<FNetworkGUID,0>,FDefaultSetAllocator>&,bool&,FReplicationFlags&,FFieldNetCache*,FObjectReplicator::ESkipRpcBehavior)",
				&HookReceiveRpc, &ReceiveRpc_original);
			Install("UPrimalItem.IsReadyToUpload(UWorld*)", &HookItemReadyToUpload, &ItemReadyToUpload_original);
			Install("AShooterPlayerController.ServerMultiUse_Implementation(UObject*,int)",
				&HookServerMultiUse, &ServerMultiUse_original);
			Install("APrimalStructureItemContainer.GetMultiUseEntries(APlayerController*,TArray<FMultiUseEntry,TSizedDefaultAllocator<32>>&,int)",
				&HookContainerGetMultiUse, &ContainerGetMultiUse_original);
			Install("APrimalStructureItemContainer.TryMultiUse(APlayerController*,int,int)",
				&HookContainerTryMultiUse, &ContainerTryMultiUse_original);
		}
		catch (...) { Log::GetLog()->warn("LVStorageProbe: picker trace setup failed"); }
		g_picker_hooks = g_hooks.size() - previous_hooks;
		const auto before_item_hook = g_hooks.size();
		try
		{
			Install("UPrimalInventoryComponent.ServerUseInventoryItem(FItemNetID&,AShooterPlayerController*,int)",
				&HookServerUseInventoryItem, &ServerUseInventoryItem_original);
			g_item_trial_hook_installed = g_hooks.size() == before_item_hook + 1;
		}
		catch (...) { Log::GetLog()->warn("LVStorageProbe: item trial hook setup failed"); }
		const auto before_dialog_hook = g_hooks.size();
		try
		{
			Install("AShooterPlayerController.ServerTransferredPlayerConfirmationResult_Implementation(bool)",
				&HookTransferConfirmResult, &TransferConfirmResult_original);
			std::lock_guard lock(g_dialog_mutex);
			g_dialog_hook_installed = g_hooks.size() == before_dialog_hook + 1;
		}
		catch (...) { Log::GetLog()->warn("LVStorageProbe: dialog trial hook setup failed"); }
		const auto before_companion_hooks = g_hooks.size();
		try
		{
			Install("APrimalBuff.BPBuffPreventUploading()", &HookCompanionPreventsUpload, &CompanionPreventsUpload_original);
			Install("AShooterPlayerController.OnCurrentCharacterAndItemsUploaded(bool)", &HookUploadItemsComplete, &UploadItemsComplete_original);
			Install("AShooterPlayerController.OnCharacterDataUploadedToArk(bool)", &HookUploadDataComplete, &UploadDataComplete_original);
			Install("AShooterPlayerController.ClientServerNotification(FString&,FLinearColor,float,float,UTexture2D*,USoundBase*,int)",
				&HookUploadNotification, &UploadNotification_original);
		}
		catch (...) { Log::GetLog()->warn("LVStorageProbe: companion upload trace setup failed"); }
		g_companion_upload_hooks = g_hooks.size() - before_companion_hooks;
	}
	try { ConfigureHandoffTrial(); }
	catch (const std::exception& error)
	{
		g_handoff_server = '\0';
		Log::GetLog()->warn("LVStorageProbe: handoff setup failed: {}", error.what());
	}
	Log::GetLog()->info("LVStorageProbe: marker handoff {}", g_handoff_server
		? "available on Server " + std::string(1, g_handoff_server) : "unavailable outside the test installs");
	for (const wchar_t* command : kCommands)
	{
		AsaApi::GetCommands().AddRconCommand(command, &OnRcon);
		AsaApi::GetCommands().AddConsoleCommand(command, &OnConsole);
	}
	AsaApi::GetCommands().AddOnTimerCallback(L"LVStorageProbe_Sample", &TickSample);
	Log::GetLog()->info("LVStorageProbe: {}; idle until LVStorageProbe.Start", HookStatus());
}

extern "C" __declspec(dllexport) void Plugin_Unload()
{
	{
		std::lock_guard lock(g_dialog_mutex);
		g_dialog_hook_installed = false;
		g_dialog_pending.clear();
	}
	RemoveTrialItem("plugin_unload");
	RemoveTrialBuff("plugin_unload");
	g_watch.clear();
	g_game_thread.store(0, std::memory_order_relaxed);
	AsaApi::GetCommands().RemoveOnTimerCallback(L"LVStorageProbe_Sample");
	for (const wchar_t* command : kCommands)
	{
		AsaApi::GetCommands().RemoveRconCommand(command);
		AsaApi::GetCommands().RemoveConsoleCommand(command);
	}
	RemoveHooks();
	g_complete = false;
	g_controller_trace_installed = false;
	g_item_trial_hook_installed = false;
	g_handoff_server = '\0';
	g_handoff_dir.clear();
	g_picker_hooks = 0;
	g_trace_target = FWeakObjectPtr{};
	ResetTraces();
}
