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
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cstdint>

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

// Zdielany limiter pre VSETKY procesy: WG povoluje 20 poziadaviek/s na application_id, bez ohladu na to,
// kolko cronov naraz bezi. Stav (najskorsi volny slot a spolocna pauza po 407/504) je v subore
// WG_RATE_FILE (default /tmp/wg_rate_limit.state), pristup chrani flock. Casy su CLOCK_MONOTONIC,
// ktory je spolocny pre cely system. Ak sa subor nepodari otvorit, limiter funguje len v ramci procesu.
// Default 18 poziadaviek/s (rezerva), prepisatelne cez WG_MAX_RPS.
static std::mutex g_gate_mutex; // flock medzi vlaknami toho isteho procesu neblokuje, preto aj mutex

static int64_t MonoNowNs()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

static int64_t RequestIntervalNs()
{
    static const int64_t interval = []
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
        return static_cast<int64_t>(1e9 / rps);
    }();
    return interval;
}

struct GateState
{
    int64_t next_slot_ns;      // najskorsi cas, kedy sa smie poslat dalsia poziadavka
    int64_t cooldown_until_ns; // spolocna pauza po 407/504
};

// Vykona operaciu nad zdielanym stavom pod zamkom. Zlyhanie suboru -> stav len v procese.
template <typename Fn>
static void WithGate(Fn fn)
{
    static GateState local{};
    static int fd = []
    {
        const char *path = getenv("WG_RATE_FILE");
        int f = open(path ? path : "/tmp/wg_rate_limit.state", O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (f >= 0)
        {
            fchmod(f, 0666); // aby ho mohli pouzivat aj procesy inych uzivatelov
        }
        return f;
    }();

    std::lock_guard<std::mutex> lock(g_gate_mutex);
    GateState st{0, 0};
    bool shared = fd >= 0 && flock(fd, LOCK_EX) == 0;
    if (shared)
    {
        if (pread(fd, &st, sizeof(st), 0) != static_cast<ssize_t>(sizeof(st)))
        {
            st = GateState{0, 0};
        }
    }
    else
    {
        st = local;
    }

    // Po restarte stroja by v subore zostal cas z "buducnosti" - zahodime ho
    const int64_t now = MonoNowNs();
    const int64_t kMaxAhead = 300LL * 1000000000LL;
    if (st.next_slot_ns > now + kMaxAhead) st.next_slot_ns = 0;
    if (st.cooldown_until_ns > now + kMaxAhead) st.cooldown_until_ns = 0;

    fn(st, now);

    if (shared)
    {
        if (pwrite(fd, &st, sizeof(st), 0) != static_cast<ssize_t>(sizeof(st)))
        {
            // nezapisane - dalsi proces zacne s predchadzajucim stavom, limit sa len mierne uvolni
        }
        flock(fd, LOCK_UN);
    }
    else
    {
        local = st;
    }
}

// Pred kazdou poziadavkou: rezervuje slot (spolocny pre vsetky procesy a vlakna) a pocka naň
static void WaitForRateSlot()
{
    int64_t slot = 0;
    WithGate([&](GateState &st, int64_t now)
    {
        slot = std::max({now, st.next_slot_ns, st.cooldown_until_ns});
        st.next_slot_ns = slot + RequestIntervalNs();
    });
    const int64_t wait = slot - MonoNowNs();
    if (wait > 0)
    {
        std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
    }
}

// Po 407/504: spolocna pauza pre vsetky procesy (nikdy ju neskracuje)
static void ExtendCooldown(int seconds)
{
    WithGate([&](GateState &st, int64_t now)
    {
        st.cooldown_until_ns = std::max<int64_t>(st.cooldown_until_ns, now + static_cast<int64_t>(seconds) * 1000000000LL);
    });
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
            // Pauza plati pre vsetky vlakna (ExtendCooldown, zdielana medzi procesmi).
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
            continue; // pauzu dodrzi WaitForRateSlot() na zaciatku cyklu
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
