#pragma once

#include "VaultLogic.h"

#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <string_view>

namespace LogoutVaults::PetTravel
{
	inline std::string Blueprint(UObject* object)
	{
		return object ? TravelBlueprintPath(AsaApi::IApiUtils::GetBlueprint(object).ToString()) : std::string{};
	}

	inline FName ReflectionName(const wchar_t* name)
	{
		FName result{};
		NativeCall<void, const wchar_t*, EFindName>(&result, "FName.FName(wchar_t*,EFindName)", name, FNAME_Add);
		return result;
	}

	template <typename T>
	void* PropertyAddress(UObject* object, const wchar_t* name)
	{
		if (!object) return nullptr;
		auto* cls = object->ClassField();
		auto* prop = cls->FindPropertyByName(ReflectionName(name));
		if (!prop || prop->ElementSizeField() != sizeof(T) || prop->ArrayDimField() != 1 ||
			prop->Offset_InternalField() < 0 || prop->Offset_InternalField() + sizeof(T) > cls->PropertiesSizeField())
			return nullptr;
		return reinterpret_cast<char*>(object) + prop->Offset_InternalField();
	}

	template <typename T>
	std::optional<T> Read(UObject* object, const wchar_t* name)
	{
		const auto* address = PropertyAddress<T>(object, name);
		if (!address) return std::nullopt;
		T value{};
		std::memcpy(&value, address, sizeof value);
		return value;
	}

	// Validate generated Blueprint parameters by their reflected widths and bounds before calling the VM.
	struct Call
	{
		UObject* object;
		UFunction* fn;
		alignas(16) std::array<unsigned char, 256> parms{};

		Call(UObject* target, const wchar_t* name)
			: object(target), fn(target ? target->ClassField()->FindFunctionByName(ReflectionName(name), EIncludeSuperFlag::IncludeSuper) : nullptr) {}

		bool HasNoParams() const { return fn && *GetNativePointerField<unsigned short*>(fn, "UFunction.ParmsSize") == 0; }

		template <typename T>
		T* Param(const wchar_t* name)
		{
			if (!fn) return nullptr;
			const auto size = *GetNativePointerField<unsigned short*>(fn, "UFunction.ParmsSize");
			if (size > parms.size()) return nullptr;
			auto* prop = fn->FindPropertyByName(ReflectionName(name));
			if (!prop || prop->ElementSizeField() != sizeof(T) || prop->ArrayDimField() != 1 ||
				prop->Offset_InternalField() < 0 || prop->Offset_InternalField() + sizeof(T) > size ||
				prop->Offset_InternalField() % alignof(T))
				return nullptr;
			return reinterpret_cast<T*>(parms.data() + prop->Offset_InternalField());
		}

		void Run() { object->ProcessEvent(fn, parms.data()); }
	};

	inline std::uint64_t ItemKey(const FItemNetID& id)
	{
		return (static_cast<std::uint64_t>(id.ItemID1) << 32) | id.ItemID2;
	}

	inline UPrimalItem* FindItem(UPrimalInventoryComponent* inv, const FItemNetID& id)
	{
		const auto match = [&](auto* item) { return item && ItemKey(item->ItemIDField()) == ItemKey(id); };
		for (auto* item : inv->InventoryItemsField()) if (match(item)) return item;
		for (auto* item : inv->EquippedItemsField()) if (match(item)) return item;
		return nullptr;
	}

	inline bool IsGeneratedItem(const std::string& blueprint)
	{
		const auto name = Lower(blueprint);
		return name.find("primalitem_weaponjumpingspider") != std::string::npos ||
			name.find("primalitem_weaponshoulderdragon") != std::string::npos ||
			name.find("primalitem_dinocompanion_whistle_doggo") != std::string::npos ||
			name.find("primalitem_dinocompanion_whistle_youngicefox") != std::string::npos;
	}

	struct CompanionType
	{
		std::string_view name;
		std::string_view buff_path;
		std::string_view whistle_class;
	};

	inline constexpr CompanionType kVeilwyn{
		"Veilwyn", "/game/lostcolony/dinos/youngicefox/buff_dinocompanion_youngicefox.buff_dinocompanion_youngicefox",
		"primalitem_dinocompanion_whistle_youngicefox"};
	inline constexpr CompanionType kArmadoggo{
		"Armadoggo", "/game/packs/wasteland/dinos/doggo/buff_dinocompanion_doggo.buff_dinocompanion_doggo",
		"primalitem_dinocompanion_whistle_doggo"};

	inline constexpr auto kRecoveringFromDeath = L"bIsCompanionCryodForDeath";

	inline const CompanionType* FindCompanionType(APrimalBuff* buff)
	{
		const auto path = Blueprint(buff);
		if (path == kVeilwyn.buff_path) return &kVeilwyn;
		if (path == kArmadoggo.buff_path) return &kArmadoggo;
		return nullptr;
	}

	inline constexpr auto kRecoveryStart = L"LastTimeReachedCriticalHealth";

	// The clock the companion buff uses for its recovery.
	inline double NetworkTime(UObject* context)
	{
		return NativeCall<double, UObject*>(nullptr, "UVictoryCore.GetNetworkTimeInSeconds(UObject*)", context);
	}

	inline double RecoveryDuration(APrimalBuff* buff)
	{
		Call get_duration(buff, L"GetDeathCryoDuration");
		const auto* duration = get_duration.Param<double>(L"Duration");
		if (!duration) return 0.0;
		get_duration.Run();
		return std::isfinite(*duration) ? *duration : 0.0;
	}

	inline bool TryRecoverCompanion(APrimalBuff* buff, UPrimalInventoryComponent* inv, const CompanionType& type)
	{
		constexpr auto recovery_time = kRecoveryStart;
		const auto whistle_id = Read<FItemNetID>(buff, L"WhistleItemID");
		if (!whistle_id || !ItemKey(*whistle_id) ||
			Blueprint(FindItem(inv, *whistle_id)).find(type.whistle_class) == std::string::npos)
			return false;

		Call recovery_tick(buff, L"CryoControlTick");
		const double duration = RecoveryDuration(buff);
		auto* timestamp = PropertyAddress<double>(buff, recovery_time);
		if (duration <= 0.0 || !timestamp || !recovery_tick.HasNoParams())
			return false;
		double original_time{};
		std::memcpy(&original_time, timestamp, sizeof original_time);
		if (!std::isfinite(original_time))
			return false;

		// Expire the timer the respawn command changes, then let ARK run its usual deployment checks.
		// Backdate in the same clock the buff already uses. Restore it if ARK cannot deploy here.
		const double expired_time = original_time - duration - 1.0;
		FWeakObjectPtr tracked_buff;
		tracked_buff = buff;
		std::memcpy(timestamp, &expired_time, sizeof expired_time);
		recovery_tick.Run();
		auto* current = tracked_buff.Get();
		if (Read<bool>(current, kRecoveringFromDeath) == false)
			return true;
		if (Read<double>(current, recovery_time) == expired_time)
			std::memcpy(timestamp, &original_time, sizeof original_time);
		return false;
	}

	struct RecoveredCompanion
	{
		std::string_view name;
		bool recovered = false;
		std::uint32_t id1 = 0;
		std::uint32_t id2 = 0;
		long long since = 0; // UTC, when the recovery started; 0 = unknown
	};

	inline std::vector<RecoveredCompanion> RecoverCompanionsForTravel(
		AShooterCharacter* player, UPrimalInventoryComponent* inv, CompanionRecovery recovery, long long now)
	{
		std::vector<RecoveredCompanion> results;
		TArray<APrimalBuff*, TSizedDefaultAllocator<32>> buffs;
		player->GetBuffs(&buffs);
		for (auto* buff : buffs)
		{
			const auto* type = FindCompanionType(buff);
			if (type && (recovery == CompanionRecovery::SupportedCompanions ||
				(recovery == CompanionRecovery::VeilwynOnly && type == &kVeilwyn)) &&
				Read<bool>(buff, kRecoveringFromDeath) == true)
			{
				RecoveredCompanion result{type->name};
				const auto start = Read<double>(buff, kRecoveryStart);
				const double elapsed = start ? NetworkTime(buff) - *start : -1.0;
				FWeakObjectPtr tracked_buff;
				tracked_buff = buff;
				result.recovered = TryRecoverCompanion(buff, inv, *type);
				if (auto* current = tracked_buff.Get(); current && result.recovered)
					if (const auto actor = Read<APrimalDinoCharacter*>(current, L"CompanionRef"); actor && *actor)
					{
						result.id1 = (*actor)->DinoID1Field();
						result.id2 = (*actor)->DinoID2Field();
						if (std::isfinite(elapsed) && elapsed >= 0.0 && elapsed < static_cast<double>(now))
							result.since = now - static_cast<long long>(elapsed);
					}
				results.push_back(result);
			}
		}
		return results;
	}

	inline bool OwnedBy(APrimalDinoCharacter* pet, AShooterCharacter* player)
	{
		// ARK's own friend check (green nameplate, shoulder mounting) uses the creature's current team. An
		// admin-spawned tame can carry a stale TamingTeamID while its targeting team is the player's.
		return pet && player && !pet->bHasDied().Get() &&
			(pet->TamingTeamIDField() == player->TargetingTeamField() || pet->TargetingTeamField() == player->TargetingTeamField());
	}

	struct Candidate
	{
		FWeakObjectPtr creature;
		TravelPet pet;
		std::optional<FItemNetID> whistle;
		bool off_shoulder = false; // ARK already dropped it from this slot (logout); capture without launching

		Candidate(APrimalDinoCharacter* actor, PetAttachment attachment, std::optional<FItemNetID> item = {})
			: pet{Blueprint(actor), actor->DinoID1Field(), actor->DinoID2Field(), attachment}, whistle(item)
		{
			creature = actor;
		}
	};

	inline std::vector<Candidate> FindCandidates(AShooterCharacter* player, UPrimalInventoryComponent* inv, bool include_companions = true)
	{
		std::vector<Candidate> candidates;
		for (const bool secondary : {false, true})
		{
			auto* creature = secondary ? player->SecondaryMountedDinoField().Get() : player->MountedDinoField().Get();
			if (OwnedBy(creature, player))
				candidates.emplace_back(creature, secondary ? PetAttachment::SecondaryShoulder : PetAttachment::PrimaryShoulder);
		}
		if (!include_companions)
		{
			std::erase_if(candidates, [](const Candidate& candidate) { return !candidate.pet.id1 && !candidate.pet.id2; });
			return candidates;
		}
		TArray<APrimalBuff*, TSizedDefaultAllocator<32>> buffs;
		player->GetBuffs(&buffs);
		for (auto* buff : buffs)
		{
			if (!FindCompanionType(buff))
				continue;
			const auto whistle = Read<FItemNetID>(buff, L"WhistleItemID");
			const auto actor = Read<APrimalDinoCharacter*>(buff, L"CompanionRef");
			if (!whistle || !ItemKey(*whistle) || !actor || !OwnedBy(*actor, player) ||
				Read<AShooterCharacter*>(*actor, L"CurrentCompanionOwner") != player)
				continue;
			auto* item = FindItem(inv, *whistle);
			if (!item || !IsGeneratedItem(Blueprint(item))) continue;
			candidates.emplace_back(*actor, PetAttachment::Companion, whistle);
		}
		std::erase_if(candidates, [](const Candidate& candidate) { return !candidate.pet.id1 && !candidate.pet.id2; });
		return candidates;
	}

	enum class RecoveryResult { NotReady, Over, Started, Refused };

	// The buff of this companion while the companion is out and complete (owner, whistle, inventory).
	inline APrimalBuff* FindDeployedCompanionBuff(AShooterCharacter* player, UPrimalInventoryComponent* inv,
		std::uint32_t id1, std::uint32_t id2, APrimalDinoCharacter** companion, const CompanionType** type)
	{
		TArray<APrimalBuff*, TSizedDefaultAllocator<32>> buffs;
		player->GetBuffs(&buffs);
		for (auto* buff : buffs)
		{
			const auto* found = FindCompanionType(buff);
			if (!found || Read<bool>(buff, L"bIsCompanionCryod") != false)
				continue;
			const auto actor = Read<APrimalDinoCharacter*>(buff, L"CompanionRef");
			if (!actor || !*actor || (*actor)->DinoID1Field() != id1 || (*actor)->DinoID2Field() != id2 ||
				!OwnedBy(*actor, player) || !(*actor)->MyInventoryComponentField() ||
				Read<bool>(*actor, L"bIsInCompanionMode") != true ||
				Read<AShooterCharacter*>(*actor, L"CurrentCompanionOwner") != player)
				continue;
			const auto whistle = Read<FItemNetID>(buff, L"WhistleItemID");
			if (!whistle || !ItemKey(*whistle) || !FindItem(inv, *whistle))
				continue;
			*companion = *actor;
			*type = found;
			return buff;
		}
		return nullptr;
	}

	// Puts a companion that is out back into its recovery, counted from the time it really started. Same steps as
	// ARK's TryCryoCompanionForDeath (save, remove, tell the clients), with the start time set before the clients
	// build their countdown from it.
	inline RecoveryResult ResumeRecovery(APrimalBuff* buff, APrimalDinoCharacter* companion, double elapsed, double& left)
	{
		const double duration = RecoveryDuration(buff);
		auto* timestamp = PropertyAddress<double>(buff, kRecoveryStart);
		Call save(buff, L"TrySaveDinoCompanionData");
		auto* dino = save.Param<APrimalDinoCharacter*>(L"DinoRef");
		auto* for_upload = save.Param<bool>(L"bSaveForUpload");
		auto* for_death = save.Param<bool>(L"bCryoForDeath");
		auto* for_riding = save.Param<bool>(L"bCryoForRiding");
		auto* auto_save = save.Param<bool>(L"bIsAutoSave");
		auto* saved = save.Param<bool>(L"bCouldSave");
		Call remove(buff, L"DestroyCompanion");
		Call notify(buff, L"OnCompanionCryodForDeath_Multicast");
		if (duration <= 0.0 || !timestamp || !dino || !for_upload || !for_death || !for_riding || !auto_save || !saved ||
			!remove.HasNoParams() || !notify.HasNoParams())
			return RecoveryResult::Refused;
		left = duration - elapsed;
		if (left < 1.0)
			return RecoveryResult::Over;
		*dino = companion;
		*for_death = true;
		save.Run();
		if (!*saved || Read<bool>(buff, kRecoveringFromDeath) != true)
			return RecoveryResult::Refused;
		const double start = NetworkTime(buff) - elapsed;
		std::memcpy(timestamp, &start, sizeof start);
		NativeCall<void, FName, bool>(buff, "UPrimalActor.MulticastProperty(FName,bool)", ReflectionName(kRecoveryStart), true);
		remove.Run();
		notify.Run();
		return RecoveryResult::Started;
	}

	inline bool SetCompanion(APrimalDinoCharacter* creature, AShooterCharacter* player, bool enable)
	{
		Call action(creature, L"SetCompanionMode");
		auto* mode = action.Param<bool>(L"bEnable");
		auto* owner = action.Param<AShooterCharacter*>(L"ForOwnerChar");
		auto* create_buff = action.Param<bool>(L"bCreateCompanionBuff");
		if (!mode || !owner || !create_buff) return false;
		*mode = enable;
		*owner = player;
		*create_buff = enable;
		action.Run();
		return Read<bool>(creature, L"bIsInCompanionMode") == enable &&
			(!enable || Read<AShooterCharacter*>(creature, L"CurrentCompanionOwner") == player);
	}

	inline bool RestoreAttachment(APrimalDinoCharacter* creature, AShooterCharacter* player, const TravelPet& pet)
	{
		if (!OwnedBy(creature, player) || Blueprint(creature) != TravelBlueprintPath(pet.creature_class)) return false;
		if (pet.attachment == PetAttachment::Companion)
		{
			if (Read<bool>(creature, L"bIsInCompanionMode") == true)
				return Read<AShooterCharacter*>(creature, L"CurrentCompanionOwner") == player;
			return SetCompanion(creature, player, true);
		}
		const bool secondary = pet.attachment == PetAttachment::SecondaryShoulder;
		auto& slot = secondary ? player->SecondaryMountedDinoField() : player->MountedDinoField();
		return slot.Get() == creature || (!slot.Get() && player->CanMountOnMe(creature, secondary) &&
			player->DinoMountOnMe(creature, secondary) && slot.Get() == creature);
	}

	inline bool IsVanillaPod(UPrimalItem* item)
	{
		return item && Blueprint(item).ends_with(".primalitem_weaponemptycryopod");
	}

	inline FCustomItemData* FindFilledPodData(UPrimalItem* item, const TravelPet& pet, const std::string& native_actor_name)
	{
		if (!IsVanillaPod(item)) return nullptr;
		for (auto& custom : item->CustomItemDatasField())
		{
			if (custom.CustomDataNameField().ToString().ToString() != "Dino" ||
				!custom.CustomDataBytesField().ByteArraysField().Num()) continue;
			auto& strings = custom.CustomDataStringsField();
			if (!strings.Num()) continue;
			const auto name = Lower(strings[0].ToString());
			if (!native_actor_name.empty())
				return name.ends_with(Lower(native_actor_name)) ? &custom : nullptr;
			return name.find(Lower(ShortClassName(pet.creature_class)) + "_c_") != std::string::npos ? &custom : nullptr;
		}
		return nullptr;
	}

	inline bool IsEmptyVanillaPod(UPrimalItem* item)
	{
		if (!IsVanillaPod(item)) return false;
		const auto dino = ReflectionName(L"Dino");
		for (auto& custom : item->CustomItemDatasField())
			if (custom.CustomDataNameField() == dino) return false;
		return true;
	}

	inline void UseTamedDeployment(FCustomItemData& data)
	{
		// The admin capture helper adds CHEAT_ONLY, which makes TryDeploy skip tamed inventory creation.
		data.CustomDataNamesField().Remove(ReflectionName(L"CHEAT_ONLY"));
	}

	inline bool Deploy(UPrimalItem* pod, AShooterCharacter* player, std::string& error)
	{
		Call action(pod, L"TryDeploy");
		auto* location = action.Param<UE::Math::TVector<double>>(L"Location");
		auto* rotation = action.Param<UE::Math::TRotator<double>>(L"Rotation");
		auto* spawning = action.Param<AActor*>(L"SpawningActor");
		auto* ignored = action.Param<AActor*>(L"IgnoreActor");
		auto* deployed = action.Param<bool>(L"Deployed");
		auto* next = action.Param<UE::Math::TVector<double>>(L"NewLocation");
		auto* reason = action.Param<FString>(L"FailureReason");
		if (!location || !rotation || !spawning || !ignored || !deployed || !next || !reason)
		{
			error = "stock cryopod deployment is unavailable";
			return false;
		}
		std::construct_at(reason);
		const auto destroy = [](FString* value) { std::destroy_at(value); };
		const std::unique_ptr<FString, decltype(destroy)> output(reason, destroy);
		UE::Math::TVector<double> forward{};
		player->GetActorForwardVector(&forward);
		// In front of the player, then beside and behind: a pet that came back just before may still stand in front.
		const std::array<std::pair<double, double>, 4> sides{{ {1.0, 0.0}, {0.0, 1.0}, {0.0, -1.0}, {-1.0, 0.0} }};
		for (const auto& [ahead, right] : sides)
		{
			// Every time: the Blueprint may have changed its inputs.
			player->GetActorLocation(location);
			player->GetActorRotation(rotation);
			location->X += (forward.X * ahead - forward.Y * right) * 200.0;
			location->Y += (forward.Y * ahead + forward.X * right) * 200.0;
			location->Z += forward.Z * ahead * 200.0;
			*spawning = player;
			*ignored = player;
			*deployed = false;
			action.Run();
			if (*deployed) return true;
			error = reason->ToString();
			if (Lower(error).find("fit") == std::string::npos) break; // another spot doesn't help
		}
		return false;
	}

	inline std::optional<bool> InBossArena(AActor* manager, AShooterCharacter* player)
	{
		Call action(manager, L"GetAllActorsInBossArena");
		auto* actors = action.Param<TArray<AActor*, TSizedDefaultAllocator<32>>>(L"TheActors");
		auto* unconscious = action.Param<bool>(L"bIncludeUnconscious");
		auto* dead = action.Param<bool>(L"bIncludeDead");
		auto* ignore_dinos = action.Param<bool>(L"bIgnoreDinos");
		if (!actors || !unconscious || !dead || !ignore_dinos)
			return std::nullopt;
		*unconscious = true;
		*dead = true;
		*ignore_dinos = true;
		std::construct_at(actors);
		const auto destroy = [](auto* array) { std::destroy_at(array); };
		const std::unique_ptr<TArray<AActor*, TSizedDefaultAllocator<32>>, decltype(destroy)> output(actors, destroy);
		action.Run();
		return actors->Contains(player);
	}
}
