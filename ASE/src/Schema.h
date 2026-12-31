#pragma once

// Tables the plugin uses, created on first start if they don't exist (CREATE TABLE IF NOT EXISTS, so
// running them every start is harmless). Same definitions as sql/schema.sql in the repository root.
//
// lv_vault.state:
//   pending_save  written at logout; becomes open once this map has saved the world without the items
//   open          waiting for the player; returned on any map
//   held          not returned automatically (imported stranded vaults); an admin releases or dismisses it
//   restored      every item went back to the player; purged after RestoredRetentionDays
//   dismissed     closed by an admin without returning it; purged like restored
//   rolled_back   the map stopped before saving, so the items are still on the character in the save
//   expired       older than OpenVaultMaxAgeDays

namespace LogoutVaults
{
	inline const char* const kSchema[] = {
		"CREATE TABLE IF NOT EXISTS lv_vault ("
		" id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY,"
		" player_key VARCHAR(64) NOT NULL,"
		" state ENUM('pending_save','open','held','restored','dismissed','rolled_back','expired') NOT NULL,"
		" created_at BIGINT NOT NULL,"
		" closed_at BIGINT NULL,"
		" server_name VARCHAR(64) NOT NULL DEFAULT '',"
		" map_name VARCHAR(64) NOT NULL DEFAULT '',"
		" session VARCHAR(96) NOT NULL DEFAULT '',"
		" journal_id VARCHAR(96) NULL,"
		" lease_owner VARCHAR(96) NULL,"
		" lease_until BIGINT NULL,"
		" source ENUM('logout','shutdown','import') NOT NULL,"
		" source_vault_id INT NULL,"
		" note VARCHAR(255) NOT NULL DEFAULT '',"
		" UNIQUE KEY uq_journal (journal_id),"
		" UNIQUE KEY uq_source (source_vault_id),"
		" KEY idx_player_state (player_key, state),"
		" KEY idx_state_closed (state, closed_at),"
		" KEY idx_server_state (server_name, state)"
		" ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci",

		// Owner check (2026-12-10): a vault returns only to the character it was taken from. NULL = older vault,
		// returned to any character of the same player as before.
		"ALTER TABLE lv_vault ADD COLUMN IF NOT EXISTS survivor_id BIGINT UNSIGNED NULL AFTER player_key",

		// Returned items count only once the map has saved the world with them (2026-12-24). Until then this is the
		// server session that handed them out, and no other map may return the vault.
		"ALTER TABLE lv_vault ADD COLUMN IF NOT EXISTS returning_on VARCHAR(96) NULL",

		"CREATE TABLE IF NOT EXISTS lv_item ("
		" id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY,"
		" vault_id BIGINT NOT NULL,"
		" slot SMALLINT NOT NULL DEFAULT -1,"
		" class_path VARCHAR(512) NOT NULL DEFAULT '',"
		" quantity INT NOT NULL DEFAULT 1,"
		" data LONGBLOB NULL,"
		" state ENUM('pending','restored') NOT NULL DEFAULT 'pending',"
		" restored_at BIGINT NULL,"
		" attempts INT NOT NULL DEFAULT 0,"
		" last_error VARCHAR(255) NULL,"
		" KEY idx_vault_state (vault_id, state),"
		" CONSTRAINT fk_item_vault FOREIGN KEY (vault_id) REFERENCES lv_vault (id) ON DELETE CASCADE"
		" ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci",

		"CREATE TABLE IF NOT EXISTS lv_travel_stage ("
		" vault_id BIGINT NOT NULL PRIMARY KEY,"
		" survivor_id BIGINT UNSIGNED NOT NULL,"
		" return_at BIGINT NOT NULL,"
		" restore_server VARCHAR(64) NULL,"
		" CONSTRAINT fk_travel_vault FOREIGN KEY (vault_id) REFERENCES lv_vault (id) ON DELETE CASCADE"
		" ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci",

		"CREATE TABLE IF NOT EXISTS lv_travel_item_source ("
		" item_id BIGINT NOT NULL PRIMARY KEY,"
		" CONSTRAINT fk_travel_source_item FOREIGN KEY (item_id) REFERENCES lv_item (id) ON DELETE CASCADE"
		" ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci",

		"CREATE TABLE IF NOT EXISTS lv_travel_pet_stage ("
		" vault_id BIGINT NOT NULL PRIMARY KEY,"
		" submitted_at BIGINT NOT NULL DEFAULT 0,"
		" boss_hold TINYINT NOT NULL DEFAULT 0,"
		" CONSTRAINT fk_pet_stage FOREIGN KEY (vault_id) REFERENCES lv_travel_stage (vault_id) ON DELETE CASCADE"
		" ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci",

		"CREATE TABLE IF NOT EXISTS lv_travel_pet ("
		" item_id BIGINT NOT NULL PRIMARY KEY,"
		" metadata TEXT NOT NULL,"
		" CONSTRAINT fk_travel_pet_item FOREIGN KEY (item_id) REFERENCES lv_item (id) ON DELETE CASCADE"
		" ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci",
	};
}
