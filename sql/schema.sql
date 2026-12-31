-- LogoutVaults tables. The plugin creates them itself on first start (same definitions as
-- ASA/src/Schema.h and ASE/src/Schema.h); this file is for reference or manual setup.
-- One database per cluster, e.g. CREATE DATABASE logoutvaults CHARACTER SET utf8mb4;

CREATE TABLE IF NOT EXISTS lv_vault (
  id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY,
  player_key VARCHAR(64) NOT NULL,              -- EOS ID (ASA, lower case) or SteamID64 (ASE)
  survivor_id BIGINT UNSIGNED NULL,             -- character (player data ID) the items belong to; NULL = any (older vaults)
  state ENUM('pending_save','open','held','restored','dismissed','rolled_back','expired') NOT NULL,
  created_at BIGINT NOT NULL,                   -- unix seconds
  closed_at BIGINT NULL,
  server_name VARCHAR(64) NOT NULL DEFAULT '',  -- source map identity, also used by ASA travel stages
  map_name VARCHAR(64) NOT NULL DEFAULT '',
  session VARCHAR(96) NOT NULL DEFAULT '',      -- server session that wrote it
  journal_id VARCHAR(96) NULL,
  lease_owner VARCHAR(96) NULL,                 -- server session returning it right now
  lease_until BIGINT NULL,
  source ENUM('logout','shutdown','import') NOT NULL,
  source_vault_id INT NULL,                     -- imported: id in the old vault table
  note VARCHAR(255) NOT NULL DEFAULT '',
  returning_on VARCHAR(96) NULL,                -- server session that returned items its world save doesn't have yet
  UNIQUE KEY uq_journal (journal_id),
  UNIQUE KEY uq_source (source_vault_id),
  KEY idx_player_state (player_key, state),
  KEY idx_state_closed (state, closed_at),
  KEY idx_server_state (server_name, state)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS lv_item (
  id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY,
  vault_id BIGINT NOT NULL,
  slot SMALLINT NOT NULL DEFAULT -1,            -- -1 inventory, 0-9 hotbar, 99 equipped
  class_path VARCHAR(512) NOT NULL DEFAULT '',
  quantity INT NOT NULL DEFAULT 1,
  data LONGBLOB NULL,                           -- serialized item; NULL = rebuild from class_path + quantity
  state ENUM('pending','restored') NOT NULL DEFAULT 'pending',
  restored_at BIGINT NULL,
  attempts INT NOT NULL DEFAULT 0,
  last_error VARCHAR(255) NULL,
  KEY idx_vault_state (vault_id, state),
  CONSTRAINT fk_item_vault FOREIGN KEY (vault_id) REFERENCES lv_vault (id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- ASA travel staging. The item payload and save/restore state remain in the vault tables.
CREATE TABLE IF NOT EXISTS lv_travel_stage (
  vault_id BIGINT NOT NULL PRIMARY KEY,
  survivor_id BIGINT UNSIGNED NOT NULL,
  return_at BIGINT NOT NULL,
  restore_server VARCHAR(64) NULL,
  CONSTRAINT fk_travel_vault FOREIGN KEY (vault_id) REFERENCES lv_vault (id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- Staged items whose class could not be loaded on arrival are recoverable on their source.
CREATE TABLE IF NOT EXISTS lv_travel_item_source (
  item_id BIGINT NOT NULL PRIMARY KEY,
  CONSTRAINT fk_travel_source_item FOREIGN KEY (item_id) REFERENCES lv_item (id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- Submission and boss recovery state for a pet travel stage.
CREATE TABLE IF NOT EXISTS lv_travel_pet_stage (
  vault_id BIGINT NOT NULL PRIMARY KEY,
  submitted_at BIGINT NOT NULL DEFAULT 0,
  boss_hold TINYINT NOT NULL DEFAULT 0,
  CONSTRAINT fk_pet_stage FOREIGN KEY (vault_id) REFERENCES lv_travel_stage (vault_id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- Original creature identity and mode for each staged filled cryopod.
CREATE TABLE IF NOT EXISTS lv_travel_pet (
  item_id BIGINT NOT NULL PRIMARY KEY,
  metadata TEXT NOT NULL,
  CONSTRAINT fk_travel_pet_item FOREIGN KEY (item_id) REFERENCES lv_item (id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;
