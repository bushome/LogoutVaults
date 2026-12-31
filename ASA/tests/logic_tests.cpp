// Stand-alone tests for src/VaultLogic.h. No game, server API DLL or Windows needed.
//
// Build and run from the project folder (any C++20 compiler):
//   cl /std:c++20 /EHsc /utf-8 /I extern\AsaApi\AsaApi\Core\Public /I src tests\logic_tests.cpp && logic_tests.exe configs\config.json --shipped
//   clang++ -std=c++20 -I extern/AsaApi/AsaApi/Core/Public -I src tests/logic_tests.cpp -o logic_tests && ./logic_tests configs/config.json --shipped
// ASE copy: use /I extern\AseApi\version\Core\Public (or -I extern/AseApi/version/Core/Public) instead.
// With the shared checkouts in C:\Dev: /I C:\Dev\AsaApi\AsaApi\Core\Public (or C:\Dev\AseApi\version\Core\Public).
//
// The optional argument is a config.json to validate (parses with no warnings). Add --shipped after it
// to also check it against the shipped values; configs\config.commented.json holds the same values and
// must pass the same check.

#include <fstream>
#include <iostream>
#include <string>

#include "VaultLogic.h"

using namespace LogoutVaults;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(condition) \
	do { \
		++g_checks; \
		if (!(condition)) { \
			++g_failures; \
			std::cerr << "FAILED line " << __LINE__ << ": " #condition "\n"; \
		} \
	} while (false)

static Settings Parse(const char* text) { return ParseSettings(nlohmann::json::parse(text, nullptr, true, true)); }

static bool HasWarning(const Settings& s, const std::string& part)
{
	for (const auto& w : s.warnings) if (w.find(part) != std::string::npos) return true;
	return false;
}

// Builds a serialized item the way the game writes it: header, then UE5 tagged properties.
struct BlobBuilder
{
	std::string b = MakeBlobHeader(522, 1013);
	void Name(const std::string& s) { WriteU32(b, static_cast<uint32_t>(s.size() + 1)); b += s; b.push_back('\0'); }
	void Type(const std::string& s, int inner = 0) { Name(s); WriteU32(b, static_cast<uint32_t>(inner)); }
	void Str(const std::string& prop, const std::string& value)
	{
		std::string v;
		WriteU32(v, static_cast<uint32_t>(value.size() + 1)); v += value; v.push_back('\0');
		Name(prop); Type("StrProperty"); WriteU32(b, static_cast<uint32_t>(v.size())); b.push_back('\0'); b += v;
	}
	void Int(const std::string& prop, int value, bool indexed = false, int index = 0)
	{
		Name(prop); Type("IntProperty"); WriteU32(b, 4); b.push_back(indexed ? '\x01' : '\0');
		if (indexed) WriteU32(b, static_cast<uint32_t>(index));
		WriteU32(b, static_cast<uint32_t>(value));
	}
	void Struct(const std::string& prop, const std::string& struct_name, const std::string& payload)
	{
		Name(prop); Name("StructProperty"); WriteU32(b, 1); Type(struct_name, 1); Type("/Script/ShooterGame");
		WriteU32(b, static_cast<uint32_t>(payload.size())); b.push_back('\0'); b += payload;
	}
	// Object reference in the save-archive format of imported rows: kind -1, 0 + id, or 1 + "Class /Path".
	void OldObj(const std::string& prop, int kind, const std::string& full = "", int id = -1)
	{
		std::string v;
		WriteU32(v, static_cast<uint32_t>(kind));
		if (kind == 0) WriteU32(v, static_cast<uint32_t>(id));
		if (kind == 1) { WriteU32(v, static_cast<uint32_t>(full.size() + 1)); v += full; v.push_back('\0'); }
		Name(prop); Type("ObjectProperty"); WriteU32(b, static_cast<uint32_t>(v.size())); b.push_back('\0'); b += v;
	}
	void Raw(const std::string& prop, const std::string& type_name, int inner_count, const std::string& inner, const std::string& value, char flags = '\0')
	{
		Name(prop); Name(type_name); WriteU32(b, static_cast<uint32_t>(inner_count)); if (inner_count) b += inner;
		WriteU32(b, static_cast<uint32_t>(value.size())); b.push_back(flags); b += value;
	}
	std::string Done() { Name("None"); return b; }
	std::string Body() { return b.substr(kBlobHeaderSize); }
};

// Reads the object property of a converted row back as a plain string.
static std::optional<std::string> ObjectPath(const std::string& blob, const std::string& prop)
{
	// Same walk as FindStrProperty, but for ObjectProperty values in the text format.
	detail::BlobReader r(blob, kBlobHeaderSize, blob.size());
	for (int guard = 0; guard < 256; ++guard)
	{
		std::string name;
		detail::TypeName type;
		int32_t size = 0;
		unsigned char flags = 0;
		if (!r.Str(name) || name == "None" || !r.Type(type) || !r.I32(size) || !r.U8(flags)) return std::nullopt;
		if (flags & 1) { int32_t idx = 0; r.I32(idx); }
		if (name == prop && type.name == "ObjectProperty") { std::string s; if (!r.Str(s)) return std::nullopt; return s; }
		if (!r.Skip(static_cast<size_t>(size))) return std::nullopt;
	}
	return std::nullopt;
}

static void TestText()
{
	CHECK(Lower("AbC") == "abc");
	CHECK(Trim("  x y \t") == "x y");
	CHECK(Words("  LogoutVaults.Show   12 ").size() == 2);
	CHECK(WideToUtf8(Utf8ToWide("Tamer Lynn II \xC3\xA9 \xF0\x9F\x90\x89")) == "Tamer Lynn II \xC3\xA9 \xF0\x9F\x90\x89");
	CHECK(HexEncode(std::string("\x01\xbe\xff", 3)) == "01beff");
	CHECK(HexDecode("01BEff") == std::string("\x01\xbe\xff", 3));
	CHECK(!HexDecode("0").has_value());
	CHECK(!HexDecode("zz").has_value());
	CHECK(Format("{items} of {items} ({x})", { { "items", "3" } }) == "3 of 3 ({x})");
	CHECK(Format("{a}", { { "a", "{a}{a}" } }) == "{a}{a}");
}

static void TestKeys()
{
	CHECK(IsEosId("0002841f112c4cee8f3c828460ba88ff"));
	CHECK(!IsEosId("0002841f112c4cee8f3c828460ba88f"));
	CHECK(!IsEosId("0002841f112c4cee8f3c828460ba88fg"));
	CHECK(IsSteamId("76561198000000000"));
	CHECK(!IsSteamId("12345678901234567"));
	CHECK(!IsSteamId("7656119800000000"));
}

static void TestSettings()
{
	const Settings d = Parse("{}");
	CHECK(d.store_on_logout);
	CHECK(!d.store_on_shutdown);
	CHECK(!d.store_shoulder_pets_on_logout);
	CHECK(Parse(R"({ "StoreShoulderPetsOnLogout": true })").store_shoulder_pets_on_logout);
	CHECK(!d.vault_skins);
	CHECK(d.save_file.empty());
	CHECK(d.travel_structure_blueprint.empty());
	CHECK(!d.travel_save_on_arrival);
	CHECK(!d.travel_prepare_pets && !d.travel_pet_trace_only && d.travel_companion_recovery == CompanionRecovery::Disabled);
	const auto pet_trace = Parse(R"({ "TravelPreparePets": true, "Diagnostics": { "TravelPetTraceOnly": true } })");
	CHECK(pet_trace.travel_prepare_pets && pet_trace.travel_pet_trace_only);
	CHECK(Parse(R"({ "TravelRecoverIncapacitatedCompanions": true })").travel_companion_recovery == CompanionRecovery::SupportedCompanions);
	CHECK(Parse(R"({ "TravelRecoverIncapacitatedVeilwyn": true })").travel_companion_recovery == CompanionRecovery::VeilwynOnly);
	CHECK(Parse(R"({ "TravelRecoverIncapacitatedCompanions": false, "TravelRecoverIncapacitatedVeilwyn": true })")
		.travel_companion_recovery == CompanionRecovery::Disabled);
	CHECK(Parse(R"({ "TravelSaveOnArrival": true })").travel_save_on_arrival);
	const auto invalid_save_option = Parse(R"({ "TravelSaveOnArrival": "true" })");
	CHECK(!invalid_save_option.travel_save_on_arrival && HasWarning(invalid_save_option, "TravelSaveOnArrival"));
	const std::string travel = "/game/primalearth/structures/storagebox_tektransmitter.storagebox_tektransmitter";
	CHECK(Parse(R"({ "TravelStructureBlueprint": "Blueprint'/Game/PrimalEarth/Structures/StorageBox_TekTransmitter.StorageBox_TekTransmitter'" })").travel_structure_blueprint == travel);
	CHECK(TravelBlueprintPath("BlueprintGeneratedClass /Game/PrimalEarth/Structures/StorageBox_TekTransmitter.StorageBox_TekTransmitter_C") == travel);
	CHECK(TravelBlueprintPath("/Game/PrimalEarth/Structures/StorageBox_TekTransmitter") == travel);
	CHECK(TravelBlueprintPath("/OtherMod/Structures/StorageBox_TekTransmitter.StorageBox_TekTransmitter_C") != travel);
	const auto invalid_travel = Parse(R"({ "TravelStructureBlueprint": "StorageBox_TekTransmitter*" })");
	CHECK(invalid_travel.travel_structure_blueprint.empty() && HasWarning(invalid_travel, "TravelStructureBlueprint"));
	CHECK(Parse(R"({ "SaveFile": "D:\\ark\\TheIsland_WP.ark" })").save_file == "D:\\ark\\TheIsland_WP.ark");
	CHECK(d.slow_ms == 50.0);
	CHECK(!d.verbose_travel_logging);
	const auto verbose_travel = Parse(R"({ "Diagnostics": { "VerboseTravelLogging": true } })");
	CHECK(verbose_travel.verbose_travel_logging && !verbose_travel.travel_pet_trace_only);
	CHECK(Parse(R"({ "Diagnostics": { "SlowMs": 2.5 } })").slow_ms == 2.5);
	CHECK(Parse(R"({ "Diagnostics": { "SlowMs": 0 } })").slow_ms == 0.1);
	CHECK(Parse(R"({ "VaultSkins": true })").vault_skins);
	constexpr auto jetpack = "Blueprint'/Game/Items/PrimalItemArmor_Tek_SulfurJetpack.PrimalItemArmor_Tek_SulfurJetpack'";
	constexpr auto thrall_glider = "Blueprint'/Game/LostColony/CoreBlueprints/Items/PrimalItemArmor_Glider_Thrall.PrimalItemArmor_Glider_Thrall'";
	CHECK(MatchesList(jetpack, d.accessory_gear) && !MatchesList(thrall_glider, d.accessory_gear)); // also without the setting
	CHECK(Parse(R"({ "AccessoryGearToKeep": [] })").accessory_gear.empty());
	CHECK(HasWarning(Parse(R"({ "AccessoryGearToKeep": "x" })"), "AccessoryGearToKeep"));
	CHECK(IsClassDisallowed("Class Disallowed") && !IsClassDisallowed("Not enough room to fit") && !IsClassDisallowed(""));
	CHECK(d.restored_retention_days == 7);
	CHECK(d.open_vault_max_age_days == 0);
	CHECK(d.vault_command == "/vault");
	CHECK(HasWarning(d, "ServerName"));

	const Settings s = Parse(R"({ "ServerName": " Island ", "VaultCommand": "items", "LeaseSeconds": 5, "MaxItemsPerTick": 9999,
		"Blocked": ["BeeHive", 3, ""], "Database": { "Port": "x", "Name": "lv" }, "StoreOnShutdown": true })");
	CHECK(s.server_name == "Island");
	CHECK(s.vault_command == "/items");
	CHECK(s.lease_seconds == 30);
	CHECK(s.max_items_per_tick == 500);
	CHECK(s.blocked.size() == 1);
	CHECK(s.db.port == 3306);
	CHECK(s.db.database == "lv");
	CHECK(HasWarning(s, "Database.Port"));
	CHECK(HasWarning(s, "LeaseSeconds"));
	CHECK(HasWarning(s, "StoreOnShutdown"));
	CHECK(!HasWarning(s, "ServerName"));
	CHECK(HasWarning(Parse("[]"), "not an object"));
}

static void TestClasses()
{
	CHECK(ShortClassName("BlueprintGeneratedClass /DinoDepot/Assets/Items/Dinoball/ItemDinoball.ItemDinoball_C") == "ItemDinoball");
	CHECK(ShortClassName("Blueprint'/Game/PrimalEarth/CoreBlueprints/Weapons/PrimalItemAmmo_TranqDart.PrimalItemAmmo_TranqDart'") == "PrimalItemAmmo_TranqDart");
	CHECK(ShortClassName("/Game/X/PrimalItem_Foo.PrimalItem_Foo_C") == "PrimalItem_Foo");
	CHECK(ShortClassName("ItemDinoball_C_2144740940") == "ItemDinoball");
	CHECK(ShortClassName("PrimalItem_WeaponEmptyCryopod") == "PrimalItem_WeaponEmptyCryopod");

	const std::vector<std::string> list = { "BeeHive", "PrimalItemDye" };
	CHECK(MatchesList("Blueprint'/Game/X/PrimalItemStructure_BeeHive.PrimalItemStructure_BeeHive'", list));
	CHECK(MatchesList("/Mod/BeeHive_CS.BeeHive_CS_C", list));
	CHECK(MatchesList("PrimalItemDye_Red_C_123", list));
	CHECK(!MatchesList("PrimalItemArmor_MetalShirt_C_1", list));
	CHECK(!MatchesList("anything", {}));
	// content-path entries match the full blueprint path, plain entries only the class name
	const std::vector<std::string> packs{ "/Game/Packs/AAA/" };
	CHECK(MatchesList("Blueprint'/Game/Packs/AAA/Skins/PrimalItemCostume_AAA_Turtle.PrimalItemCostume_AAA_Turtle'", packs));
	CHECK(!MatchesList("Blueprint'/Game/PrimalEarth/CoreBlueprints/Items/Armor/Skin/DearJane/PrimalItemCostume_AAA_Rex.PrimalItemCostume_AAA_Rex'", packs));
	CHECK(!MatchesList("Blueprint'/Game/Packs/Frontier/PrimalItemSkin_Rustler.PrimalItemSkin_Rustler'", std::vector<std::string>{ "Packs" }));

	CHECK(SlotCode(true, 3) == kSlotEquipped);
	CHECK(SlotCode(false, 3) == 3);
	CHECK(SlotCode(false, 10) == kSlotInventory);
	CHECK(SlotCode(false, -1) == kSlotInventory);
	CHECK(std::string(SlotName(99)) == "equipped");
	CHECK(std::string(SlotName(0)) == "hotbar");
	CHECK(std::string(SlotName(-1)) == "inventory");
}

static void TestOrder()
{
	std::vector<PendingItem> items(5);
	items[0] = { 10, 2, 200, -1, "", 1, "" };
	items[1] = { 11, 2, 200, 99, "", 1, "" };
	items[2] = { 5, 1, 100, -1, "", 1, "" };
	items[3] = { 6, 1, 100, 4, "", 1, "" };
	items[4] = { 7, 1, 100, 99, "", 1, "" };
	SortForRestore(items);
	CHECK(items[0].item_id == 7);  // oldest vault, equipped
	CHECK(items[1].item_id == 6);  // hotbar
	CHECK(items[2].item_id == 5);  // inventory
	CHECK(items[3].item_id == 11); // newer vault, equipped first
	CHECK(items[4].item_id == 10);
}

static void TestBlobs()
{
	CHECK(MakeBlobHeader(522, 1013).size() == kBlobHeaderSize);
	const auto h = ParseBlobHeader(MakeBlobHeader(522, 1013));
	CHECK(h && h->magic == kBlobMagic && h->format == 7 && h->ue4 == 522 && h->ue5 == 1013);
	CHECK(!ParseBlobHeader("short"));
	CHECK(!ParseBlobHeader(std::string(16, '\0')));

	// Same header bytes as imported rows.
	CHECK(HexEncode(MakeBlobHeader(522, 1013)) == "addebe01070000000a020000f5030000");

	BlobBuilder in;
	in.Int("SlotIndex", 2);
	in.Int("ItemStatValues", 7, true, 3);
	BlobBuilder nested;
	nested.Int("X", 1);
	in.Struct("ItemID", "ItemNetID", nested.Done().substr(kBlobHeaderSize));
	in.Str("CustomItemName", "S-Shinehorn Tamer Lynn II - Lvl 1659");
	in.Str("CrafterTribeName", "");
	const std::string blob = in.Done();
	CHECK(FindStrProperty(blob, "CustomItemName") == std::string("S-Shinehorn Tamer Lynn II - Lvl 1659"));
	CHECK(FindStrProperty(blob, "CrafterTribeName") == std::string());
	CHECK(!FindStrProperty(blob, "Missing"));
	CHECK(!FindStrProperty(blob.substr(0, blob.find("Tamer")), "CustomItemName")); // cut inside the value
	CHECK(!FindStrProperty("garbage", "CustomItemName"));
	std::string corrupt = blob;
	corrupt[kBlobHeaderSize] = '\x7f'; // first name length far too large
	CHECK(!FindStrProperty(corrupt, "CustomItemName"));
}

static std::string TypeBytes(const std::string& name, const std::string& inner_name = "")
{
	BlobBuilder t;
	t.b.clear();
	t.Name(name);
	WriteU32(t.b, inner_name.empty() ? 0u : 1u);
	if (!inner_name.empty()) { t.Name(inner_name); WriteU32(t.b, 0); }
	return t.b;
}

static void TestConvert()
{
	BlobBuilder old;
	old.Int("SlotIndex", 2);
	old.OldObj("LastOwnerPlayer", -1);
	old.OldObj("ItemSkinTemplate", 0, "", -1);
	old.OldObj("ItemCustomClass", 0, "", 42); // save-file id: dropped
	old.OldObj("ItemArchetype", 1, "BlueprintGeneratedClass /DinoDepot/Assets/Items/Dinoball/ItemDinoball.ItemDinoball_C");
	// Tagged struct holding an object, array of objects, native struct (raw), indexed property.
	BlobBuilder inner;
	inner.OldObj("Owner", 1, "BlueprintGeneratedClass /Game/X/Y.Y_C");
	inner.Int("Z", 5);
	old.Struct("CustomCosmeticAuthVars", "CustomCosmeticAdditionalSettings", inner.Done().substr(kBlobHeaderSize));
	std::string objs;
	WriteU32(objs, 2);
	WriteU32(objs, 1); WriteU32(objs, 9); objs += std::string("Class /A", 8); objs.push_back('\0');
	WriteU32(objs, static_cast<uint32_t>(-1));
	old.Raw("CustomDataObjects", "ArrayProperty", 1, TypeBytes("ObjectProperty"), objs);
	old.Raw("OriginalItemDropLocation", "StructProperty", 1, TypeBytes("Vector", "/Script/CoreUObject"), std::string(24, '\x01'), '\x08');
	old.Int("ItemStatValues", 7, true, 3);
	old.Str("CustomItemName", "Empty Dinoball");
	const std::string blob = old.Done();

	std::string error;
	const auto r = ConvertSaveArchiveObjects(blob, error);
	CHECK(r.has_value());
	if (!r) { std::cerr << "  convert: " << error << "\n"; return; }
	CHECK(r->converted == 3);
	CHECK(r->unresolved == 1);
	const auto h = ParseBlobHeader(r->blob);
	CHECK(h && h->magic == kBlobMagicText && h->format == 7 && h->ue4 == 522 && h->ue5 == 1013);
	CHECK(ObjectPath(r->blob, "ItemArchetype") == std::string("/DinoDepot/Assets/Items/Dinoball/ItemDinoball.ItemDinoball_C"));
	CHECK(ObjectPath(r->blob, "LastOwnerPlayer") == std::string());
	CHECK(ObjectPath(r->blob, "ItemSkinTemplate") == std::string());
	CHECK(ObjectPath(r->blob, "ItemCustomClass") == std::string());
	CHECK(FindStrProperty(r->blob, "CustomItemName") == std::string("Empty Dinoball"));
	CHECK(r->blob.find("Class /") == std::string::npos);   // every "Class /Path" became "/Path"
	CHECK(r->blob.find("/Game/X/Y.Y_C") != std::string::npos); // inside the struct
	CHECK(r->blob.find(std::string(24, '\x01')) != std::string::npos); // native struct untouched
	// Converting again is refused: the result is already in the text format.
	CHECK(!ConvertSaveArchiveObjects(r->blob, error));

	// Truncated or unknown object kinds fail instead of producing a bad row.
	CHECK(!ConvertSaveArchiveObjects(blob.substr(0, blob.size() - 20), error));
	BlobBuilder bad;
	bad.OldObj("ItemArchetype", 5);
	CHECK(!ConvertSaveArchiveObjects(bad.Done(), error));
}

static void TestJournal()
{
	Journal j;
	j.id = "Island-1-42";
	j.player_key = "0002841f112c4cee8f3c828460ba88ff";
	j.created_at = 1794018311;
	j.server_name = "Island";
	j.map_name = "TheIsland";
	j.session = "Island:1794000000:1234";
	j.items.push_back({ 99, "PrimalItemArmor_MetalShirt", 1, std::string("\x01\x00\xff", 3) });
	j.items.push_back({ -1, "Blueprint'/Game/X.X'", 201, "" });
	std::string error;
	const auto back = JournalFromJson(nlohmann::json::parse(JournalToJson(j).dump()), error);
	CHECK(back.has_value());
	CHECK(back && back->id == j.id && back->player_key == j.player_key && back->created_at == j.created_at);
	CHECK(back && back->items.size() == 2 && back->items[0].data == j.items[0].data && back->items[1].quantity == 201);
	CHECK(back && back->session == j.session);
	CHECK(back && back->travel_survivor_id == 0 && back->travel_return_at == 0);
	CHECK(back && back->survivor_id == 0); // older journals without an owner
	j.survivor_id = 771103246;
	const auto owned = JournalFromJson(nlohmann::json::parse(JournalToJson(j).dump()), error);
	CHECK(owned && owned->survivor_id == 771103246);
	j.survivor_id = 0;
	j.travel_survivor_id = UINT64_C(18446744073709551600);
	j.travel_return_at = j.created_at + 120;
	auto travel_json = JournalToJson(j);
	const auto staged = JournalFromJson(travel_json, error);
	CHECK(staged && staged->travel_survivor_id == j.travel_survivor_id && staged->travel_return_at == j.travel_return_at);
	CHECK(staged && !staged->death);
	j.death = true;
	const auto died = JournalFromJson(nlohmann::json::parse(JournalToJson(j).dump()), error);
	CHECK(died && died->death && died->travel_survivor_id == j.travel_survivor_id);
	j.death = false;
	j.items[0].pet = TravelPet{"/Game/Test/TestCreature.TestCreature", 42, UINT32_MAX, PetAttachment::SecondaryShoulder};
	auto pet_json = nlohmann::json::parse(JournalToJson(j).dump());
	const auto pet = JournalFromJson(pet_json, error);
	CHECK(pet && pet->items[0].pet && pet->items[0].pet->id1 == 42 && pet->items[0].pet->id2 == UINT32_MAX &&
		pet->items[0].pet->attachment == PetAttachment::SecondaryShoulder);
	CHECK(pet && pet->items[0].pet->recovering_since == 0 && !pet_json["Items"][0]["TravelPet"].contains("RecoveringSince"));
	{
		TravelPet companion{"/Game/Test/TestCreature.TestCreature", 42, 7, PetAttachment::Companion, 1798300000};
		auto recovering = TravelPetToJson(companion);
		auto read = TravelPetFromJson(recovering);
		CHECK(read && read->recovering_since == 1798300000);
		recovering["RecoveringSince"] = "x";
		read = TravelPetFromJson(recovering);
		CHECK(read && read->recovering_since == 0);
		recovering["RecoveringSince"] = -5;
		read = TravelPetFromJson(recovering);
		CHECK(read && read->recovering_since == 0);
	}
	j.travel_return_at = j.created_at;
	const auto logout_pet = JournalFromJson(JournalToJson(j), error);
	CHECK(logout_pet && logout_pet->travel_return_at == j.created_at && logout_pet->server_name == j.server_name &&
		logout_pet->travel_survivor_id == j.travel_survivor_id && logout_pet->items[0].pet.has_value());
	{
		const std::string item = "/Game/PrimalEarth/Items/Pod.Pod_C", actor = "/Game/Maps/B/B_WP.B_WP:PersistentLevel.Pawn_C_1";
		const auto field = [](const std::string& text) { return std::string("\x30\0\0\0", 4) + text + std::string(1, '\0'); };
		std::string blob = field(item) + field(actor) + field(item);
		const std::string original = blob;
		CHECK(BlankActorReferences(blob, [](const std::string&) { return true; }) == 0 && blob == original);
		std::string asked;
		CHECK(BlankActorReferences(blob, [&](const std::string& path) { asked = path; return false; }) == 1 && asked == actor);
		CHECK(blob == field(item) + field("/_" + actor.substr(2)) + field(item));
	}
	auto invalid = pet_json;
	invalid["Items"][0]["TravelPet"]["DinoID1"] = -1;
	CHECK(!JournalFromJson(invalid, error));
	invalid = pet_json;
	invalid["Items"][0]["TravelPet"]["Attachment"] = 4;
	CHECK(!JournalFromJson(invalid, error));
	pet_json.erase("TravelReturnAt");
	pet_json.erase("TravelSurvivorId");
	CHECK(!JournalFromJson(pet_json, error));
	travel_json.erase("TravelReturnAt");
	CHECK(!JournalFromJson(travel_json, error));
	CHECK(!JournalFromJson(nlohmann::json::parse(R"({"Version":2})"), error));
	CHECK(!JournalFromJson(nlohmann::json::parse(R"({"Version":1,"Id":"x"})"), error));
	CHECK(!JournalFromJson(nlohmann::json::parse(R"({"Version":1,"Id":"x","PlayerKey":"p","CreatedAt":1,"Items":[{"Slot":1,"Class":"c","Quantity":1,"Data":"zz"}]})"), error));
}

static void TestImport()
{
	CHECK(ClassifyImport(1, 'N', false) == ImportAs::Open);
	CHECK(ClassifyImport(1, 'N', true) == ImportAs::Held);
	CHECK(ClassifyImport(0, 'N', false) == ImportAs::Held);
	CHECK(ClassifyImport(1, 'S', false) == ImportAs::Skip);
	CHECK(ClassifyImport(0, 'S', true) == ImportAs::Skip);
	CHECK(ClassifyImport(2, 'N', false) == ImportAs::Skip);
	CHECK(IsSafeIdentifier("othervaults"));
	CHECK(IsSafeIdentifier("vault_table_2"));
	CHECK(!IsSafeIdentifier("asa vaults"));
	CHECK(!IsSafeIdentifier("x;DROP"));
	CHECK(!IsSafeIdentifier(""));
}

static void TestRetention()
{
	CHECK(RestoredPurgeBefore(1000000, 7) == 1000000 - 7 * 86400);
	CHECK(RestoredPurgeBefore(1000000, 0) == 0);
	CHECK(OpenExpireBefore(1000000, 0) == 0);
	CHECK(OpenExpireBefore(1000000, 1) == 1000000 - 86400);
}

static void TestTravelSave()
{
	using namespace std::chrono_literals;
	const TravelSaveTime first_claim{};
	CHECK(!TravelSaveBatchReady(first_claim + 2s, std::nullopt, std::nullopt));
	CHECK(!TravelSaveBatchReady(first_claim + 1999ms, first_claim, std::nullopt));
	CHECK(TravelSaveBatchReady(first_claim + 2s, first_claim, std::nullopt));
	CHECK(!TravelSaveBatchReady(first_claim + 31s, first_claim + 28s, first_claim + 2s));
	CHECK(TravelSaveBatchReady(first_claim + 32s, first_claim + 28s, first_claim + 2s));
	CHECK(!TravelSaveBatchReady(first_claim + 32s, std::nullopt, first_claim + 2s));

	CHECK(!ConfirmedTravelSave(8, 8, 7, 7, 100, 101)); // The write is visible before completion.
	CHECK(!ConfirmedTravelSave(8, 8, 7, 8, 100, 100)); // Completion is visible before the primary write.
	CHECK(ConfirmedTravelSave(8, 8, 7, 8, 100, 101));  // Both are confirmed on a later tick.
	CHECK(!ConfirmedTravelSave(8, 9, 7, 9, 100, 102)); // A newer save superseded the captured one.
	CHECK(!ConfirmedTravelSave(8, 8, 7, 8, 0, 101));
	CHECK(!ConfirmedTravelSave(8, 8, 7, 8, 100, 0));
	CHECK(TravelRecheckSeconds(true, true, 60) == 2);
	CHECK(TravelRecheckSeconds(true, false, 60) == 60);
	CHECK(TravelRecheckSeconds(false, true, 60) == 60);
}

static void TestBossPetRecovery()
{
	CHECK(!BossPetReadyToRestore(false, true, true, true, false, false));
	CHECK(!BossPetReadyToRestore(true, false, true, true, false, false));
	CHECK(!BossPetReadyToRestore(true, true, false, true, false, false));
	CHECK(!BossPetReadyToRestore(true, true, true, false, false, false));
	CHECK(BossPetReadyToRestore(true, true, true, true, false, false));
	CHECK(!BossPetReadyToRestore(true, true, true, false, true, false));
	CHECK(!BossPetReadyToRestore(true, true, false, false, true, true));
	CHECK(BossPetReadyToRestore(true, true, true, false, true, true));
}

static void CheckConfigFile(const std::string& path, bool shipped)
{
	std::ifstream f(path);
	if (!f) { std::cerr << "Can't open " << path << "\n"; ++g_failures; return; }
	Settings s;
	try { s = ParseSettings(nlohmann::json::parse(f, nullptr, true, true)); }
	catch (const std::exception& e) { std::cerr << path << ": " << e.what() << "\n"; ++g_failures; return; }
	for (const auto& w : s.warnings)
		if (w.find("ServerName") == std::string::npos) { std::cerr << path << ": warning: " << w << "\n"; ++g_failures; }
	if (!shipped) return;
	CHECK(s.db.database == "logoutvaults");
	CHECK(s.db.host == "127.0.0.1" && s.db.port == 3306 && !s.db.ssl);
	CHECK(s.server_name.empty());
	CHECK(s.save_file.empty());
	CHECK(s.travel_structure_blueprint.empty());
	CHECK(!s.travel_save_on_arrival);
	CHECK(!s.travel_prepare_pets && !s.travel_pet_trace_only && s.travel_companion_recovery == CompanionRecovery::Disabled);
	CHECK(s.store_on_logout && !s.store_on_shutdown && !s.vault_skins);
	CHECK(s.accessory_gear == Settings{}.accessory_gear);
	CHECK(!s.store_shoulder_pets_on_logout);
	CHECK(s.required_permission.empty());
	constexpr auto glider = "Blueprint'/Game/LostColony/CoreBlueprints/Items/PrimalItemArmor_Glider_Thrall.PrimalItemArmor_Glider_Thrall'";
	CHECK(s.travel_discard.size() == 23 && MatchesList("Blueprint'/Game/Packs/AAA/Skins/PrimalItemCostume_AAA_Turtle.PrimalItemCostume_AAA_Turtle'", s.travel_discard) &&
		MatchesList(glider, s.travel_discard));
	// Dragontopia's offering buff makes a missing offering item again, so a returned one would be a second one.
	constexpr auto offering = "Blueprint'/Game/Dragontopia/CoreBlueprints/Offerings/Fire/PrimalItem_Offering_Fire.PrimalItem_Offering_Fire'";
	CHECK(MatchesList(offering, s.travel_discard) && MatchesList(offering, s.blocked) && !MatchesList("PrimalItem_BossTribute_TitanDragon_C", s.blocked));
	CHECK(!MatchesList("PrimalItemResource_Element_C", s.blocked) && !MatchesList("PrimalItemTrophy_Rex_C", s.blocked));
	CHECK(s.blocked.size() == 31 && MatchesList(glider, s.blocked) && MatchesList("PrimalItem_WeaponJumpingSpider_C", s.blocked) &&
		MatchesList("PrimalItem_DinoCompanion_Whistle_YoungIceFox_C", s.blocked) &&
		!MatchesList("PrimalItem_EmptyDinoPod_CS", s.blocked) && !MatchesList("BeeHive_CS", s.blocked));
	CHECK(s.initial.size() == 4);
	CHECK(s.restored_retention_days == 7 && s.open_vault_max_age_days == 0);
	CHECK(s.lease_seconds == 120 && s.restore_delay_seconds == 5 && s.recheck_seconds == 60 && s.max_items_per_tick == 25);
	CHECK(s.vault_command == "/vault");
	CHECK(s.slow_ms == 50.0);
	CHECK(!s.verbose_travel_logging);
	CHECK(s.import.database.empty() && s.import.vault_table.empty() && s.import.item_table.empty());
	CHECK(s.messages.sender == "[LogoutVaults]");
	CHECK(s.messages.partial.find("{command}") != std::string::npos);
	CHECK(s.messages.blocked_here.find("{map}") != std::string::npos);
}

static void TestVoidDeath()
{
	CHECK(IsVoidBuffClass("Buff_VoidDetected_C"));
	CHECK(IsVoidBuffClass("/Game/Dragontopia/Environment/Gameplay/Buff_VoidDetected.Buff_VoidDetected_C"));
	CHECK(!IsVoidBuffClass("Buff_DragonTopiaRescue_C") && !IsVoidBuffClass("Buff_FloatWhenDead_C") && !IsVoidBuffClass(""));
	CHECK(IsVoidBagClass("InventoryDrop_Balloon_C") && IsVoidBagClass("DeathItemCache_Balloon_C"));
	CHECK(!IsVoidBagClass("DeathItemCache_PlayerDeath_C") && !IsVoidBagClass("DeathItemCache_C"));
	CHECK(!IsVoidBagClass("StorageBox_Balloon_C") && !IsVoidBagClass(""));
	CHECK(Settings{}.death.void_keeps_everything);
	const auto off = ParseSettings(nlohmann::json::parse(R"({"ServerName":"A","DeathRecovery":{"VoidKeepsEverything":false}})"));
	CHECK(!off.death.void_keeps_everything);
	const auto pets = [](const char* death) { return ParseSettings(nlohmann::json{ {"ServerName", "A"},
		{"DeathRecovery", nlohmann::json::parse(death)} }).death.KeepsShoulderPets(); };
	CHECK(pets(R"({"Enabled":true})"));
	CHECK(!pets(R"({"Enabled":false})"));
	CHECK(!pets(R"({"Enabled":true,"VoidKeepsEverything":false})"));
	CHECK(pets(R"({"Enabled":true,"VoidKeepsEverything":false,"ShoulderPetGroups":["Patrons"]})"));
}

int main(int argc, char** argv)
{
	TestText();
	TestKeys();
	TestSettings();
	TestTravelSave();
	TestBossPetRecovery();
	TestClasses();
	TestOrder();
	TestBlobs();
	TestConvert();
	TestJournal();
	TestImport();
	TestRetention();
	TestVoidDeath();
	if (argc > 1)
		CheckConfigFile(argv[1], argc > 2 && std::string(argv[2]) == "--shipped");
	std::cout << g_checks << " checks, " << g_failures << " failed\n";
	return g_failures == 0 ? 0 : 1;
}
