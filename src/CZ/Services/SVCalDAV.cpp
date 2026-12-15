#include <CZ/Services/SVCalDAV.h>
#include <curl/curl.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <arpa/nameser.h>
#include <netinet/in.h>
#include <resolv.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>

using namespace CZ;

static constexpr const char *NsDAV    { "DAV:" };
static constexpr const char *NsCalDAV { "urn:ietf:params:xml:ns:caldav" };
static constexpr const char *NsCS     { "http://calendarserver.org/ns/" };
static constexpr const char *NsApple  { "http://apple.com/ns/ical/" };

static constexpr size_t MaxBody      { 64 * 1024 * 1024 };
static constexpr int    MaxRedirects { 5 };

/* ----------------------------------------- Helpers ------------------------------------------ */

static std::string Trim(std::string_view s) noexcept
{
    const auto b { s.find_first_not_of(" \t\r\n") };

    if (b == std::string_view::npos)
        return {};

    return std::string(s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1));
}

static std::string Lower(std::string s) noexcept
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return std::tolower(c); });
    return s;
}

static bool StartsWith(std::string_view s, std::string_view prefix) noexcept
{
    return s.substr(0, prefix.size()) == prefix;
}

/// A part of @p url (CURLUPART_*), empty if it has none (or it isn't a URL).
static std::string UrlPart(const std::string &url, CURLUPart part) noexcept
{
    CURLU *h { curl_url() };
    std::string result;
    char *value {};

    if (h && curl_url_set(h, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK &&
        curl_url_get(h, part, &value, 0) == CURLUE_OK && value)
        result = value;

    curl_free(value);
    curl_url_cleanup(h);
    return result;
}

/// "https://host[:port]" of @p url.
static std::string Origin(const std::string &url) noexcept
{
    const std::string scheme { UrlPart(url, CURLUPART_SCHEME) }, host { UrlPart(url, CURLUPART_HOST) };

    if (scheme.empty() || host.empty())
        return {};

    const std::string port { UrlPart(url, CURLUPART_PORT) };
    return scheme + "://" + host + (port.empty() ? "" : ":" + port);
}

/// @p url without user name or password (curl puts them in the URLs of redirects).
static std::string WithoutCredentials(const std::string &url) noexcept
{
    CURLU *h { curl_url() };
    std::string result { url };
    char *value {};

    if (h && curl_url_set(h, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK)
    {
        curl_url_set(h, CURLUPART_USER, nullptr, 0);
        curl_url_set(h, CURLUPART_PASSWORD, nullptr, 0);

        if (curl_url_get(h, CURLUPART_URL, &value, 0) == CURLUE_OK && value)
            result = value;
    }

    curl_free(value);
    curl_url_cleanup(h);
    return result;
}

static std::string UrlDecode(const std::string &s) noexcept
{
    int len {};
    char *decoded { curl_easy_unescape(nullptr, s.c_str(), int(s.size()), &len) };

    if (!decoded)
        return s;

    std::string result(decoded, size_t(len));
    curl_free(decoded);
    return result;
}

/* ------------------------------------------- XML -------------------------------------------- */

static bool Is(const xmlNode *n, const char *ns, const char *name) noexcept
{
    return n && n->type == XML_ELEMENT_NODE && n->ns && n->ns->href &&
           std::strcmp(reinterpret_cast<const char*>(n->ns->href), ns) == 0 &&
           std::strcmp(reinterpret_cast<const char*>(n->name), name) == 0;
}

static xmlNode *Child(const xmlNode *n, const char *ns, const char *name) noexcept
{
    if (!n)
        return nullptr;

    for (xmlNode *c { n->children }; c; c = c->next)
        if (Is(c, ns, name))
            return c;

    return nullptr;
}

static std::string Text(const xmlNode *n) noexcept
{
    if (!n)
        return {};

    xmlChar *content { xmlNodeGetContent(n) };
    std::string s { content ? Trim(reinterpret_cast<const char*>(content)) : std::string() };
    xmlFree(content);
    return s;
}

/// The href in @p n (e.g. a current-user-principal element).
static std::string Href(const xmlNode *n) noexcept
{
    return Text(Child(n, NsDAV, "href"));
}

/**
 * @brief Calls @p fn with each response of a multistatus: its href and its props found (the
 *        prop elements of its 200 propstats, there may be more than one).
 *
 * @return false if @p body isn't a multistatus.
 */
static bool ForEachResponse(const std::string &body,
                            const std::function<void(const std::string &href, const std::vector<xmlNode*> &props)> &fn) noexcept
{
    // No network access nor entity expansion (untrusted input)
    xmlDoc *doc { xmlReadMemory(body.data(), int(body.size()), "response.xml", nullptr,
                                XML_PARSE_NONET | XML_PARSE_NOBLANKS | XML_PARSE_NOERROR | XML_PARSE_NOWARNING) };

    if (!doc)
        return false;

    const xmlNode *root { xmlDocGetRootElement(doc) };

    if (!Is(root, NsDAV, "multistatus"))
    {
        xmlFreeDoc(doc);
        return false;
    }

    for (xmlNode *r { root->children }; r; r = r->next)
    {
        if (!Is(r, NsDAV, "response"))
            continue;

        std::vector<xmlNode*> props;

        for (xmlNode *ps { r->children }; ps; ps = ps->next)
        {
            if (!Is(ps, NsDAV, "propstat"))
                continue;

            // "HTTP/1.1 200 OK"
            const std::string status { Text(Child(ps, NsDAV, "status")) };

            if (status.find(" 200") == std::string::npos)
                continue;

            if (xmlNode *prop { Child(ps, NsDAV, "prop") })
                props.push_back(prop);
        }

        fn(Href(r), props);
    }

    xmlFreeDoc(doc);
    return true;
}

/// The first prop named @p name (in @p ns) among @p props.
static xmlNode *Prop(const std::vector<xmlNode*> &props, const char *ns, const char *name) noexcept
{
    for (xmlNode *p : props)
        if (xmlNode *c { Child(p, ns, name) })
            return c;

    return nullptr;
}

/* ------------------------------------------- DNS -------------------------------------------- */

/// "https://target:port" of each `_caldavs._tcp.<domain>` SRV record, by priority.
static std::vector<std::string> LookupSRV(const std::string &domain) noexcept
{
    struct Record { UInt16 priority, weight, port; std::string target; };
    std::vector<Record> records;
    unsigned char answer[4096];
    const std::string name { "_caldavs._tcp." + domain };
    const int len { res_query(name.c_str(), ns_c_in, ns_t_srv, answer, sizeof(answer)) };

    ns_msg msg;

    if (len <= 0 || ns_initparse(answer, len, &msg) < 0)
        return {};

    for (int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
    {
        ns_rr rr;

        if (ns_parserr(&msg, ns_s_an, i, &rr) < 0 || ns_rr_type(rr) != ns_t_srv || ns_rr_rdlen(rr) < 7)
            continue;

        const unsigned char *rdata { ns_rr_rdata(rr) };
        char target[NS_MAXDNAME];

        if (dn_expand(ns_msg_base(msg), ns_msg_end(msg), rdata + 6, target, sizeof(target)) < 0)
            continue;

        // "." : the service isn't offered
        if (target[0] == '\0' || std::strcmp(target, ".") == 0)
            continue;

        records.push_back({ ns_get16(rdata), ns_get16(rdata + 2), ns_get16(rdata + 4), target });
    }

    std::stable_sort(records.begin(), records.end(), [](const Record &a, const Record &b){
        return a.priority < b.priority || (a.priority == b.priority && a.weight > b.weight);
    });

    std::vector<std::string> urls;

    for (const auto &r : records)
        urls.emplace_back("https://" + r.target + (r.port == 443 ? "" : ":" + std::to_string(r.port)));

    return urls;
}

/* ------------------------------------------ Client ------------------------------------------ */

SVCalDAV::SVCalDAV(const std::string &username, const std::string &password) noexcept :
    m_username(username),
    m_password(password)
{
    static std::once_flag init;
    std::call_once(init, []{ curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::string SVCalDAV::Resolve(const std::string &base, const std::string &href) noexcept
{
    if (href.empty())
        return base;

    CURLU *h { curl_url() };
    std::string result;
    char *value {};

    // Setting a relative URL on a handle that holds one resolves it
    if (h && curl_url_set(h, CURLUPART_URL, base.c_str(), 0) == CURLUE_OK &&
        curl_url_set(h, CURLUPART_URL, href.c_str(), 0) == CURLUE_OK &&
        curl_url_get(h, CURLUPART_URL, &value, 0) == CURLUE_OK && value)
        result = value;

    curl_free(value);
    curl_url_cleanup(h);
    return result.empty() ? href : result;
}

namespace
{
    struct Transfer
    {
        std::string body, etag;
        const std::atomic<bool> *cancel {};
        bool tooBig { false };
    };
}

static size_t WriteBody(char *data, size_t size, size_t count, void *user) noexcept
{
    auto *t { static_cast<Transfer*>(user) };
    const size_t n { size * count };

    if (t->body.size() + n > MaxBody)
    {
        t->tooBig = true;
        return 0;
    }

    t->body.append(data, n);
    return n;
}

static size_t WriteHeader(char *data, size_t size, size_t count, void *user) noexcept
{
    auto *t { static_cast<Transfer*>(user) };
    const std::string_view line { data, size * count };

    // A new response (e.g. after an authentication challenge): its headers only
    if (StartsWith(line, "HTTP/"))
        t->etag.clear();
    else if (line.size() > 5 && Lower(std::string(line.substr(0, 5))) == "etag:")
        t->etag = Trim(line.substr(5));

    return size * count;
}

static int Progress(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept
{
    const auto *t { static_cast<Transfer*>(user) };
    return t->cancel && t->cancel->load() ? 1 : 0;
}

SVCalDAV::Response SVCalDAV::request(const std::string &method, const std::string &url, const std::string &body,
                                     const std::string &depth, const std::string &contentType,
                                     const std::vector<std::string> &headers) noexcept
{
    Response res;
    std::string current { url };

    for (int redirects = 0; redirects <= MaxRedirects; redirects++)
    {
        if (cancelled())
        {
            res.error = "Cancelled";
            return res;
        }

        CURL *curl { curl_easy_init() };

        if (!curl)
        {
            res.error = "Couldn't start the request";
            return res;
        }

        Transfer t;
        t.cancel = m_cancel;

        curl_slist *list {};

        if (!depth.empty())
            list = curl_slist_append(list, ("Depth: " + depth).c_str());

        if (!body.empty() || !contentType.empty())
            list = curl_slist_append(list, ("Content-Type: " + (contentType.empty() ? std::string("application/xml; charset=utf-8") : contentType)).c_str());

        for (const auto &h : headers)
            list = curl_slist_append(list, h.c_str());

        // No "Expect: 100-continue" round trip
        list = curl_slist_append(list, "Expect:");

        curl_easy_setopt(curl, CURLOPT_URL, current.c_str());
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Cuarzo-Accounts/1.0");
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC | CURLAUTH_DIGEST);
        curl_easy_setopt(curl, CURLOPT_USERNAME, m_username.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, m_password.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteBody);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &t);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, WriteHeader);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &t);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, Progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &t);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

        if (!body.empty())
        {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(body.size()));
        }

        const CURLcode code { curl_easy_perform(curl) };
        long status {};
        char *redirect {};
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redirect);
        const std::string next { redirect ? WithoutCredentials(redirect) : "" };
        curl_easy_cleanup(curl);
        curl_slist_free_all(list);

        if (code != CURLE_OK)
        {
            res.error = code == CURLE_ABORTED_BY_CALLBACK ? "Cancelled" :
                        t.tooBig ? "The server's answer is too big" : curl_easy_strerror(code);
            return res;
        }

        // Followed with the same request (PROPFIND, REPORT...), never from HTTPS to plain HTTP
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && !next.empty())
        {
            if (Lower(UrlPart(current, CURLUPART_SCHEME)) == "https" && Lower(UrlPart(next, CURLUPART_SCHEME)) != "https")
            {
                res.error = "The server redirected to an insecure (HTTP) address";
                return res;
            }

            current = next;
            continue;
        }

        res.status = status;
        res.body = std::move(t.body);
        res.etag = std::move(t.etag);
        res.url = current;
        return res;
    }

    res.error = "Too many redirects";
    return res;
}

std::vector<SVCalDAVCalendar> SVCalDAV::calendars(const std::string &calendarHome, std::string *error) noexcept
{
    static const std::string body {
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<d:propfind xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav" xmlns:cs="http://calendarserver.org/ns/" xmlns:a="http://apple.com/ns/ical/">)"
        R"(<d:prop><d:resourcetype/><d:displayname/><a:calendar-color/><cs:getctag/><d:sync-token/>)"
        R"(<c:supported-calendar-component-set/><d:current-user-privilege-set/></d:prop></d:propfind>)" };

    std::vector<SVCalDAVCalendar> result;
    const Response r { request("PROPFIND", calendarHome, body, "1") };

    if (r.status != 207)
    {
        if (error)
            *error = !r.error.empty() ? r.error : "The server answered " + std::to_string(r.status);
        return result;
    }

    const bool parsed { ForEachResponse(r.body, [&](const std::string &href, const std::vector<xmlNode*> &props){
        if (!Child(Prop(props, NsDAV, "resourcetype"), NsCalDAV, "calendar"))
            return;

        SVCalDAVCalendar cal;
        cal.url = Resolve(r.url, href);
        cal.name = Text(Prop(props, NsDAV, "displayname"));
        cal.ctag = Text(Prop(props, NsCS, "getctag"));
        cal.syncToken = Text(Prop(props, NsDAV, "sync-token"));

        // The last part of its path
        if (cal.name.empty())
        {
            std::string path { UrlPart(cal.url, CURLUPART_PATH) };

            while (!path.empty() && path.back() == '/')
                path.pop_back();

            cal.name = UrlDecode(path.substr(path.find_last_of('/') + 1));
        }

        // "#RRGGBB" or "#RRGGBBAA"
        if (const std::string color { Text(Prop(props, NsApple, "calendar-color")) }; color.size() >= 7 && color[0] == '#')
            cal.color = color.substr(0, 7);

        // Without the set it holds anything
        if (const xmlNode *set { Prop(props, NsCalDAV, "supported-calendar-component-set") })
        {
            cal.events = cal.todos = false;

            for (xmlNode *c { set->children }; c; c = c->next)
            {
                if (!Is(c, NsCalDAV, "comp"))
                    continue;

                xmlChar *name { xmlGetProp(c, reinterpret_cast<const xmlChar*>("name")) };
                const std::string n { name ? reinterpret_cast<const char*>(name) : "" };
                xmlFree(name);
                cal.events |= n == "VEVENT";
                cal.todos |= n == "VTODO";
            }
        }

        // Read only without any of these privileges (writable if the server doesn't say)
        if (const xmlNode *privileges { Prop(props, NsDAV, "current-user-privilege-set") })
        {
            bool writable { false };

            for (xmlNode *p { privileges->children }; p; p = p->next)
                if (Is(p, NsDAV, "privilege"))
                    writable |= Child(p, NsDAV, "write") || Child(p, NsDAV, "write-content") || Child(p, NsDAV, "all");

            cal.readOnly = !writable;
        }

        result.emplace_back(std::move(cal));
    }) };

    if (!parsed && error)
        *error = "The server's answer isn't valid";

    return result;
}

SVCalDAVDiscovery SVCalDAV::discover(const std::string &rawAddress) noexcept
{
    using Error = SVCalDAVDiscovery::Error;
    SVCalDAVDiscovery d;
    const std::string address { Trim(rawAddress) };

    const auto fail = [&d](Error error, const std::string &message) {
        d.error = error;
        d.message = message;
        return d;
    };

    // Where to look for the principal, in order
    std::vector<std::string> candidates;
    const bool isEmail { address.find("://") == std::string::npos && address.find('@') != std::string::npos &&
                         address.find('/') == std::string::npos };

    if (isEmail)
    {
        const std::string domain { Lower(address.substr(address.find_last_of('@') + 1)) };

        if (domain.empty() || domain.find('.') == std::string::npos)
            return fail(Error::InvalidInput, "Enter a valid email address.");

        // Google's CalDAV requires signing in with Google (OAuth), not a password
        if (domain == "gmail.com" || domain == "googlemail.com")
            return fail(Error::Unsupported, "Google calendars require signing in with Google, which isn't supported yet.");

        // Known providers (their domain doesn't point to their CalDAV server)
        static const std::vector<std::pair<std::vector<std::string>, std::string>> known {
            { { "icloud.com", "me.com", "mac.com" }, "https://caldav.icloud.com/" },
            { { "fastmail.com", "fastmail.fm" }, "https://caldav.fastmail.com/" },
            { { "yahoo.com", "ymail.com" }, "https://caldav.calendar.yahoo.com/" },
            { { "posteo.de", "posteo.net" }, "https://posteo.de:8443/" },
            { { "mailbox.org" }, "https://dav.mailbox.org/" },
        };

        for (const auto &[domains, url] : known)
            if (std::find(domains.begin(), domains.end(), domain) != domains.end())
                candidates.push_back(url);

        candidates.push_back("https://" + domain + "/.well-known/caldav");

        for (const auto &origin : LookupSRV(domain))
        {
            candidates.push_back(origin + "/.well-known/caldav");
            candidates.push_back(origin + "/");
        }
    }
    else
    {
        if (address.empty())
            return fail(Error::InvalidInput, "Enter the server's address.");

        const std::string url { address.find("://") == std::string::npos ? "https://" + address : address };
        const std::string scheme { Lower(UrlPart(url, CURLUPART_SCHEME)) };
        const std::string origin { Origin(url) };

        if ((scheme != "https" && scheme != "http") || origin.empty())
            return fail(Error::InvalidInput, "Enter a valid server address, e.g. dav.example.com.");

        const std::string path { UrlPart(url, CURLUPART_PATH) };

        // A path: tried first (e.g. a Nextcloud's /remote.php/dav)
        if (!path.empty() && path != "/")
            candidates.push_back(url);

        candidates.push_back(origin + "/.well-known/caldav");
        candidates.push_back(origin + "/");
    }

    static const std::string principalBody {
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<d:propfind xmlns:d="DAV:"><d:prop><d:current-user-principal/><d:resourcetype/></d:prop></d:propfind>)" };

    static const std::string homeBody {
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<d:propfind xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav">)"
        R"(<d:prop><c:calendar-home-set/><d:displayname/></d:prop></d:propfind>)" };

    std::string networkError;
    bool answered { false };

    for (const auto &candidate : candidates)
    {
        if (cancelled())
            return fail(Error::Cancelled, "Cancelled.");

        const Response r { request("PROPFIND", candidate, principalBody, "0") };

        if (r.status == 0)
        {
            if (networkError.empty())
                networkError = r.error;
            continue;
        }

        answered = true;

        if (r.status == 401)
            return fail(Error::Unauthorized, "The user name or password is incorrect.");

        if (r.status != 207)
            continue;

        // Without current-user-principal: maybe it is the principal
        std::string principal;
        ForEachResponse(r.body, [&](const std::string &, const std::vector<xmlNode*> &props){
            if (principal.empty())
                principal = Href(Prop(props, NsDAV, "current-user-principal"));
        });

        principal = principal.empty() ? r.url : Resolve(r.url, principal);

        const Response p { request("PROPFIND", principal, homeBody, "0") };

        if (p.status == 401)
            return fail(Error::Unauthorized, "The user name or password is incorrect.");

        if (p.status != 207)
            continue;

        std::string home;
        ForEachResponse(p.body, [&](const std::string &, const std::vector<xmlNode*> &props){
            if (home.empty())
                home = Href(Prop(props, NsCalDAV, "calendar-home-set"));

            if (d.displayName.empty())
                d.displayName = Text(Prop(props, NsDAV, "displayname"));
        });

        if (home.empty())
            continue;

        d.server = r.url;
        d.principal = p.url;
        d.calendarHome = Resolve(p.url, home);

        std::string error;
        d.calendars = calendars(d.calendarHome, &error);

        if (!error.empty())
            return fail(Error::Server, "Couldn't read the calendars: " + error + ".");

        return d;
    }

    if (cancelled())
        return fail(Error::Cancelled, "Cancelled.");

    if (!answered && !networkError.empty())
        return fail(Error::Network, "Couldn't connect to the server (" + networkError + ").");

    return fail(Error::NotFound, isEmail ?
        "No CalDAV server was found for this email address. Choose Manual and enter the server's address." :
        "No CalDAV server was found at this address.");
}

/* ------------------------------------------ Events ------------------------------------------ */

std::vector<SVCalDAVResource> SVCalDAV::eventTags(const std::string &calendarUrl, std::string *error, const std::string &component) noexcept
{
    const std::string body {
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<c:calendar-query xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav">)"
        R"(<d:prop><d:getetag/></d:prop>)"
        R"(<c:filter><c:comp-filter name="VCALENDAR"><c:comp-filter name=")" + component + R"("/></c:comp-filter></c:filter>)"
        R"(</c:calendar-query>)" };

    std::vector<SVCalDAVResource> result;
    const Response r { request("REPORT", calendarUrl, body, "1") };

    if (r.status != 207)
    {
        if (error)
            *error = !r.error.empty() ? r.error : "The server answered " + std::to_string(r.status);
        return result;
    }

    const bool parsed { ForEachResponse(r.body, [&](const std::string &href, const std::vector<xmlNode*> &props){
        const std::string etag { Text(Prop(props, NsDAV, "getetag")) };

        // The collection itself (some servers list it)
        if (etag.empty())
            return;

        result.push_back({ Resolve(r.url, href), etag, {} });
    }) };

    if (!parsed && error)
        *error = "The server's answer isn't valid";

    return result;
}

static std::string XmlEscape(const std::string &s) noexcept
{
    std::string out;

    for (char c : s)
    {
        switch (c)
        {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }

    return out;
}

std::vector<SVCalDAVResource> SVCalDAV::fetchEvents(const std::string &calendarUrl, const std::vector<std::string> &hrefs,
                                                    std::string *error) noexcept
{
    static constexpr size_t Batch { 50 };
    std::vector<SVCalDAVResource> result;

    for (size_t first = 0; first < hrefs.size(); first += Batch)
    {
        if (cancelled())
        {
            if (error)
                *error = "Cancelled";
            return result;
        }

        std::string body {
            R"(<?xml version="1.0" encoding="utf-8"?>)"
            R"(<c:calendar-multiget xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav">)"
            R"(<d:prop><d:getetag/><c:calendar-data/></d:prop>)" };

        // Paths (what servers expect in hrefs), not whole URLs
        for (size_t i = first; i < std::min(hrefs.size(), first + Batch); i++)
        {
            std::string path { UrlPart(hrefs[i], CURLUPART_PATH) };
            body += "<d:href>" + XmlEscape(path.empty() ? hrefs[i] : path) + "</d:href>";
        }

        body += "</c:calendar-multiget>";

        const Response r { request("REPORT", calendarUrl, body, "1") };

        if (r.status != 207)
        {
            if (error)
                *error = !r.error.empty() ? r.error : "The server answered " + std::to_string(r.status);
            return result;
        }

        ForEachResponse(r.body, [&](const std::string &href, const std::vector<xmlNode*> &props){
            std::string data { Text(Prop(props, NsCalDAV, "calendar-data")) };

            if (!data.empty())
                result.push_back({ Resolve(r.url, href), Text(Prop(props, NsDAV, "getetag")), std::move(data) });
        });
    }

    return result;
}

SVCalDAV::Response SVCalDAV::putEvent(const std::string &href, const std::string &ics, const std::string &etag) noexcept
{
    return request("PUT", href, ics, "", "text/calendar; charset=utf-8",
                   { etag.empty() ? std::string("If-None-Match: *") : "If-Match: " + etag });
}

SVCalDAV::Response SVCalDAV::deleteEvent(const std::string &href, const std::string &etag) noexcept
{
    return request("DELETE", href, "", "", "", etag.empty() ? std::vector<std::string>{} : std::vector<std::string>{ "If-Match: " + etag });
}

/* ----------------------------------------- Calendars ----------------------------------------- */

/// Why a change of a calendar failed, for the user (empty: it didn't).
static std::string CalendarError(const SVCalDAV::Response &r) noexcept
{
    if (r.status >= 200 && r.status < 300)
        return {};

    if (r.status == 0)
        return r.error;

    if (r.status == 401)
        return "The server rejected the account's password.";

    if (r.status == 403 || r.status == 405)
        return "The server doesn't allow it.";

    return "The server answered " + std::to_string(r.status) + ".";
}

/// The props of a calendar to set.
static std::string CalendarProps(const std::string &name, const std::string &color) noexcept
{
    std::string out;

    if (!name.empty())
        out += "<d:displayname>" + XmlEscape(name) + "</d:displayname>";

    if (!color.empty())
        out += "<a:calendar-color>" + XmlEscape(color) + "</a:calendar-color>";

    return out;
}

std::string SVCalDAV::createCalendar(const std::string &url, const std::string &name, const std::string &color) noexcept
{
    return CalendarError(request("MKCALENDAR", url,
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<c:mkcalendar xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav" xmlns:a="http://apple.com/ns/ical/"><d:set><d:prop>)"
        + CalendarProps(name, color) +
        R"(<c:supported-calendar-component-set><c:comp name="VEVENT"/></c:supported-calendar-component-set>)"
        R"(</d:prop></d:set></c:mkcalendar>)"));
}

SVCalDAV::Response SVCalDAV::updateCalendar(const std::string &url, const std::string &name, const std::string &color) noexcept
{
    Response r { request("PROPPATCH", url,
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<d:propertyupdate xmlns:d="DAV:" xmlns:a="http://apple.com/ns/ical/"><d:set><d:prop>)"
        + CalendarProps(name, color) + "</d:prop></d:set></d:propertyupdate>") };

    if (r.status != 207)
        return r;

    // Each prop has its own status
    bool done { false };
    ForEachResponse(r.body, [&](const std::string &, const std::vector<xmlNode*> &props){
        done |= (name.empty() || Prop(props, NsDAV, "displayname")) && (color.empty() || Prop(props, NsApple, "calendar-color"));
    });
    r.status = done ? 200 : 403;
    return r;
}

std::string SVCalDAV::deleteCalendar(const std::string &url) noexcept
{
    const Response r { request("DELETE", url) };
    return r.status == 404 || r.status == 410 ? std::string() : CalendarError(r);
}
