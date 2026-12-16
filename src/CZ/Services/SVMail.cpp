#include <CZ/Services/SVMail.h>
#include <CZ/Services/SVDAV.h>
#include <CZ/Services/SVLog.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <CZ/Services/Private/SVMailConnection.h>
#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

using namespace CZ;
using namespace CZ::SVDAVHelpers;

using Protocol = SVMailSettings::Protocol;
using Security = SVMailServer::Security;
using Kind = SVMailError::Kind;

/* ---------------------------------------- Providers ----------------------------------------- */

/// The ones many people have, and what's particular about them.
struct Provider
{
    std::vector<const char*> domains;   // A last '.': any ending ("yahoo." is yahoo.com, yahoo.es...)
    const char *mx;                     // How the names of their servers end
    const char *imap, *pop, *smtp;      // nullptr: they don't offer it
    UInt16 smtpPort;
    bool localUser;                     // IMAP's user name is what's before the @
    const char *hint;                   // Why the password isn't accepted
};

static const Provider Providers[] {
    { { "gmail.com", "googlemail.com" }, "google.com", "imap.gmail.com", "pop.gmail.com", "smtp.gmail.com", 465, false,
      "Google only accepts app passwords here, not your account’s. Turn on 2-Step Verification in your Google Account, create one at myaccount.google.com/apppasswords and use it as the password." },
    { { "icloud.com", "me.com", "mac.com" }, "icloud.com", "imap.mail.me.com", nullptr, "smtp.mail.me.com", 587, true,
      "Apple only accepts app-specific passwords here, not your account’s. Create one at account.apple.com (Sign-In and Security) and use it as the password, with your iCloud email address." },
    { { "outlook.", "hotmail.", "live.", "msn.com", "passport.com" }, "outlook.com", "outlook.office365.com", "outlook.office365.com", "smtp-mail.outlook.com", 587, false,
      "Microsoft doesn’t accept passwords in mail apps, and signing in with Microsoft isn’t supported yet." },
    { { "yahoo.", "ymail.com", "rocketmail.com" }, "yahoodns.net", "imap.mail.yahoo.com", "pop.mail.yahoo.com", "smtp.mail.yahoo.com", 465, false,
      "Yahoo only accepts app passwords here, not your account’s. Create one in your Yahoo account (Security, Generate app password) and use it as the password." },
    { { "aol.com", "aim.com" }, "aol.com", "imap.aol.com", "pop.aol.com", "smtp.aol.com", 465, false,
      "AOL only accepts app passwords here, not your account’s. Create one in your AOL account (Security, Generate app password) and use it as the password." },
    { { "fastmail.com", "fastmail.fm" }, "messagingengine.com", "imap.fastmail.com", "pop.fastmail.com", "smtp.fastmail.com", 465, false,
      "Fastmail only accepts app passwords here, not your account’s. Create one in Fastmail (Settings, Privacy & Security) and use it as the password." },
};

static constexpr const char *ProtonHint {
    "Proton Mail needs its own app, Proton Mail Bridge. With it running, choose IMAP and use the servers (127.0.0.1:1143 and 127.0.0.1:1025), user name and password it shows." };

static const Provider *ProviderOf(const std::string &domain) noexcept
{
    for (const Provider &p : Providers)
        for (const std::string d : p.domains)
        {
            if (domain == d)
                return &p;

            // "yahoo.com", "yahoo.co.uk", not "yahoo.example.com"
            if (d.back() != '.' || !domain.starts_with(d))
                continue;

            const std::string ending { domain.substr(d.size()) };

            if (ending.find('.') == std::string::npos || ending.starts_with("co.") || ending.starts_with("com."))
                return &p;
        }

    return nullptr;
}

static const char *HintOf(const std::string &host) noexcept
{
    for (const Provider &p : Providers)
        for (const char *server : { p.imap, p.pop, p.smtp })
            if (server && host == server)
                return p.hint;

    return host.ends_with("outlook.com") || host.ends_with("office365.com") ? Providers[2].hint : nullptr;
}

/* ------------------------------------------ Helpers ------------------------------------------ */

/// Where to look for the servers of an account: the ones to try, in order.
struct Found
{
    std::vector<SVMailServer> incoming, outgoing;
    bool empty() const noexcept { return incoming.empty() || outgoing.empty(); }
};

static const char *SchemeOf(Protocol p) noexcept { return p == Protocol::POP ? "pop3" : "imap"; }

/// The usual ports of @p scheme ("host"), or the one given ("host:port").
static std::vector<SVMailServer> Expand(const std::string &scheme, const std::string &address) noexcept
{
    std::string host { Lower(Trim(address)) };
    int port { 0 };

    if (const auto scheme { host.find("://") }; scheme != std::string::npos)
        host.erase(0, scheme + 3);

    while (!host.empty() && host.back() == '/')
        host.pop_back();

    if (const auto colon { host.rfind(':') }; colon != std::string::npos && host.find(':') == colon)
    {
        port = std::atoi(host.c_str() + colon + 1);
        host.resize(colon);
    }

    std::vector<SVMailServer> out;
    const auto add { [&](UInt16 p, Security s){ out.push_back({ host, p, s, {} }); } };

    if (port > 0 && port < 65536)
    {
        add(UInt16(port), Security::TLS);
        add(UInt16(port), Security::STARTTLS);
    }
    else if (scheme == "imap")
        add(993, Security::TLS), add(143, Security::STARTTLS);
    else if (scheme == "pop3")
        add(995, Security::TLS), add(110, Security::STARTTLS);
    else
        add(465, Security::TLS), add(587, Security::STARTTLS), add(25, Security::STARTTLS);

    if (!out.empty() && out[0].local())
        for (const SVMailServer &s : std::vector<SVMailServer>(out))
            if (s.security == Security::STARTTLS)
                add(s.port, Security::None);

    return out;
}

static Found FromProvider(const Provider &p, Protocol protocol, const std::string &email) noexcept
{
    Found found;
    const std::string local { email.substr(0, email.find('@')) };

    if (const char *host { protocol == Protocol::POP ? p.pop : p.imap })
    {
        const UInt16 port { UInt16(protocol == Protocol::POP ? 995 : 993) };

        if (p.localUser)
            found.incoming.push_back({ host, port, Security::TLS, local });

        found.incoming.push_back({ host, port, Security::TLS, email });
    }

    found.outgoing.push_back({ p.smtp, p.smtpPort, p.smtpPort == 465 ? Security::TLS : Security::STARTTLS, email });
    return found;
}

/// What domains and Mozilla's database publish (https://wiki.mozilla.org/Thunderbird:Autoconfiguration:ConfigFileFormat).
static Found FromConfig(const std::string &url, Protocol protocol, const std::string &email, const std::atomic<bool> *cancel) noexcept
{
    SVDAV client { "", "" };
    client.setCancelFlag(cancel);
    const auto answer { client.request("GET", url) };

    if (answer.status != 200)
        return {};

    xmlDoc *doc { xmlReadMemory(answer.body.data(), int(answer.body.size()), nullptr, nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING) };

    if (!doc)
        return {};

    Found found;
    const auto nameIs { [](const xmlNode *n, const char *name){ return n->type == XML_ELEMENT_NODE && std::strcmp(reinterpret_cast<const char*>(n->name), name) == 0; } };
    const auto replace { [](std::string s, const std::string &what, const std::string &with){
        for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; at += with.size())
            s.replace(at, what.size(), with);
        return s;
    } };
    const auto expand { [&](std::string s){
        const auto at { email.find('@') };
        return replace(replace(replace(std::move(s), "%EMAILADDRESS%", email), "%EMAILLOCALPART%", email.substr(0, at)), "%EMAILDOMAIN%", email.substr(at + 1));
    } };

    const xmlNode *root { xmlDocGetRootElement(doc) };

    for (const xmlNode *provider = root ? root->children : nullptr; provider; provider = provider->next)
    {
        if (!nameIs(provider, "emailProvider"))
            continue;

        for (const xmlNode *n = provider->children; n; n = n->next)
        {
            const bool in { nameIs(n, "incomingServer") };

            if (!in && !nameIs(n, "outgoingServer"))
                continue;

            xmlChar *attribute { xmlGetProp(n, BAD_CAST "type") };
            const std::string type { attribute ? Lower(reinterpret_cast<const char*>(attribute)) : "" };
            xmlFree(attribute);

            if (in && type != SchemeOf(protocol))
                continue;

            SVMailServer server;
            std::string socket;
            bool anyAuth { false }, password { false };

            for (const xmlNode *c = n->children; c; c = c->next)
                if (nameIs(c, "hostname"))
                    server.host = Lower(expand(Trim(Text(c))));
                else if (nameIs(c, "port"))
                    server.port = UInt16(std::atoi(Text(c).c_str()));
                else if (nameIs(c, "socketType"))
                    socket = Trim(Text(c));
                else if (nameIs(c, "username"))
                    server.username = expand(Trim(Text(c)));
                else if (nameIs(c, "authentication"))
                {
                    const std::string a { Lower(Trim(Text(c))) };
                    anyAuth = true;
                    password = password || a.starts_with("password") || a == "plain" || a == "secure" || a == "none" || a == "smtp-after-pop" || a == "client-ip-address";
                }

            if (server.host.empty() || !server.port || (anyAuth && !password) || (socket != "SSL" && socket != "STARTTLS"))
                continue;

            server.security = socket == "SSL" ? Security::TLS : Security::STARTTLS;
            (in ? found.incoming : found.outgoing).push_back(std::move(server));
        }
    }

    xmlFreeDoc(doc);
    return found;
}

/// With the user names it may be: the one given, or the address, or what's before its @.
static std::vector<SVMailServer> WithUsers(const std::vector<SVMailServer> &servers, const std::string &username, const std::string &email) noexcept
{
    std::vector<SVMailServer> out;

    for (SVMailServer s : servers)
    {
        if (!username.empty())
            s.username = username;

        if (!s.username.empty())
        {
            out.push_back(s);
            continue;
        }

        s.username = email;
        out.push_back(s);
        s.username = email.substr(0, email.find('@'));
        out.push_back(s);
    }

    return out;
}

/// Signs in to the first one of @p servers that works.
static std::optional<SVMailServer> SignIn(const std::string &scheme, const std::vector<SVMailServer> &servers, const std::string &password,
                                          const std::atomic<bool> *cancel, SVMailError &error) noexcept
{
    error = {};
    std::vector<SVMailServer> unreachable;

    for (const SVMailServer &server : servers)
    {
        const auto sameServer { [&server](const SVMailServer &o){ return o.host == server.host && o.port == server.port && o.security == server.security; } };

        if (std::any_of(unreachable.begin(), unreachable.end(), sameServer))
            continue;

        SVMailConnection connection;
        connection.cancel = cancel;
        connection.connectTimeout = 10;

        if (connection.open(scheme, server, password))
        {
            error = {};
            return server;
        }

        SVLog(CZDebug, CZLN, "{} {}: {}", scheme, server.address(), connection.error.message);

        if (connection.error.kind == Kind::Cancelled)
        {
            error = connection.error;
            return {};
        }

        // The most telling one: it was there and said no, else why it isn't there
        const auto weight { [](const SVMailError &e){ return e.kind == Kind::BadLogin ? 3 : e.kind == Kind::Security ? 2 : e.kind == Kind::None ? 0 : 1; } };

        if (connection.error.kind != Kind::BadLogin)
            unreachable.push_back(server);

        if (weight(connection.error) > weight(error))
            error = connection.error;

        if (const char *hint { HintOf(server.host) }; hint && error.kind == Kind::BadLogin)
            error.message = hint;
    }

    return {};
}

/* ------------------------------------------- SVMail ------------------------------------------- */

SVMailDiscovery SVMail::Discover(const Request &request, const std::atomic<bool> *cancel) noexcept
{
    SVMailDiscovery out;
    out.settings.protocol = request.protocol;
    const std::string email { Trim(request.email) };
    const auto at { email.rfind('@') };
    const std::string domain { at == std::string::npos ? "" : Lower(email.substr(at + 1)) };
    const auto fail { [&out](Kind kind, const std::string &message){
        out.error = { kind, message, {} };
        return out;
    } };

    if (at == 0 || domain.find('.') == std::string::npos || email.find_first_of(" \t\r\n<>\",;") != std::string::npos)
        return fail(Kind::Refused, "“" + email + "” isn’t an email address.");

    const std::string scheme { SchemeOf(request.protocol) };
    const auto isCancelled { [cancel]{ return cancel && cancel->load(); } };

    // A source at a time: with servers of both, and the incoming one answering
    const auto attempt { [&](Found found){
        if (!request.incoming.empty())
            found.incoming = Expand(scheme, request.incoming);

        if (!request.outgoing.empty())
            found.outgoing = Expand("smtp", request.outgoing);

        if (found.empty())
            return false;

        SVMailError error;
        const auto incoming { SignIn(scheme, WithUsers(found.incoming, request.username, email), request.password, cancel, error) };

        if (!incoming)
        {
            if (!out.error || error.kind == Kind::BadLogin || error.kind == Kind::Cancelled)
                out.error = error;

            return error.kind == Kind::BadLogin || error.kind == Kind::Cancelled;
        }

        out.settings.incoming = *incoming;
        const auto outgoing { SignIn("smtp", WithUsers(found.outgoing, request.username, email), request.password, cancel, error) };

        if (!outgoing)
        {
            out.error = error;
            out.outgoingFailed = true;
            return true;
        }

        out.settings.outgoing = *outgoing;
        out.error = {};
        out.outgoingFailed = false;
        return true;
    } };

    // Both given: nothing to find
    if (!request.incoming.empty() && !request.outgoing.empty())
    {
        attempt({});
        return out;
    }

    if (domain == "proton.me" || domain == "protonmail.com" || domain == "pm.me")
        return fail(Kind::BadLogin, ProtonHint);

    const auto fromProvider { [&](const Provider &p) -> bool {
        if (&p == &Providers[2])
        {
            fail(Kind::BadLogin, p.hint);
            return true;
        }

        if (request.protocol == Protocol::POP && !p.pop)
        {
            fail(Kind::Refused, "“" + domain + "” doesn’t offer POP, use IMAP.");
            return true;
        }

        return attempt(FromProvider(p, request.protocol, email));
    } };

    if (const Provider *p { ProviderOf(domain) })
    {
        fromProvider(*p);
        return out;
    }

    const std::string database { "https://autoconfig.thunderbird.net/v1.1/" };

    for (const std::string &url : { "https://autoconfig." + domain + "/mail/config-v1.1.xml",
                                    "https://" + domain + "/.well-known/autoconfig/mail/config-v1.1.xml", database + domain })
        if (isCancelled() || attempt(FromConfig(url, request.protocol, email, cancel)))
            return out;

    // Records of the domain: DNS isn't secured, so only servers of the domain itself
    const auto records { [&domain](const std::string &name, Security security){
        std::vector<SVMailServer> servers;

        for (const auto &[host, port] : LookupServers(name + "." + domain))
            if (const std::string h { Lower(host) }; h == domain || h.ends_with("." + domain))
                servers.push_back({ h, port, security, {} });

        return servers;
    } };
    const auto both { [&records](const std::string &tls, const std::string &startTLS){
        auto servers { records(tls, Security::TLS) };
        const auto more { records(startTLS, Security::STARTTLS) };
        servers.insert(servers.end(), more.begin(), more.end());
        return servers;
    } };

    if (isCancelled() || attempt({ request.protocol == Protocol::POP ? both("_pop3s._tcp", "_pop3._tcp") : both("_imaps._tcp", "_imap._tcp"),
                                   both("_submissions._tcp", "_submission._tcp") }))
        return out;

    // Domains whose mail is with a provider
    for (const std::string &mx : LookupMX(domain))
    {
        for (const Provider &p : Providers)
            if (mx == p.mx || mx.ends_with("." + std::string(p.mx)))
            {
                fromProvider(p);
                return out;
            }

        if (const auto dot { mx.find('.') }; dot != std::string::npos && mx.find('.', dot + 1) != std::string::npos)
        {
            const std::string parent { mx.substr(dot + 1) };

            if (isCancelled() || attempt(FromConfig(database + parent, request.protocol, email, cancel)))
                return out;

            if (const auto second { parent.rfind('.', parent.rfind('.') - 1) }; second != std::string::npos)
                if (isCancelled() || attempt(FromConfig(database + parent.substr(second + 1), request.protocol, email, cancel)))
                    return out;
        }

        break;
    }

    // The usual names
    Found usual;

    for (const std::string &host : { (request.protocol == Protocol::POP ? "pop." : "imap.") + domain, "mail." + domain, domain })
        for (const SVMailServer &s : Expand(scheme, host))
            usual.incoming.push_back(s);

    for (const std::string &host : { "smtp." + domain, "mail." + domain, domain })
        for (const SVMailServer &s : Expand("smtp", host))
            if (s.port != 25)
                usual.outgoing.push_back(s);

    if (!isCancelled() && !attempt(usual) && request.incoming.empty() && out.error.kind != Kind::Security)
        return fail(Kind::Network, "The mail servers of “" + domain + "” weren’t found. Choose IMAP or POP to type them, or check your connection.");

    return out;
}

SVMailDiscovery SVMail::Check(const SVMailSettings &settings, const std::string &password, const std::atomic<bool> *cancel) noexcept
{
    SVMailDiscovery out;
    out.settings = settings;
    SignIn(SchemeOf(settings.protocol), { settings.incoming }, password, cancel, out.error);

    if (!out.error)
    {
        SignIn("smtp", { settings.outgoing }, password, cancel, out.error);
        out.outgoingFailed = bool(out.error);
    }

    return out;
}
