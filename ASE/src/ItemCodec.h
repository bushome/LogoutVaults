#pragma once
// Item <-> bytes for ASE: the item's FItemNetInfo in Unreal's tagged-property format, behind the
// 16-byte header from VaultLogic.h (magic "LVT1", licensee file version, UE4 file version, UE5 = 0).
//
// How: AseApi only forward-declares FArchive, and ASE's PDB has no FMemoryWriter/Reader (inlined in UE4).
// FMemoryArchive's default constructor only exists in the Aquatica PDB; pre-Aquatica kept just the copy
// constructor. Both have FArchive() and UStruct::SerializeTaggedProperties. So the codec does what the
// default constructor does: FArchive() in a buffer, FMemoryArchive's vtable (taken once from a copy-
// constructed scratch object) and Offset 0. It then sets the load/save flag and uses a copy of that vtable
// in which three slots are ours:
//   slot 6  Serialize(void*, int64)   bytes to/from our buffer at the archive's own Offset field
//   slot 15 TotalSize()               size of our buffer
//   slot 4  operator<<(UObject*&)     object as its path string (UTF-16), "" for none
// Names keep FMemoryArchive's own operator<< (slot 5, name as string). Field offsets used:
//   40 ArUE4Ver, 44 ArLicenseeUE4Ver, 56 ArIsLoading, 57 ArIsSaving, 62 ArIsError,
//   88 limit passed to the engine's string reader (0 in a fresh archive; set when loading),
//   112 Offset (read by Tell, written by Seek).
// The serializer runs under structured exception handling, so a damaged row fails with an error.
//
// These offsets and slots were compared in the disassembly and PDBs of both server builds listed in
// kCheckedBuilds (2026-12-22) and are the same in both. On any other build storage stays off.
//
// Verified 2026-12-22 on an Aquatica test server with LogoutVaults.Probe roundtrip: 18 of 18 items byte-identical
// after encode -> decode -> encode (weapons, ammo stacks, armor, a filled cryopod, a filled Soul Trap).

#include <API/ARK/Ark.h>
#include <Logger/Logger.h>
#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <type_traits>

#include "VaultLogic.h"

namespace LogoutVaults::Codec
{
	// Engine symbol lookups that return nullptr for a name the server build doesn't have.
	namespace native
	{
		// Newer AseApi builds export a silent lookup that says whether a name exists (FindNativeOffset).
		// It is looked up at run time so this file builds against either API version; nullptr on an API without it.
		using FindNativeOffsetFn = bool (*)(const char*, intptr_t*);
		inline FindNativeOffsetFn NativeFinder()
		{
			static const FindNativeOffsetFn finder = []() -> FindNativeOffsetFn
			{
				HMODULE api = nullptr;
				const auto anchor = static_cast<LPVOID (*)(const std::string&)>(&GetDataAddress);
				if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
						reinterpret_cast<LPCWSTR>(anchor), &api) || api == nullptr)
					return nullptr;
				return reinterpret_cast<FindNativeOffsetFn>(reinterpret_cast<void*>(
					GetProcAddress(api, "?FindNativeOffset@@YA_NPEBDPEA_J@Z")));
			}();
			return finder;
		}

		// Without that export (AseApi 3.56 and older) every unknown name resolves to the same address,
		// so the name is compared with one that certainly doesn't exist.
		inline bool Known(const std::string& name)
		{
			if (const FindNativeOffsetFn find = NativeFinder())
				return find(name.c_str(), nullptr);
			static const LPVOID none = ::GetAddress(std::string("LogoutVaults.NoSuchFunction"));
			return ::GetAddress(name) != none;
		}

		inline LPVOID Function(const std::string& name) { return Known(name) ? ::GetAddress(name) : nullptr; }
	}

	namespace detail
	{
		constexpr int kSlots = 36;
		constexpr int kSlotObject = 4;
		constexpr int kSlotSerialize = 6;
		constexpr int kSlotTotalSize = 15;
		constexpr size_t kOffUE4 = 40;
		constexpr size_t kOffLicensee = 44;
		constexpr size_t kOffLoading = 56;
		constexpr size_t kOffSaving = 57;
		constexpr size_t kOffError = 62;
		constexpr size_t kOffReadLimit = 88;
		constexpr size_t kOffPos = 112;
		constexpr long long kReadLimit = 64ll * 1024 * 1024;
		constexpr int kMaxPathChars = 2048;

		// Exact overloads ("Name(Args)"): a plain name is only one of them, and not the same one on every build.
		constexpr const char* kArchiveCtor = "FArchive.FArchive()";
		constexpr const char* kMemoryArchiveCopyCtor = "FMemoryArchive.FMemoryArchive(const FMemoryArchive&)";
		constexpr const char* kMemoryArchiveOnlyCtor = "FMemoryArchive.FMemoryArchive"; // no overload key when there is only one
		constexpr const char* kMemoryArchiveDefaultCtor = "FMemoryArchive.FMemoryArchive()";
		constexpr const char* kGetPathName = "UObjectBaseUtility.GetPathName(const UObject*,FString&)const";

		// Server builds whose archive layout was checked, by the PDB id in ShooterGameServer.exe.
		struct CheckedBuild { GUID guid; DWORD age; const char* name; };
		inline constexpr CheckedBuild kCheckedBuilds[] = {
			{ { 0x1ea687d3, 0xde66, 0x46b6, { 0x95, 0x39, 0x7c, 0x3a, 0x51, 0xeb, 0x5a, 0x46 } }, 1, "Aquatica (361.7)" },
			{ { 0xfa575de9, 0xc456, 0x42ec, { 0xb8, 0xe2, 0xcf, 0xad, 0xb9, 0x1a, 0xc9, 0xc9 } }, 1, "pre-Aquatica (358.24)" },
		};

		// The PDB id ("RSDS" debug record) of the running server. False when the exe has none.
		inline bool ServerPdbId(GUID& guid, DWORD& age)
		{
			const auto* base = reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
			if (!dir.VirtualAddress)
				return false;
			const auto* entry = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + dir.VirtualAddress);
			for (DWORD i = 0; i < dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i)
			{
				if (entry[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || !entry[i].AddressOfRawData ||
					entry[i].SizeOfData < 4 + sizeof(GUID) + sizeof(DWORD))
					continue;
				const BYTE* record = base + entry[i].AddressOfRawData;
				if (memcmp(record, "RSDS", 4) != 0)
					continue;
				memcpy(&guid, record + 4, sizeof(GUID));
				memcpy(&age, record + 4 + sizeof(GUID), sizeof(DWORD));
				return true;
			}
			return false;
		}

		// Name of the checked build the server is, or empty with the reason.
		inline std::string ServerBuild(std::string& why)
		{
			GUID guid{};
			DWORD age = 0;
			if (!ServerPdbId(guid, age)) { why = "the server exe has no PDB id, so its build can't be checked"; return {}; }
			for (const CheckedBuild& b : kCheckedBuilds)
				if (b.age == age && memcmp(&b.guid, &guid, sizeof(GUID)) == 0)
					return b.name;
			char id[64];
			snprintf(id, sizeof(id), "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x/%lu", guid.Data1, guid.Data2, guid.Data3,
				guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3], guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7], age);
			why = std::string("this server build has not been checked (PDB id ") + id + ")";
			return {};
		}

		using CtorFn = void* (__fastcall*)(void* self);
		using CopyCtorFn = void* (__fastcall*)(void* self, const void* other);
		using PathNameFn = void(__fastcall*)(const void* self, const UObject* stop_outer, FString& result);
		using DtorFn = void(__fastcall*)(void* self);
		using SerializeFn = void(__fastcall*)(void* ustruct, void* ar, unsigned char* data, void* defaults_struct, unsigned char* defaults, void* break_recursion);
		using StructFn = void(__fastcall*)(void* ustruct, void* dest, int count);

		// The engine object lives at the start; our state follows (the engine never touches past ~120 bytes).
		struct alignas(16) Archive
		{
			unsigned char engine[1024];
			std::string* out;
			const char* in;
			size_t in_size;
			bool failed;
		};

		struct Natives
		{
			CtorFn ctor = nullptr;             // FArchive()
			CopyCtorFn copy_ctor = nullptr;    // FMemoryArchive(const FMemoryArchive&), only used to get its vtable
			DtorFn dtor = nullptr;
			PathNameFn path_name = nullptr;
			SerializeFn serialize = nullptr;
			StructFn init_struct = nullptr;    // optional (UScriptStruct::InitializeScriptStruct)
			StructFn destroy_struct = nullptr; // optional (UScriptStruct::DestroyScriptStruct)
			uintptr_t engine_vtable = 0;
			int ue4 = 0;
			int licensee = 0;
			uintptr_t table[kSlots] = {};
			std::string build;
			std::string missing;
		};

		inline const Natives& Get();

		inline long long& Pos(void* self) { return *reinterpret_cast<long long*>(static_cast<unsigned char*>(self) + kOffPos); }
		inline bool Loading(void* self) { return static_cast<unsigned char*>(self)[kOffLoading] != 0; }

		inline void __fastcall ArSerialize(void* self, void* data, long long length)
		{
			auto* a = static_cast<Archive*>(self);
			if (!data || length <= 0)
				return;
			long long& pos = Pos(self);
			if (Loading(self))
			{
				if (pos < 0 || static_cast<unsigned long long>(pos) + static_cast<unsigned long long>(length) > a->in_size)
				{
					memset(data, 0, static_cast<size_t>(length));
					a->failed = true;
					a->engine[kOffError] = 1;
				}
				else
					memcpy(data, a->in + pos, static_cast<size_t>(length));
			}
			else
			{
				const size_t end = static_cast<size_t>(pos) + static_cast<size_t>(length);
				if (a->out->size() < end)
					a->out->resize(end);
				memcpy(&(*a->out)[static_cast<size_t>(pos)], data, static_cast<size_t>(length));
			}
			pos += length;
		}

		inline long long __fastcall ArTotalSize(void* self)
		{
			auto* a = static_cast<Archive*>(self);
			return Loading(self) ? static_cast<long long>(a->in_size) : static_cast<long long>(a->out->size());
		}

		inline UObject* LoadByPath(const wchar_t* path)
		{
			// An actor of another map, where the item was stored (a cryopod names its owner's body): it isn't here, and
			// looking for it would load that whole map's file.
			if (const wchar_t* level = std::wcsstr(path, L":PersistentLevel."))
			{
				FString here;
				if (UWorld* world = ArkApi::GetApiUtils().GetWorld())
					Get().path_name(world, nullptr, here);
				if (here.Len() <= 0 || std::wstring(*here) != std::wstring(path, level))
					return nullptr;
			}
			return Globals::StaticLoadObject(UObject::StaticClass(), nullptr, path, nullptr, 0, 0, true);
		}

		// Object references as path strings: int32 character count (with terminator; 0 = none), UTF-16.
		inline void* __fastcall ArObject(void* self, UObject** obj)
		{
			if (!obj)
				return self;
			if (Loading(self))
			{
				int n = 0;
				ArSerialize(self, &n, 4);
				if (n <= 0 || n > kMaxPathChars)
				{
					if (n != 0) static_cast<Archive*>(self)->failed = true;
					*obj = nullptr;
					return self;
				}
				std::wstring path(static_cast<size_t>(n), L'\0');
				ArSerialize(self, path.data(), static_cast<long long>(n) * 2);
				*obj = path[0] ? LoadByPath(path.c_str()) : nullptr;
			}
			else
			{
				std::wstring path;
				if (*obj)
				{
					FString s;
					Get().path_name(*obj, nullptr, s);
					if (s.Len() > 0)
						path.assign(*s, static_cast<size_t>(s.Len()));
				}
				int n = path.empty() ? 0 : static_cast<int>(path.size()) + 1;
				ArSerialize(self, &n, 4);
				if (n)
					ArSerialize(self, const_cast<wchar_t*>(path.c_str()), static_cast<long long>(n) * 2);
			}
			return self;
		}

		inline bool GuardedCtor(CtorFn fn, void* self)
		{
			__try { fn(self); return true; }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		inline bool GuardedCopyCtor(CopyCtorFn fn, void* self, const void* other)
		{
			__try { fn(self, other); return true; }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		inline bool GuardedSerialize(SerializeFn fn, void* ustruct, void* ar, unsigned char* data)
		{
			__try { fn(ustruct, ar, data, ustruct, nullptr, nullptr); return true; }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		inline bool GuardedGetInfo(UPrimalItem* item, FItemNetInfo* info)
		{
			__try { item->GetItemNetInfo(info, false); return true; }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		inline const Natives& Get()
		{
			static const Natives n = []
			{
				Natives r;
				r.build = ServerBuild(r.missing);
				if (r.build.empty())
					return r;
				const LPVOID no_function = nullptr;
				auto resolve = [&](auto& out, const char* name, bool required)
				{
					const LPVOID p = native::Function(name);
					if (p && p != no_function) out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(p);
					else if (required) r.missing += std::string(r.missing.empty() ? "" : ", ") + name;
				};
				resolve(r.ctor, kArchiveCtor, true);
				// The plain name is only safe when it can't be the default constructor.
				const bool only_copy = !native::Function(kMemoryArchiveCopyCtor) && !native::Function(kMemoryArchiveDefaultCtor);
				resolve(r.copy_ctor, only_copy ? kMemoryArchiveOnlyCtor : kMemoryArchiveCopyCtor, true);
				resolve(r.path_name, kGetPathName, true);
				resolve(r.dtor, "FArchive.~FArchive", true);
				resolve(r.serialize, "UStruct.SerializeTaggedProperties", true);
				resolve(r.init_struct, "UScriptStruct.InitializeScriptStruct", false);
				resolve(r.destroy_struct, "UScriptStruct.DestroyScriptStruct", false);
				if (!r.missing.empty())
					return r;
				// Two scratch objects: a base archive for the versions, and a copy of it as an FMemoryArchive for the vtable.
				static Archive base, memory;
				memset(&base, 0, sizeof(base));
				memset(&memory, 0, sizeof(memory));
				if (!GuardedCtor(r.ctor, &base)) { r.missing = "FArchive constructor faulted"; return r; }
				if (!GuardedCopyCtor(r.copy_ctor, &memory, &base)) { r.missing = "FMemoryArchive copy constructor faulted"; return r; }
				uintptr_t base_vtable = 0;
				memcpy(&base_vtable, base.engine, sizeof(uintptr_t));
				memcpy(&r.engine_vtable, memory.engine, sizeof(uintptr_t));
				memcpy(&r.ue4, base.engine + kOffUE4, 4);
				memcpy(&r.licensee, base.engine + kOffLicensee, 4);
				if (!r.engine_vtable || r.engine_vtable == base_vtable) { r.missing = "FMemoryArchive vtable not found"; return r; }
				memcpy(r.table, reinterpret_cast<const void*>(r.engine_vtable), sizeof(r.table));
				r.dtor(&memory);
				r.dtor(&base);
				r.table[kSlotSerialize] = reinterpret_cast<uintptr_t>(&ArSerialize);
				r.table[kSlotTotalSize] = reinterpret_cast<uintptr_t>(&ArTotalSize);
				r.table[kSlotObject] = reinterpret_cast<uintptr_t>(&ArObject);
				if (r.ue4 <= 0 || r.ue4 > 2000)
					r.missing = "unexpected archive version " + std::to_string(r.ue4);
				return r;
			}();
			return n;
		}

		inline UScriptStruct* ItemStruct()
		{
			static UScriptStruct* ss = nullptr;
			if (!ss)
				ss = FItemNetInfo::StaticStruct();
			return ss;
		}

		// Zeroed memory for one FItemNetInfo. init: also run the struct's initializer (for decoding;
		// GetItemNetInfo constructs into raw memory itself).
		inline FItemNetInfo* AllocInfo(bool init)
		{
			UScriptStruct* ss = ItemStruct();
			if (!ss)
				return nullptr;
			const int size = ss->PropertiesSizeField();
			int alignment = ss->MinAlignmentField();
			if (size <= 0 || size > 1 << 20 || alignment <= 0 || (alignment & (alignment - 1)) != 0)
				return nullptr;
			alignment = (std::max)(alignment, 16);
			void* p = _aligned_malloc(static_cast<size_t>(size), static_cast<size_t>(alignment));
			if (!p)
				return nullptr;
			memset(p, 0, static_cast<size_t>(size));
			if (init && Get().init_struct)
				Get().init_struct(ss, p, 1);
			return static_cast<FItemNetInfo*>(p);
		}

		inline void FreeInfo(FItemNetInfo* info, bool destroy)
		{
			if (!info)
				return;
			if (destroy && Get().destroy_struct)
				if (UScriptStruct* ss = ItemStruct())
					Get().destroy_struct(ss, info, 1);
			_aligned_free(info);
		}

		inline bool Ready(std::string& why)
		{
			const Natives& n = Get();
			if (!n.missing.empty()) { why = "item serialization unavailable: " + n.missing; return false; }
			if (!ItemStruct()) { why = "item serialization unavailable: FItemNetInfo struct not found"; return false; }
			why.clear();
			return true;
		}

		// Runs SerializeTaggedProperties over info with our archive. loading: read from in/in_size.
		inline bool Run(FItemNetInfo* info, bool loading, std::string* out, const char* in, size_t in_size,
			int ue4, int licensee, std::string& error)
		{
			const Natives& n = Get();
			auto* ar = static_cast<Archive*>(_aligned_malloc(sizeof(Archive), alignof(Archive)));
			if (!ar) { error = "out of memory"; return false; }
			memset(ar, 0, sizeof(Archive));
			if (!GuardedCtor(n.ctor, ar)) { _aligned_free(ar); error = "archive constructor faulted"; return false; }
			ar->out = out;
			ar->in = in;
			ar->in_size = in_size;
			memcpy(ar->engine + kOffUE4, &ue4, 4);
			memcpy(ar->engine + kOffLicensee, &licensee, 4);
			ar->engine[loading ? kOffLoading : kOffSaving] = 1;
			if (loading)
				memcpy(ar->engine + kOffReadLimit, &kReadLimit, 8);
			const uintptr_t* table = n.table;
			memcpy(ar->engine, &table, sizeof(table));
			const bool ok = GuardedSerialize(n.serialize, ItemStruct(), ar, reinterpret_cast<unsigned char*>(info));
			const bool failed = ar->failed || ar->engine[kOffError] != 0;
			memcpy(ar->engine, &n.engine_vtable, sizeof(uintptr_t));
			if (ok)
				n.dtor(ar); // after a fault the archive may be inconsistent: leak it instead
			if (ok)
				_aligned_free(ar);
			if (!ok) { error = "serializer raised an exception"; return false; }
			if (failed) { error = loading ? "data ended early or is damaged" : "archive reported an error"; return false; }
			return true;
		}
	}

	// False (with the reason) when items can't be vaulted on this server.
	inline bool Available(std::string& why)
	{
		return detail::Ready(why);
	}

	// Serializes an item's data (used for the round trip). False with an error.
	inline bool EncodeInfo(FItemNetInfo* info, std::string& out, std::string& error)
	{
		std::string why;
		if (!detail::Ready(why)) { error = why; return false; }
		const auto& n = detail::Get();
		std::string body;
		if (!detail::Run(info, false, &body, nullptr, 0, n.ue4, n.licensee, error))
			return false;
		if (body.empty()) { error = "serializer wrote nothing"; return false; }
		out = MakeBlobHeader(static_cast<uint32_t>(n.ue4), 0, kBlobMagicText, static_cast<uint32_t>(n.licensee));
		out += body;
		return true;
	}

	// Serializes the item. False with an error when it can't; the item then stays on the character.
	inline bool Encode(UPrimalItem* item, std::string& out, std::string& error)
	{
		std::string why;
		if (!detail::Ready(why)) { error = why; return false; }
		FItemNetInfo* info = detail::AllocInfo(false);
		if (!info) { error = "could not allocate FItemNetInfo"; return false; }
		if (!detail::GuardedGetInfo(item, info))
		{
			detail::FreeInfo(info, false);
			error = "GetItemNetInfo raised an exception";
			return false;
		}
		const bool ok = EncodeInfo(info, out, error);
		detail::FreeInfo(info, true);
		return ok;
	}

	// Rebuilds the item data. Returns an allocated FItemNetInfo (free it with Free), or nullptr with an error.
	inline FItemNetInfo* Decode(const std::string& blob, std::string& error)
	{
		auto header = ParseBlobHeader(blob);
		if (!header || blob.size() <= kBlobHeaderSize) { error = "not a serialized item (bad header)"; return nullptr; }
		if (header->magic != kBlobMagicText) { error = "row format not readable on ASE"; return nullptr; }
		std::string why;
		if (!detail::Ready(why)) { error = why; return nullptr; }
		if (static_cast<int>(header->ue4) > detail::Get().ue4)
		{
			// An older engine can't know what a newer one changed: leave the row for a map on the newer build.
			error = "stored by a newer server build, return to a map running it";
			return nullptr;
		}
		FItemNetInfo* info = detail::AllocInfo(true);
		if (!info) { error = "could not allocate FItemNetInfo"; return nullptr; }
		if (!detail::Run(info, true, nullptr, blob.data() + kBlobHeaderSize, blob.size() - kBlobHeaderSize,
			static_cast<int>(header->ue4), static_cast<int>(header->format), error))
		{
			// The struct may be half-written: leak its contents rather than run its destructor.
			_aligned_free(info);
			return nullptr;
		}
		if (!info->ItemArchetypeField().uClass)
		{
			detail::FreeInfo(info, true);
			error = "item class not loaded (mod missing?)";
			return nullptr;
		}
		return info;
	}

	inline void Free(FItemNetInfo* info) { detail::FreeInfo(info, true); }

	// For the round-trip report.
	inline std::string NativesReport()
	{
		const auto& n = detail::Get();
		return n.build + ", versions UE4 " + std::to_string(n.ue4) + ", licensee " + std::to_string(n.licensee) +
			"; struct init " + (n.init_struct ? "yes" : "no") + ", destroy " + (n.destroy_struct ? "yes" : "no");
	}

	// Diagnostic (LogoutVaults.Probe): the server build, and which of the engine functions the codec uses it has.
	inline std::string Probe()
	{
		std::string why;
		const std::string build = detail::ServerBuild(why);
		std::string found, missing;
		for (const char* name : { detail::kArchiveCtor, detail::kMemoryArchiveDefaultCtor, detail::kMemoryArchiveCopyCtor,
			detail::kMemoryArchiveOnlyCtor, "FArchive.~FArchive", detail::kGetPathName, "UStruct.SerializeTaggedProperties",
			"UScriptStruct.InitializeScriptStruct", "UScriptStruct.DestroyScriptStruct", "UPrimalItem.GetItemNetInfo",
			"UPrimalInventoryComponent.AddItem" })
		{
			std::string& list = native::Function(name) ? found : missing;
			list += std::string(list.empty() ? "" : ", ") + name;
		}
		std::string ready;
		return "LogoutVaults.Probe - build: " + (build.empty() ? why : build) + "\nfound: " + (found.empty() ? "none" : found) +
			"\nmissing: " + (missing.empty() ? "none" : missing) + "\nstatus: " + (detail::Ready(ready) ? "ready" : ready);
	}
}
