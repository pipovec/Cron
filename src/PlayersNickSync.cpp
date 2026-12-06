/*
 * PlayersNickSync - synchronizacia nickov hracov, ktorych nekontroluje program Players
 *
 * Players (CS, DE, ALL) meni nick len clenom klanov, ktore spracuva. Nick sa tak nikdy neaktualizuje
 * hracom, ktori:
 *   - su mimo klanu (clan_id = 0 alebo NULL), alebo
 *   - su v klane, ktory Players nespracuva (klan nie je v clan_all alebo je v clan_all_empty).
 * Tento program pre nich porovna nick v players_all s WoT API (/account/info/) a rozdiely opravi
 * cez PlayerNick::SyncNick (uvolni nick u inych uctov, historia do players_nick, novy nick).
 *
 * Ucty v players_dead sa preskakuju. Ucty, ktore API vrati ako neexistujuce, sa len spocitaju
 * (nemaze ich - na to je PlayersNickCheck a delete_dead_players.sh). Ucty bez odpovede API sa neriesia.
 *
 * Aby jeden beh nezatazil API (stovky tisic uctov), kontroluje sa len jeden z N dielov
 * (account_id % N = diel; diel sa striedia podla dna v roku), takze vsetky ucty prejdu raz za N dni.
 *
 * Premenne prostredia:
 *   NICKSYNC_APPLY  1 = zapisat zmeny (default: len report)
 *   NICKSYNC_DAYS   pocet dielov N (default 7; 1 = vsetky ucty naraz)
 *   NICKSYNC_SLICE  konkretny diel 0..N-1 (default: den v roku % N)
 *   NICKSYNC_LIMIT  najviac N uctov (test), 0 = vsetky
 *
 * Navratovy kod: 0 ok, 1 chyba DB alebo API.
 */

#include <cstdlib>
#include <ctime>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "./lib/CronLog.h"
#include "./lib/PlayerNick.h"
#include "./lib/Pgsql.h"
#include "./lib/SendCurl.h"

using json = nlohmann::json;

namespace
{
struct Account
{
    long long id = 0;
    std::string nick_db;
    bool nick_null = false;
    bool fetched = false;
    bool exists = false;
    std::string nick_api;
};

long long EnvLL(const char *name, long long def)
{
    const char *v = std::getenv(name);
    return (v != nullptr && *v != '\0') ? std::atoll(v) : def;
}

int Run(std::string &info)
{
    const bool apply = EnvLL("NICKSYNC_APPLY", 0) == 1;
    const long long days = std::max(1LL, EnvLL("NICKSYNC_DAYS", 7));
    const long long limit = EnvLL("NICKSYNC_LIMIT", 0);

    std::time_t now = std::time(nullptr);
    std::tm lt;
    localtime_r(&now, &lt);
    const long long slice = EnvLL("NICKSYNC_SLICE", lt.tm_yday % days) % days;

    Pgsql db;
    PGconn *conn = db.Get();
    if (conn == nullptr || PQstatus(conn) != CONNECTION_OK)
    {
        std::cerr << "Bez spojenia s databazou" << std::endl;
        info = "CHYBA: bez spojenia s databazou";
        return 1;
    }

    // Hraci, ktorych Players nekontroluje: mimo klanu alebo v klane, ktory Players nespracuva
    std::string sql =
        "SELECT p.account_id, COALESCE(p.nickname, ''), (p.nickname IS NULL) FROM players_all p "
        "WHERE (p.clan_id IS NULL OR p.clan_id = 0 OR NOT EXISTS (SELECT 1 FROM clan_all c WHERE c.clan_id = p.clan_id "
        "AND NOT EXISTS (SELECT 1 FROM clan_all_empty e WHERE e.clan_id = c.clan_id))) "
        "AND NOT EXISTS (SELECT 1 FROM players_dead d WHERE d.account_id = p.account_id) "
        "AND p.account_id % " + std::to_string(days) + " = " + std::to_string(slice) +
        " ORDER BY p.account_id" + (limit > 0 ? " LIMIT " + std::to_string(limit) : "");

    PGresult *result = PQexec(conn, sql.c_str());
    if (PQresultStatus(result) != PGRES_TUPLES_OK)
    {
        std::cerr << "Chyba SELECT: " << PQresultErrorMessage(result) << std::endl;
        PQclear(result);
        info = "CHYBA: SELECT hracov";
        return 1;
    }
    std::vector<Account> acc;
    for (int i = 0; i < PQntuples(result); i++)
    {
        Account a;
        a.id = std::atoll(PQgetvalue(result, i, 0));
        a.nick_db = PQgetvalue(result, i, 1);
        a.nick_null = PQgetvalue(result, i, 2)[0] == 't';
        acc.push_back(a);
    }
    PQclear(result);

    std::cout << "Diel " << slice << "/" << days << ", uctov na kontrolu: " << acc.size()
              << (apply ? " (rezim APPLY)" : " (len report)") << std::endl;

    SendCurl send;
    bool api_error = false;
    for (size_t begin = 0; begin < acc.size(); begin += 100)
    {
        size_t end = std::min(begin + 100, acc.size());
        std::string ids;
        for (size_t i = begin; i < end; i++)
            ids += (i > begin ? "," : "") + std::to_string(acc[i].id);

        std::string raw;
        try
        {
            raw = send.SendWOT("/account/info/", "&fields=nickname&account_id=" + ids);
        }
        catch (const std::string &e)
        {
            std::cerr << "API chyba: " << e << std::endl;
            api_error = true;
            continue;
        }
        catch (const std::exception &e)
        {
            std::cerr << "API chyba: " << e.what() << std::endl;
            api_error = true;
            continue;
        }

        json js = json::parse(raw, nullptr, false);
        if (js.is_discarded() || !js.is_object() || js.value("status", "") != "ok" || !js.contains("data") ||
            !js["data"].is_object())
        {
            std::cerr << "Neplatna odpoved API pre davku od " << acc[begin].id << std::endl;
            api_error = true;
            continue;
        }

        for (size_t i = begin; i < end; i++)
        {
            auto it = js["data"].find(std::to_string(acc[i].id));
            if (it == js["data"].end())
                continue;
            acc[i].fetched = true;
            if (it->is_object() && it->contains("nickname") && (*it)["nickname"].is_string())
            {
                acc[i].exists = true;
                acc[i].nick_api = (*it)["nickname"].get<std::string>();
            }
        }
    }

    long long same = 0, differ = 0, gone = 0, no_reply = 0, written = 0, skipped = 0, db_err = 0;
    for (const Account &a : acc)
    {
        if (!a.fetched)
        {
            no_reply++;
            continue;
        }
        if (!a.exists)
        {
            gone++;
            continue;
        }
        if (!a.nick_null && a.nick_api == a.nick_db)
        {
            same++;
            continue;
        }
        differ++;
        if (differ <= 10)
            std::cout << "  " << a.id << "  " << (a.nick_null ? "(NULL)" : a.nick_db) << " -> " << a.nick_api << "\n";
        if (!apply)
            continue;
        bool changed = false;
        if (!PlayerNick::SyncNick(conn, static_cast<int>(a.id), a.nick_db, a.nick_null, a.nick_api, &changed))
            db_err++;
        else if (changed)
            written++;
        else
            skipped++;
    }

    std::cout << "Zhodne " << same << ", ine nicky " << differ << ", neexistuje " << gone << ", bez odpovede "
              << no_reply << std::endl;
    if (apply)
        std::cout << "Zapisane: " << written << ", preskocene (zmenene medzitym) " << skipped << ", chyby DB "
                  << db_err << std::endl;
    else
        std::cout << "Rezim len report: nic sa nezapisovalo (zapis: NICKSYNC_APPLY=1)." << std::endl;

    info = std::string("OK diel ") + std::to_string(slice) + "/" + std::to_string(days) + ", uctov " +
           std::to_string(acc.size()) + ", ine " + std::to_string(differ) + ", zapisane " + std::to_string(written) +
           ", neexistuje " + std::to_string(gone) + ", bez odpovede " + std::to_string(no_reply) +
           (apply ? "" : " (report)");
    if (api_error || db_err > 0)
    {
        info = "CHYBA " + info;
        return 1;
    }
    return 0;
}
} // namespace

int main()
{
    CronLog::ScopedRun cron_log("cplusplus:PlayersNickSync");
    std::string info = "OK";
    int rc = Run(info);
    if (rc != 0 && info == "OK")
        info = "CHYBA: rc=" + std::to_string(rc);
    cron_log.SetInfo(info);
    return rc;
}
