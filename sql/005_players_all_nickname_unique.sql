-- Unikatny nick v players_all (spustene 2026-11-25).
--
-- Predpoklad: ziadne duplicitne nicky (zapis cez lib/PlayerNick uvolni nick pred priradenim
-- inemu uctu, PlayersNickCheck opravuje kolizie). Kontrola pred spustenim (ma vratit 0):
--   SELECT count(*) FROM (SELECT nickname FROM players_all WHERE nickname IS NOT NULL
--                         GROUP BY 1 HAVING count(*) > 1) x;
--
-- CONCURRENTLY nebezi v transakcii - spustat po prikazoch, napr. psql -f bez --single-transaction.
-- Ak CREATE zlyha, ostane neplatny index: DROP INDEX CONCURRENTLY players_all_nickname_uniq; a znova.

CREATE UNIQUE INDEX CONCURRENTLY IF NOT EXISTS players_all_nickname_uniq ON players_all (nickname);

-- Povodny neunikatny index je zbytocny, vyhladavanie podla nicku pouziva unikatny.
DROP INDEX CONCURRENTLY IF EXISTS players_all_nickname_idx;
