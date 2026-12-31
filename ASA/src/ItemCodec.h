#pragma once
// Item <-> bytes for ASA: the item's FItemNetInfo in Unreal's tagged-property format, behind the
// 16-byte header from VaultLogic.h. Header fields: magic, licensee file version, UE4 file version and
// UE5 file version of the engine that wrote it (rows from before UE 5.8 carry 7, 522, 1013).
// New rows use kBlobMagicText (object references as path strings). Imported rows (kBlobMagic, the
// game's save-file archive format) are converted with ConvertSaveArchiveObjects before reading.
//
// AsaApi declares FArchive / FMemoryWriter / FMemoryReader but does not define them, so the engine's own
// archives are used through AsaApi's offsets cache (all present in the 97.17 cache):
//   FMemoryWriter / FMemoryReader                      bytes <-> archive
//   FObjectAndNameAsStringProxyArchive                 UObject references and FNames written as text, so
//                                                      class paths survive restarts and other maps
//   FArchiveState.SetUEVer / SetLicenseeUEVer          old rows are read with the versions they were written in
//   UStruct.SerializeTaggedProperties(FArchive&, ...)  the struct itself (the FArchive* overload in AsaApi's
//                                                      UStruct.h binds the slot-based native: never use it)
// The engine objects are built in local buffers by calling their native constructors and destructors.
// The serializer runs under structured exception handling, so a damaged row fails with an error
// instead of taking the server down.

#include <API/ARK/Ark.h>

#include <Windows.h>

#include <string>

#include "VaultLogic.h"

namespace LogoutVaults::Codec
{
	namespace detail
	{
		using Bytes = TArray<unsigned char, TSizedDefaultAllocator<32>>;

		struct PackageVersion { int32 ue4; int32 ue5; }; // layout of FPackageFileVersion

		// Generous, aligned room for an engine archive object (FMemoryWriter is a few hundred bytes).
		struct alignas(16) ArchiveBuffer
		{
			unsigned char bytes[4096];
		};

		using WriterCtorFn = void* (__fastcall*)(void* self, Bytes& bytes, bool persistent, bool set_offset, FName name);
		using ReaderCtorFn = void* (__fastcall*)(void* self, Bytes& bytes, bool persistent);
		using ProxyCtorFn = void* (__fastcall*)(void* self, void* inner, bool load_if_find_fails);
		using DtorFn = void(__fastcall*)(void* self);
		using SetUEVerFn = void(__fastcall*)(void* self, PackageVersion version);
		using SetLicenseeFn = void(__fastcall*)(void* self, int32 version);
		using SerializeFn = void(__fastcall*)(void* ustruct, void* ar, unsigned char* data, void* defaults_struct, unsigned char* defaults, void* break_recursion);

		struct Natives
		{
			WriterCtorFn writer_ctor = nullptr;
			DtorFn writer_dtor = nullptr;
			ReaderCtorFn reader_ctor = nullptr;
			DtorFn reader_dtor = nullptr;
			ProxyCtorFn proxy_ctor = nullptr;
			DtorFn proxy_dtor = nullptr;
			SetUEVerFn set_ue_ver = nullptr;
			SetLicenseeFn set_licensee = nullptr;
			SerializeFn serialize = nullptr;
			PackageVersion* engine_ver = nullptr;   // Global.GPackageFileUEVersion
			int32* engine_licensee = nullptr;       // Global.GPackageFileLicenseeUEVersion
			std::string missing;
		};

		template <typename T>
		// Resolved when the plugin loads (Codec::ResolveAtLoad). With the AsaApi EssentialPlugins handling,
		// a name missing from the offsets cache is handled by AsaApi itself: a non-essential plugin is
		// skipped at load, an essential one stops the server start. Not caught here on purpose.
		inline void Resolve(T& out, const char* name, std::string& missing)
		{
			LPVOID p = GetAddress(name);
			out = reinterpret_cast<T>(p);
			if (!p) missing += std::string(missing.empty() ? "" : ", ") + name;
		}

		template <typename T>
		inline void ResolveData(T*& out, const char* name, std::string& missing)
		{
			LPVOID p = GetDataAddress(name);
			out = static_cast<T*>(p);
			if (!p) missing += std::string(missing.empty() ? "" : ", ") + name;
		}

		inline const Natives& Get()
		{
			static const Natives n = []
			{
				Natives r;
				Resolve(r.writer_ctor, "FMemoryWriter.FMemoryWriter(TArray<unsignedchar,TSizedDefaultAllocator<32>>&,bool,bool,FName)", r.missing);
				Resolve(r.writer_dtor, "FMemoryWriter.~FMemoryWriter()", r.missing);
				Resolve(r.reader_ctor, "FMemoryReader.FMemoryReader(TArray<unsignedchar,TSizedDefaultAllocator<32>>&,bool)", r.missing);
				Resolve(r.reader_dtor, "FMemoryReader.~FMemoryReader()", r.missing);
				Resolve(r.proxy_ctor, "FObjectAndNameAsStringProxyArchive.FObjectAndNameAsStringProxyArchive(FArchive&,bool)", r.missing);
				Resolve(r.proxy_dtor, "FObjectAndNameAsStringProxyArchive.~FObjectAndNameAsStringProxyArchive()", r.missing);
				Resolve(r.set_ue_ver, "FArchiveState.SetUEVer(FPackageFileVersion)", r.missing);
				Resolve(r.set_licensee, "FArchiveState.SetLicenseeUEVer(int)", r.missing);
				Resolve(r.serialize, "UStruct.SerializeTaggedProperties(FArchive&,unsignedchar*,UStruct*,unsignedchar*,UObject*)", r.missing);
				ResolveData(r.engine_ver, "Global.GPackageFileUEVersion", r.missing);
				ResolveData(r.engine_licensee, "Global.GPackageFileLicenseeUEVersion", r.missing);
				return r;
			}();
			return n;
		}

		// FItemNetInfo::StaticStruct() / AllocateStruct / FreeStruct look the struct up by scanning every
		// UScriptStruct in the engine on each call (milliseconds each). Looked up once here instead.
		inline UScriptStruct* ItemStruct()
		{
			static UScriptStruct* ss = nullptr;
			if (!ss)
				ss = FItemNetInfo::StaticStruct(); // cached once found (not before the engine registered it)
			return ss;
		}

		inline FItemNetInfo* AllocItem()
		{
			UScriptStruct* ss = ItemStruct();
			if (!ss)
				return nullptr;
			const int size = ss->PropertiesSizeField();
			const int alignment = ss->MinAlignmentField();
			if (size <= 0 || alignment <= 0 || (alignment & (alignment - 1)) != 0)
				return nullptr;
			const SIZE_T bytes = (static_cast<SIZE_T>(size) + static_cast<SIZE_T>(alignment) - 1) & ~(static_cast<SIZE_T>(alignment) - 1);
			void* obj = FMemory::Malloc(bytes, static_cast<uint32>(alignment));
			if (!obj)
				return nullptr;
			ss->InitializeStruct(obj, 1);
			return static_cast<FItemNetInfo*>(obj);
		}

		inline void FreeItem(FItemNetInfo* info)
		{
			if (!info)
				return;
			if (UScriptStruct* ss = ItemStruct())
				ss->DestroyStruct(info, 1);
			FMemory::Free(info);
		}

		// No C++ objects with destructors in here: __try needs a plain function.
		inline bool GuardedSerialize(SerializeFn fn, void* ustruct, void* ar, unsigned char* data)
		{
			__try
			{
				fn(ustruct, ar, data, ustruct, nullptr, nullptr);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}
	}

	// Looks up every engine function the codec uses. Call while the plugin loads, so AsaApi can handle
	// a missing one the same way as a missing hook.
	inline void ResolveAtLoad() { (void)detail::Get(); }

	// False (with the reason) when the engine functions this needs are not in the offsets cache.
	inline bool Available(std::string& why)
	{
		const auto& n = detail::Get();
		if (!n.missing.empty())
		{
			why = "item serialization unavailable, missing from the offsets cache: " + n.missing;
			return false;
		}
		if (!detail::ItemStruct())
		{
			why = "item serialization unavailable: FItemNetInfo struct not found";
			return false;
		}
		why.clear();
		return true;
	}

	// Versions new rows are written with, for LogoutVaults.Status.
	inline std::string EngineVersions()
	{
		const auto& n = detail::Get();
		if (!n.engine_ver || !n.engine_licensee)
			return "unknown";
		return "UE4 " + std::to_string(n.engine_ver->ue4) + ", UE5 " + std::to_string(n.engine_ver->ue5) + ", licensee " + std::to_string(*n.engine_licensee);
	}

	// Serializes the item. False with an error when it can't; the item then stays on the character.
	inline bool Encode(UPrimalItem* item, std::string& out, std::string& error)
	{
		std::string why;
		if (!Available(why)) { error = why; return false; }
		const auto& n = detail::Get();
		UScriptStruct* ss = detail::ItemStruct();
		FItemNetInfo* info = detail::AllocItem();
		if (!info) { error = "could not allocate FItemNetInfo"; return false; }
		item->GetItemNetInfo(info, false);

		detail::Bytes bytes;
		detail::ArchiveBuffer writer{}, proxy{};
		n.writer_ctor(&writer, bytes, false, false, FName());
		n.proxy_ctor(&proxy, &writer, true);
		const bool ok = detail::GuardedSerialize(n.serialize, ss, &proxy, reinterpret_cast<unsigned char*>(info));
		if (ok)
		{
			n.proxy_dtor(&proxy);
			n.writer_dtor(&writer);
		}
		detail::FreeItem(info);
		if (!ok) { error = "serializer raised an exception"; return false; }
		if (bytes.Num() <= 0) { error = "serializer wrote nothing"; return false; }

		out.clear();
		WriteU32(out, kBlobMagicText);
		WriteU32(out, static_cast<uint32_t>(*n.engine_licensee));
		WriteU32(out, static_cast<uint32_t>(n.engine_ver->ue4));
		WriteU32(out, static_cast<uint32_t>(n.engine_ver->ue5));
		out.append(reinterpret_cast<const char*>(bytes.GetData()), static_cast<size_t>(bytes.Num()));
		return true;
	}

	// Rebuilds the item data. Returns an allocated FItemNetInfo (free it with Free),
	// or nullptr with an error.
	inline FItemNetInfo* Decode(const std::string& blob, std::string& error, bool* missing_class = nullptr)
	{
		if (missing_class) *missing_class = false;
		auto header = ParseBlobHeader(blob);
		if (!header || blob.size() <= kBlobHeaderSize) { error = "not a serialized item (bad header)"; return nullptr; }
		const std::string* source = &blob;
		std::string converted;
		if (header->magic == kBlobMagic)
		{
			// Imported row: object references in the save-archive format -> path strings. A row this plugin
			// wrote before it had its own magic does not convert and is read as it is.
			std::string why_not;
			if (auto c = ConvertSaveArchiveObjects(blob, why_not))
			{
				converted = std::move(c->blob);
				source = &converted;
			}
		}
		std::string why;
		if (!Available(why)) { error = why; return nullptr; }
		if (source->find(":PersistentLevel.") != std::string::npos)
		{
			if (source == &blob)
			{
				converted = blob;
				source = &converted;
			}
			BlankActorReferences(converted, [](const std::string& path)
				{ return Globals::StaticFindObject(nullptr, nullptr, std::wstring(path.begin(), path.end()).c_str()) != nullptr; });
		}
		const auto& n = detail::Get();
		UScriptStruct* ss = detail::ItemStruct();
		FItemNetInfo* info = detail::AllocItem();
		if (!info) { error = "could not allocate FItemNetInfo"; return nullptr; }

		detail::Bytes bytes;
		bytes.Append(reinterpret_cast<const unsigned char*>(source->data()) + kBlobHeaderSize, static_cast<int32>(source->size() - kBlobHeaderSize));
		detail::ArchiveBuffer reader{}, proxy{};
		n.reader_ctor(&reader, bytes, false);
		n.set_ue_ver(&reader, detail::PackageVersion{ static_cast<int32>(header->ue4), static_cast<int32>(header->ue5) });
		n.set_licensee(&reader, static_cast<int32>(header->format));
		n.proxy_ctor(&proxy, &reader, true); // copies the reader's versions
		const bool ok = detail::GuardedSerialize(n.serialize, ss, &proxy, reinterpret_cast<unsigned char*>(info));
		if (!ok)
		{
			// The struct may be half-written: leak it rather than run its destructor.
			error = "serializer raised an exception (damaged row?)";
			return nullptr;
		}
		n.proxy_dtor(&proxy);
		n.reader_dtor(&reader);
		if (!info->ItemArchetypeField().uClass)
		{
			detail::FreeItem(info);
			if (missing_class) *missing_class = true;
			error = "item class not loaded (mod missing?)";
			return nullptr;
		}
		return info;
	}

	// Drops a copy of the item on the ground as a stock dropped-item bag next to for_actor (normal lifespan).
	// The caller removes the original afterwards. False when ARK did not spawn the dropped item.
	inline bool DropOnGround(UPrimalItem* item, AActor* for_actor, std::string& error)
	{
		FItemNetInfo* info = detail::AllocItem();
		if (!info) { error = "could not allocate FItemNetInfo"; return false; }
		item->GetItemNetInfo(info, false);
		if (!for_actor) { detail::FreeItem(info); error = "no actor to drop at"; return false; }
		// The FVector&/FRotator& parameters are references: always pass real values. Zero scale = no override.
		const UE::Math::TRotator<double> no_rotation(0.0, 0.0, 0.0);
		UE::Math::TVector<double> location(0.0, 0.0, 0.0);
		for_actor->GetActorLocation(&location);
		const UE::Math::TVector<double> no_scale(0.0, 0.0, 0.0);
		// AsaApi's StaticDropItem wrapper passes TSubclassOf by value, but the game takes it by hidden reference
		// (DevKit disassembly: r8 is used as a pointer and dereferenced). A null class pointer in r8 was the
		// 2026-11-30 crashes. Call it here with the class argument as a pointer to an empty TSubclassOf.
		TSubclassOf<ADroppedItem> no_template;
		ADroppedItem* dropped = NativeCall<ADroppedItem*, AActor*, const FItemNetInfo*, TSubclassOf<ADroppedItem>*,
			const UE::Math::TRotator<double>*, bool, const UE::Math::TVector<double>*, const UE::Math::TRotator<double>*,
			bool, bool, bool, bool, UStaticMesh*, const UE::Math::TVector<double>*, UMaterialInterface*, float>(nullptr,
			"UPrimalInventoryComponent.StaticDropItem(AActor*,FItemNetInfo&,TSubclassOf<ADroppedItem>,UE::Math::TRotator<double>&,bool,UE::Math::TVector<double>&,UE::Math::TRotator<double>&,bool,bool,bool,bool,UStaticMesh*,UE::Math::TVector<double>&,UMaterialInterface*,float)",
			for_actor, info, &no_template, &no_rotation, false, &location, &no_rotation, false, false, false, false,
			nullptr, &no_scale, nullptr, 0.0f);
		detail::FreeItem(info);
		if (!dropped) error = "ARK did not drop the item";
		return dropped != nullptr;
	}

	// One item cache ("bag") at the actor's position holding all `items`, destroyed after `seconds`. Items that went
	// into the bag are returned in `moved` (the caller removes them from the player); the rest are left alone.
	// Returns nullptr when no bag could be made (caller falls back to dropping items one by one).
	inline APrimalStructureItemContainer* DropToBag(UPrimalInventoryComponent* from, AActor* at_actor, const std::vector<UPrimalItem*>& items,
		double seconds, std::vector<UPrimalItem*>& moved, std::string& error)
	{
		moved.clear();
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		if (!from || !at_actor || !world) { error = "no inventory or world"; return nullptr; }
		static UClass* cache_class = UVictoryCore::BPLoadClass("Blueprint'/Game/PrimalEarth/Structures/DeathItemCache.DeathItemCache'");
		if (!cache_class) { error = "DeathItemCache class not found"; return nullptr; }
		// TSubclassOf by hidden reference, as for StaticDropItem (DevKit: r8 used as a pointer).
		TSubclassOf<APrimalStructureItemContainer> bag_class(cache_class);
		const UE::Math::TVector<double> no_location(0.0, 0.0, 0.0);
		const double destroy_at = static_cast<double>(world->TimeSecondsField()) + seconds;
		// How far below the actor ARK looks for ground to put the bag on. With 0 it finds none and makes no bag.
		constexpr float kGroundTraceDistance = 2500.0f;
		APrimalStructureItemContainer* bag = NativeCall<APrimalStructureItemContainer*, double, TSubclassOf<APrimalStructureItemContainer>*,
			APrimalStructureItemContainer*, AActor*, int, float, bool, const UE::Math::TVector<double>*>(from,
			"UPrimalInventoryComponent.BPCreateDropItemInventoryEmpty(double,TSubclassOf<APrimalStructureItemContainer>,APrimalStructureItemContainer*,AActor*,int,float,bool,UE::Math::TVector<double>&)",
			destroy_at, &bag_class, nullptr, at_actor, 0, kGroundTraceDistance, false, &no_location);
		UPrimalInventoryComponent* bag_inv = bag ? bag->MyInventoryComponentField() : nullptr;
		if (!bag_inv) { error = bag ? "bag has no inventory" : "ARK did not create the bag"; return nullptr; }
		for (UPrimalItem* item : items)
		{
			FItemNetInfo* info = detail::AllocItem();
			if (!info) continue;
			item->GetItemNetInfo(info, false);
			UPrimalItem* added = bag_inv->AddItem(info, false, false, true, nullptr, false, false, false, nullptr, true, false, true, false, false, false);
			detail::FreeItem(info);
			if (added) moved.push_back(item);
		}
		if (moved.empty()) { bag->SetLifeSpan(0.1f); error = "the bag took no items"; return nullptr; }
		return bag;
	}

	inline void Free(FItemNetInfo* info)
	{
		if (info)
			detail::FreeItem(info);
	}
}
