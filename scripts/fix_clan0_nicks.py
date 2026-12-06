#!/usr/bin/env python3
"""
Oprava zastaranych nickov hracov s clan_id = 0 (mimo klanu) v players_all.

Program Players meni nick len hracom, ktori su v klane. Hrac, ktory klan opustil (clan_id = 0), ma
v players_all stary nick, kym nanho nenarazi PlayersNickCheck (len pri duplicite). Tento skript
porovna nick v DB s WoT API (/account/info/) a rozdiely opravi rovnako ako lib/PlayerNick.cpp:
  1. nick, ktory sa ma zapisat, sa uvolni u inych uctov (historia do players_nick, nickname = NULL),
  2. starý nick uctu sa zapise do players_nick (ak nebol NULL),
  3. players_all.nickname = novy nick.

Verdikty: PREMENOVANY (iny nick), BEZ_NICKU (v DB NULL, API ma nick), NEEXISTUJE (API null - len sa
vypise, nic sa nemaze; to robi PlayersNickCheck + delete_dead_players.sh), CHYBA (bez odpovede - nic sa nerobi).

Predvolene SUCHY BEH: kazda davka sa vykona a vrati (ROLLBACK). Zapis az s APPLY=1:
    APPLY=1 scripts/fix_clan0_nicks.py
INPUT=subor.tsv: namiesto API sa cita report (account_id, verdikt, nick_db, nick_api; riadky PREMENOVANY a
BEZ_NICKU) - API sa nevola. Zapis je chraneny: ucet sa zmeni len ak ma v DB stale nick_db z reportu (alebo NULL).
Premenne: LIMIT=N (len prvych N uctov, test), PSQL_CONN, WOT_APP_ID (inak WG_APPLICATION_ID z .env).

Zapis meni riadok len ak ma stale clan_id = 0 a nick je rovnaky ako pri kontrole (alebo NULL po uvolneni
v tej istej davke); inak sa ucet preskoci ako "zmenene medzitym".
"""
import json
import os
import re
import subprocess
import sys
import time
import urllib.parse
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CONN = os.environ.get("PSQL_CONN", "host=/var/run/postgresql dbname=clan")
APPLY = os.environ.get("APPLY", "0") == "1"
LIMIT = int(os.environ.get("LIMIT", "0") or 0)
API = "https://api.worldoftanks.eu/wot/account/info/"
BATCH = 100


def app_id():
    if os.environ.get("WOT_APP_ID"):
        return os.environ["WOT_APP_ID"]
    try:
        with open(os.path.join(ROOT, ".env"), encoding="utf-8") as f:
            for line in f:
                m = re.match(r'\s*(?:export\s+)?WG_APPLICATION_ID\s*=\s*["\']?([^"\'\s]+)', line)
                if m:
                    return m.group(1)
    except OSError:
        pass
    sys.exit("Nenasiel som WG_APPLICATION_ID v .env (alebo nastav WOT_APP_ID)")


def psql(sql, tuples=True):
    r = subprocess.run(["psql", CONN, "-AtXq", "-F", "\t", "-v", "ON_ERROR_STOP=1"], input=sql,
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("psql chyba: " + r.stderr.strip())
    return r.stdout


def fetch(ids, key):
    q = urllib.parse.urlencode({"application_id": key, "fields": "nickname", "account_id": ",".join(map(str, ids))})
    for attempt in range(5):
        try:
            with urllib.request.urlopen(API + "?" + q, timeout=30) as resp:
                js = json.load(resp)
            if js.get("status") == "ok" and isinstance(js.get("data"), dict):
                return js["data"]
            print("  neplatna odpoved:", str(js)[:200], file=sys.stderr)
        except Exception as e:
            print("  API chyba:", e, file=sys.stderr)
        time.sleep(10 * (attempt + 1))
    return None


def lit(v):
    return "'" + str(v).replace("'", "''") + "'"


def apply_batch(items):
    """items: [(account_id, nick_db_or_None, nick_api)] - jedna transakcia."""
    sql = ["BEGIN;"]
    for a, old, new in items:
        sql.append(  # 1. uvolnenie nicku u inych uctov
            f"WITH freed AS (UPDATE players_all SET nickname = NULL WHERE nickname = {lit(new)} "
            f"AND account_id <> {a} RETURNING account_id) "
            f"INSERT INTO players_nick (account_id, nick) SELECT account_id, {lit(new)} FROM freed;")
        sql.append(  # 2. historia stareho nicku + 3. novy nick; len ak sa ucet medzitym nezmenil
            f"WITH cur AS (SELECT nickname FROM players_all WHERE account_id = {a} AND clan_id = 0 "
            f"AND (nickname IS NULL OR nickname = {lit(old) if old else 'NULL'}) FOR UPDATE), "
            f"hist AS (INSERT INTO players_nick (account_id, nick) SELECT {a}, nickname FROM cur "
            f"WHERE nickname IS NOT NULL) "
            f"UPDATE players_all SET nickname = {lit(new)} WHERE account_id = {a} AND EXISTS (SELECT 1 FROM cur);")
    sql.append("COMMIT;" if APPLY else "ROLLBACK;")
    psql("\n".join(sql))


def main():
    inp = os.environ.get("INPUT")
    if inp:
        todo = []
        with open(inp, encoding="utf-8") as f:
            for line in f:
                c = line.rstrip("\n").split("\t")
                if len(c) >= 4 and c[1] in ("PREMENOVANY", "BEZ_NICKU") and c[3]:
                    todo.append((int(c[0]), c[2] or None, c[3]))
        if LIMIT:
            todo = todo[:LIMIT]
        print(f"Z reportu {inp}: {len(todo)} uctov na opravu  (rezim: {'APPLY' if APPLY else 'SUCHY BEH'})")
        for t in todo[:5]:
            print("  priklad:", t)
        for i in range(0, len(todo), 50):
            apply_batch(todo[i:i + 50])
        print(f"{'Zapisanych' if APPLY else 'Suchy beh - overenych (ROLLBACK)'}: {len(todo)}")
        if not APPLY:
            print("Suchy beh - nic sa nezmenilo. Zapis: APPLY=1 INPUT=... scripts/fix_clan0_nicks.py")
        return

    key = app_id()
    rows = psql("SELECT account_id, COALESCE(nickname,'') FROM players_all WHERE clan_id = 0 "
                "AND account_id NOT IN (SELECT account_id FROM players_dead) ORDER BY account_id"
                + (f" LIMIT {LIMIT}" if LIMIT else "")).splitlines()
    acc = [(int(r.split("\t")[0]), r.split("\t")[1]) for r in rows if r]
    print(f"Uctov s clan_id = 0: {len(acc)}  (rezim: {'APPLY' if APPLY else 'SUCHY BEH'})")

    stats = dict(ok=0, renamed=0, filled=0, gone=0, err=0, applied=0)
    todo, gone, errs = [], [], []
    for i in range(0, len(acc), BATCH):
        b = acc[i:i + BATCH]
        data = fetch([a for a, _ in b], key)
        if data is None:
            stats["err"] += len(b)
            errs += [a for a, _ in b]
            continue
        for a, n in b:
            v = data.get(str(a), "MISSING")
            if v == "MISSING":
                stats["err"] += 1
                errs.append(a)
            elif v is None:
                stats["gone"] += 1
                gone.append(a)
            elif not v.get("nickname"):
                stats["err"] += 1
                errs.append(a)
            elif v["nickname"] == n:
                stats["ok"] += 1
            else:
                stats["filled" if n == "" else "renamed"] += 1
                todo.append((a, n or None, v["nickname"]))
        time.sleep(0.1)

    print({k: v for k, v in stats.items() if k != "applied"})
    for t in todo[:5]:
        print("  priklad:", t)
    for i in range(0, len(todo), 50):
        apply_batch(todo[i:i + 50])
        stats["applied"] += len(todo[i:i + 50])
    print(f"{'Zapisanych' if APPLY else 'Suchy beh - overenych (ROLLBACK)'}: {stats['applied']}")
    if errs:
        print(f"BEZ ODPOVEDE: {len(errs)}, account_id: {errs[:300]}")
    if gone:
        print(f"NEEXISTUJE (nic sa nemazalo): {len(gone)}, prvych 10: {gone[:10]}")
    if not APPLY:
        print("Suchy beh - nic sa nezmenilo. Zapis: APPLY=1 scripts/fix_clan0_nicks.py")


if __name__ == "__main__":
    main()
