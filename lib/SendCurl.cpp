#include "./SendCurl.h"
#include <nlohmann/json.hpp>
#include <iostream>
#include <stdlib.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <thread>
#include <mutex>

// Limity v sekundach. Prepisatelne pri kompilacii (-DSENDCURL_TIMEOUT_SEC=...), pouziva test.
#ifndef SENDCURL_CONNECT_TIMEOUT_SEC
#define SENDCURL_CONNECT_TIMEOUT_SEC 15L
#endif
#ifndef SENDCURL_TIMEOUT_SEC
#define SENDCURL_TIMEOUT_SEC 120L
#endif

// Pocet pokusov SendWOT pri sietovej chybe (timeout, spojenie zlyhalo) a pauza medzi nimi
static const int kMaxNetAttempts = 3;
static const int kNetRetryPauseSec = 10;
// Opakovane poziadavky SendWOT za cely proces (vsetky vlakna)
static std::atomic<int> g_retry_count{0};

int SendCurl::RetryCount()
{
    return g_retry_count.load();
}

// Najdlhsia pauza pri 407 REQUEST_LIMIT_EXCEEDED
static const int kRateLimitMaxPauseSec = 60;

// Spolocna pauza pre vsetky vlakna: limit WG plati na application_id, takze ak jedno vlakno dostane
// 407, ostatne nemaju zmysel dalej posielat (inak kazde vlakno opakuje po 2 s a limit drzi dalej).
static std::mutex g_cooldown_mutex;
static std::chrono::steady_clock::time_point g_cooldown_until{};

static void ExtendCooldown(int seconds)
{
    std::lock_guard<std::mutex> lock(g_cooldown_mutex);
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    if (until > g_cooldown_until)
    {
        g_cooldown_until = until;
    }
}

// Proaktivny limit: WG povoluje 20 poziadaviek/s na application_id. Drzime sa pod nim (default 18/s,
// rezerva pre ine crony na tom istom kluci); prepisat sa da cez WG_MAX_RPS. Sloty sa rezervuju pod
// zamkom, takze limit plati spolocne pre vsetky vlakna procesu.
static std::mutex g_rate_mutex;
static std::chrono::steady_clock::time_point g_next_slot{};

static std::chrono::nanoseconds RequestInterval()
{
    static const std::chrono::nanoseconds interval = []
    {
        double rps = 18.0;
        if (const char *v = getenv("WG_MAX_RPS"))
        {
            double parsed = atof(v);
            if (parsed > 0.0)
            {
                rps = parsed;
            }
        }
        return std::chrono::nanoseconds(static_cast<long long>(1e9 / rps));
    }();
    return interval;
}

static void WaitForRateSlot()
{
    std::chrono::steady_clock::time_point slot;
    {
        std::lock_guard<std::mutex> lock(g_rate_mutex);
        auto now = std::chrono::steady_clock::now();
        slot = std::max(now, g_next_slot);
        g_next_slot = slot + RequestInterval();
    }
    std::this_thread::sleep_until(slot);
}

static void WaitForCooldown()
{
    while (true)
    {
        std::chrono::steady_clock::time_point until;
        {
            std::lock_guard<std::mutex> lock(g_cooldown_mutex);
            until = g_cooldown_until;
        }
        if (std::chrono::steady_clock::now() >= until)
        {
            return;
        }
        std::this_thread::sleep_until(until);
    }
}

// Cas do logu (lokalny), aby sa dali chyby API sparovat s inymi cronmi
static string Timestamp()
{
    time_t now = time(nullptr);
    tm tm_value;
    localtime_r(&now, &tm_value);
    char buf[20];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_value);
    return string(buf);
}

SendCurl::SendCurl()
{
    // curl_global_init nie je thread-safe; C++11 zaruci jedno bezpecne vykonanie
    static const CURLcode kGlobalInit = curl_global_init(CURL_GLOBAL_DEFAULT);
    (void)kGlobalInit;

    if (api_id == "application_id=")
    {
        std::cerr << "Chyba: WG_APPLICATION_ID nie je nastavene (.env alebo premenna prostredia)" << std::endl;
    }
}

void SendCurl::ResetHandle()
{
    if (curl_ != nullptr)
    {
        curl_easy_cleanup(curl_);
        curl_ = nullptr;
    }
}

int writer(char *data, size_t size, size_t nmemb, std::string *buffer)
{
    int result = 0;
    if (buffer != NULL)
    {
        buffer->append(data, size * nmemb);
        result = size * nmemb;
    }

    return result;
}

string SendCurl::SendRequest(const char *url, const char *postdata)
{
    string buffer;

    // Handle sa vytvara raz a znovupouziva - libcurl tak drzi spojenie so serverom otvorene
    // (keep-alive) a dalsie requesty nerobia novy TCP handshake.
    if (curl_ == nullptr)
    {
        curl_ = curl_easy_init();
        if (curl_ == nullptr)
        {
            throw string("Curl error: curl_easy_init zlyhal");
        }
        curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, writer);
        curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT, SENDCURL_CONNECT_TIMEOUT_SEC);
        curl_easy_setopt(curl_, CURLOPT_TIMEOUT, SENDCURL_TIMEOUT_SEC);
        curl_easy_setopt(curl_, CURLOPT_NOSIGNAL, 1L); // timeouty bez signalov (bezpecne vo vlaknach)
        curl_easy_setopt(curl_, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl_, CURLOPT_ACCEPT_ENCODING, ""); // gzip/deflate, ak ich server ponuka (JSON sa zmensi)
    }

    curl_easy_setopt(curl_, CURLOPT_URL, url);
    curl_easy_setopt(curl_, CURLOPT_POSTFIELDS, postdata);
    curl_easy_setopt(curl_, CURLOPT_WRITEDATA, &buffer);

    CURLcode res = curl_easy_perform(curl_);

    if (res != CURLE_OK)
    {
        string error = string("Curl error: ") + curl_easy_strerror(res);
        ResetHandle(); // po chybe zacneme s cistym handle aj spojenim
        throw error;
    }

    return buffer;
}

string SendCurl::SendWGN(string method, string post)
{

    // Zmenim string na char
    string tmp_url = server_wgn + method;
    const char *url = tmp_url.c_str();

    // Zmenim string na char
    string tmp_post = api_id + post;
    const char *postdata = tmp_post.c_str();

    string data;
    WaitForRateSlot();
    data = this->SendRequest(url, postdata);

    tmp_post.clear();
    tmp_url.clear();

    using json = nlohmann::json;
    json js;
    try
    {
        js = json::parse(data);
    }
    catch (json::parse_error &e)
    {
        // bez platneho JSON nema zmysel citat status - volajuci chybu zachyti a zopakuje
        throw runtime_error(string("SendWGN parse error: ") + e.what());
    }

    string status = js.value("status", "");

    if (status.compare("ok") != 0)
    {
        auto as_text = [](const json &err, const char *key) {
            if (!err.is_object() || !err.contains(key)) return string();
            const json &v = err[key];
            return v.is_string() ? v.get<string>() : v.dump();
        };
        json err = js.contains("error") ? js["error"] : json();
        string fail = as_text(err, "field") + ", " + as_text(err, "message") + ": " + as_text(err, "value");
        throw runtime_error(fail);
    }
    js.clear();

    return data;
}

string SendCurl::SendWOT(string method, string post)
{
    using namespace std;

    string data;
    // Treba premenit string na char
    string tmp_url = server_wot + method;
    const char *url = tmp_url.c_str();

    string tmp_post = api_id + post;
    const char *postdata = tmp_post.c_str();

    int net_failures = 0;
    int rate_limit_hits = 0; // po sebe iduce 407 v ramci tohto volania
    int other_errors = 0;    // po sebe iduce ine chyby API (504 ...) v ramci tohto volania

    while (true)
    {
        WaitForCooldown();
        WaitForRateSlot();
        try
        {
            data = this->SendRequest(url, postdata);
        }
        catch (const string &e)
        {
            if (++net_failures >= kMaxNetAttempts)
            {
                throw; // po poslednom pokuse chybu posunieme volajucemu
            }
            g_retry_count.fetch_add(1);
            cout << "SendWOT sietova chyba (" << e << "), pokus " << net_failures << "/" << kMaxNetAttempts
                 << ", cakam " << kNetRetryPauseSec << " sekund..." << endl;
            this_thread::sleep_for(chrono::seconds(kNetRetryPauseSec));
            continue;
        }

        using json = nlohmann::json;
        json js;

        try
        {
            js = json::parse(data);
        }
        catch (json::parse_error &e)
        {
            g_retry_count.fetch_add(1);
            cout << "SendWOT parse error: " << e.what() << endl;
            cout << "Cakam 60 sekund a skusim znova..." << endl;
            this_thread::sleep_for(chrono::seconds(60));
            continue;
        }

        string status = js.value("status", "ok");

        if (status == "error")
        {
            int code = 0;
            if (js.contains("error") && js["error"].is_object() && js["error"].contains("code") &&
                js["error"]["code"].is_number_integer())
            {
                code = js["error"]["code"].get<int>();
            }

            // 407 REQUEST_LIMIT_EXCEEDED: limit WG je za sekundu, staci kratka pauza (2, 4, 8 ... max 60 s).
            // Pauza plati pre vsetky vlakna (ExtendCooldown).
            // Ostatne chyby (504 SOURCE_NOT_AVAILABLE a pod.): 15, 30, 60 s (max 60 s).
            int pause_sec;
            if (code == 407)
            {
                pause_sec = std::min(kRateLimitMaxPauseSec, 2 << std::min(rate_limit_hits, 5));
                ++rate_limit_hits;
            }
            else
            {
                pause_sec = std::min(60, 15 << std::min(other_errors, 2));
                ++other_errors;
            }
            ExtendCooldown(pause_sec);

            g_retry_count.fetch_add(1);
            cout << Timestamp() << " API chyba (prechodna, opakujem): " << js << endl;
            cout << "Cakam " << pause_sec << " sekund a skusim znova..." << endl;
            js.clear();
            continue; // pauzu dodrzi WaitForCooldown() na zaciatku cyklu
        }

        js.clear();
        break;
    }

    tmp_post.clear();
    tmp_url.clear();

    return data;
}

bool SendCurl::SkontrolujStatus(string data)
{

    string tmp;
    unsigned zaciatok = data.find("status\":\"");
    unsigned koniec = data.find("\"", zaciatok + 9);

    tmp = data.substr(zaciatok + 9, koniec - (zaciatok + 9));

    if (tmp.compare("ok") == 0)
    {
        data.clear();
        return true;
    }
    else
    {
        cout << "Fail status: " << data << endl;
        data.clear();
        return false;
    }
}

SendCurl::~SendCurl()
{
    ResetHandle();
}
