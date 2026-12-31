-- Optional: remove a player's vaults when their tribe has decayed, by watching the decay plugin's
-- database. Works in tandem with that database: its row for a player gets decayday = -2 once the tribe
-- has decayed out.
--
-- Replace decaydb.decay_table with the decay database and table, and logoutvaults with this plugin's
-- database (Database.Name in config.json). Items go with their vaults (foreign key, ON DELETE CASCADE).
-- Every vault of the player is removed, including returned ones kept for RestoredRetentionDays.

DELIMITER $$
CREATE TRIGGER lv_remove_decayed_vaults
AFTER UPDATE ON decaydb.decay_table
FOR EACH ROW
BEGIN
    IF NEW.decayday = -2 AND OLD.decayday <> -2 THEN
        DELETE FROM logoutvaults.lv_vault
        WHERE player_key = LOWER(NEW.EOS_ID);
    END IF;
END$$
DELIMITER ;
