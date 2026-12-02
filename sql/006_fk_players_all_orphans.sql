-- FK na players_all pre tabulky, ktore ho nemali (spustene 2026-12-02).
--
-- Bez FK sa pri mazani mrtvych uctov (delete_dead_players.sh -> DELETE FROM players_all)
-- data v tychto tabulkach nezmazali a ostali "osirele" (player_vehicle_stat 2,0 mil. riadkov /
-- 47 875 uctov, players_clan 6 213 riadkov). Najprv sa jednorazovo zmazu, potom pribudne FK
-- s ON DELETE CASCADE ako pri ostatnych tabulkach (members_role, players_stat_all, wn8player ...).
--
-- FK sa pridava NOT VALID a overuje az v druhom kroku: VALIDATE neblokuje zapisy do players_all
-- ani do player_vehicle_stat (129 mil. riadkov).
--
-- Zamerne BEZ FK:
--   player_rating            archiv 2013-2014, 59 777 riadkov uctov, ktore uz v players_all nie su
--   users, posts, password_resets, searching_clan
--                            data webovych aplikacii; CASCADE by mazal pouzivatelov a insert hraca,
--                            ktory este nie je v players_all, by zlyhal
--   players_dead, deleted_accounts_wg
--                            zoznamy zmazanych uctov - musia prezit zmazanie z players_all
--   *_backup_*, players_all_tmp  zalohy / docasne tabulky
--
-- Spustat: psql -d clan -X -v ON_ERROR_STOP=1 -f sql/006_fk_players_all_orphans.sql

-- 1) Zmazanie osirelych riadkov a FK (NOT VALID) v jednej transakcii,
--    aby medzi DELETE a FK nevznikli nove osirele riadky.
BEGIN;

DELETE FROM player_vehicle_stat v
WHERE NOT EXISTS (SELECT 1 FROM players_all p WHERE p.account_id = v.account_id);

DELETE FROM players_clan c
WHERE NOT EXISTS (SELECT 1 FROM players_all p WHERE p.account_id = c.account_id);

DELETE FROM nabor_new n
WHERE NOT EXISTS (SELECT 1 FROM players_all p WHERE p.account_id = n.account_id);

ALTER TABLE player_vehicle_stat
    ADD CONSTRAINT player_vehicle_stat_account_id_fkey FOREIGN KEY (account_id)
    REFERENCES players_all (account_id) ON UPDATE CASCADE ON DELETE CASCADE NOT VALID;

ALTER TABLE players_clan
    ADD CONSTRAINT players_clan_account_id_fkey FOREIGN KEY (account_id)
    REFERENCES players_all (account_id) ON UPDATE CASCADE ON DELETE CASCADE NOT VALID;

ALTER TABLE nabor_new
    ADD CONSTRAINT nabor_new_account_id_fkey FOREIGN KEY (account_id)
    REFERENCES players_all (account_id) ON UPDATE CASCADE ON DELETE CASCADE NOT VALID;

COMMIT;

-- 2) Overenie existujucich riadkov (nove riadky FK kontroluje uz od kroku 1).
ALTER TABLE player_vehicle_stat VALIDATE CONSTRAINT player_vehicle_stat_account_id_fkey;
ALTER TABLE players_clan VALIDATE CONSTRAINT players_clan_account_id_fkey;
ALTER TABLE nabor_new VALIDATE CONSTRAINT nabor_new_account_id_fkey;
