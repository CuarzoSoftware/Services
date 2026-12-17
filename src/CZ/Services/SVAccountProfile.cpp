#include <CZ/Services/SVAccountProfile.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <algorithm>
#include <cstdlib>
#include <sys/random.h>

using namespace CZ;
using namespace CZ::SVDAVHelpers;

static constexpr const char *TypeMail    { "com.apple.mail.managed" };
static constexpr const char *TypeCalDAV  { "com.apple.caldav.account" };
static constexpr const char *TypeCardDAV { "com.apple.carddav.account" };

// Ours: which payloads are the same account, what it's used for, and how servers are encrypted
static constexpr const char *KeyAccount  { "CuarzoAccount" };
static constexpr const char *KeyServices { "CuarzoServices" };
static constexpr const char *KeyIncomingSecurity { "CuarzoIncomingSecurity" };
static constexpr const char *KeyOutgoingSecurity { "CuarzoOutgoingSecurity" };

static constexpr std::pair<SVAccount::Service, const char*> ServiceNames[] {
    { SVAccount::Calendars, "calendars" },
    { SVAccount::Reminders, "reminders" },
    { SVAccount::Contacts,  "contacts" },
    { SVAccount::Mail,      "mail" },
};

/* ------------------------------------------ Writing ------------------------------------------ */

static std::string NewUUID() noexcept
{
    unsigned char b[16] {};

    for (size_t done { 0 }; done < sizeof(b);)
    {
        const auto n { getrandom(b + done, sizeof(b) - done, 0) };

        if (n > 0)
            done += size_t(n);
    }

    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;

    std::string s;

    for (size_t i = 0; i < sizeof(b); i++)
    {
        static constexpr char digits[] { "0123456789ABCDEF" };

        if (i == 4 || i == 6 || i == 8 || i == 10)
            s += '-';

        s += digits[b[i] >> 4];
        s += digits[b[i] & 15];
    }

    return s;
}

namespace
{
    /// The keys of a dict, written in order.
    struct Dict
    {
        std::string xml, indent;

        void raw(const char *key, const std::string &value) { xml += indent + "<key>" + key + "</key>\n" + indent + value + "\n"; }
        void text(const char *key, std::string value)
        {
            std::replace_if(value.begin(), value.end(), [](unsigned char c){ return c < 32; }, ' ');
            raw(key, "<string>" + XmlEscape(value) + "</string>");
        }
        void number(const char *key, UInt32 value) { raw(key, "<integer>" + std::to_string(value) + "</integer>"); }
        void boolean(const char *key, bool value) { raw(key, value ? "<true/>" : "<false/>"); }

        // What every payload has
        void payload(const char *type, const std::string &name)
        {
            const std::string uuid { NewUUID() };
            text("PayloadType", type);
            number("PayloadVersion", 1);
            text("PayloadIdentifier", "org.cuarzo.accounts." + uuid);
            text("PayloadUUID", uuid);
            text("PayloadDisplayName", name);
        }

        void services(const SVAccount &a, UInt32 of)
        {
            std::string names;

            for (const auto &[service, name] : ServiceNames)
                if ((of & service) && a.uses(service))
                    names += (names.empty() ? "" : ",") + std::string(name);

            text(KeyServices, names);
        }
    };
}

static const char *SecurityName(SVMailServer::Security s) noexcept
{
    return s == SVMailServer::Security::TLS ? "tls" : s == SVMailServer::Security::STARTTLS ? "starttls" : "none";
}

static void WriteMailServer(Dict &d, const std::string &prefix, const char *securityKey, const SVMailServer &s)
{
    d.text((prefix + "MailServerHostName").c_str(), s.host);
    d.number((prefix + "MailServerPortNumber").c_str(), s.port);
    d.boolean((prefix + "MailServerUseSSL").c_str(), s.security != SVMailServer::Security::None);
    d.text((prefix + "MailServerAuthentication").c_str(), s.username.empty() ? "EmailAuthNone" : "EmailAuthPassword");

    if (!s.username.empty())
        d.text((prefix + "MailServerUsername").c_str(), s.username);

    d.text(securityKey, SecurityName(s.security));
}

/// @p prefix: "CalDAV" or "CardDAV".
static void WriteDAV(Dict &d, const std::string &prefix, const SVAccount &a, const std::string &url)
{
    const std::string port { UrlPart(url, CURLUPART_PORT) };
    const bool ssl { Lower(UrlPart(url, CURLUPART_SCHEME)) != "http" };
    d.text((prefix + "AccountDescription").c_str(), a.description);
    d.text((prefix + "HostName").c_str(), UrlPart(url, CURLUPART_HOST));
    d.number((prefix + "Port").c_str(), port.empty() ? (ssl ? 443 : 80) : UInt32(std::atoi(port.c_str())));
    d.boolean((prefix + "UseSSL").c_str(), ssl);
    d.text((prefix + "Username").c_str(), a.username);

    // In another host (iCloud's contacts): found again from it
    if (!a.principal.empty() && Origin(a.principal) == Origin(url))
        d.text((prefix + "PrincipalURL").c_str(), a.principal);
}

std::string SVAccountProfile::Write(const std::vector<SVAccount> &accounts) noexcept
{
    std::string payloads;

    const auto add { [&payloads](const Dict &d){ payloads += "\t\t<dict>\n" + d.xml + "\t\t</dict>\n"; } };

    for (const SVAccount &a : accounts)
    {
        if (a.type == SVAccount::Type::Mail)
        {
            Dict d { {}, "\t\t\t" };
            d.payload(TypeMail, a.description);
            d.text("EmailAccountDescription", a.description);
            d.text("EmailAccountName", a.fullName);
            d.text("EmailAccountType", a.mail.protocol == SVMailSettings::Protocol::POP ? "EmailTypePOP" : "EmailTypeIMAP");
            d.text("EmailAddress", a.email);
            WriteMailServer(d, "Incoming", KeyIncomingSecurity, a.mail.incoming);
            WriteMailServer(d, "Outgoing", KeyOutgoingSecurity, a.mail.outgoing);
            d.boolean("OutgoingPasswordSameAsIncomingPassword", true);
            d.services(a, SVAccount::Mail);
            add(d);
            continue;
        }

        const std::string group { NewUUID() };
        constexpr UInt32 calendars { SVAccount::Calendars | SVAccount::Reminders };

        // Also when it's used for nothing: the account has to be somewhere
        if ((a.services & calendars) || !a.uses(SVAccount::Contacts))
        {
            Dict d { {}, "\t\t\t" };
            d.payload(TypeCalDAV, a.description);
            WriteDAV(d, "CalDAV", a, a.server);
            d.text(KeyAccount, group);
            d.services(a, calendars);
            add(d);
        }

        if (a.uses(SVAccount::Contacts))
        {
            Dict d { {}, "\t\t\t" };
            d.payload(TypeCardDAV, a.description);
            WriteDAV(d, "CardDAV", a, a.addressBookHome.empty() ? a.server : a.addressBookHome);
            d.text(KeyAccount, group);
            d.services(a, SVAccount::Contacts);
            add(d);
        }
    }

    Dict root { {}, "\t" };
    root.payload("Configuration", "Internet Accounts");
    root.text("PayloadDescription", "Internet accounts, without their passwords.");
    root.raw("PayloadContent", "<array>\n" + payloads + "\t</array>");

    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\">\n<dict>\n" + root.xml + "</dict>\n</plist>\n";
}

/* ------------------------------------------ Reading ------------------------------------------ */

static bool Named(const xmlNode *n, const char *name) noexcept
{
    return n && n->type == XML_ELEMENT_NODE && xmlStrcmp(n->name, BAD_CAST name) == 0;
}

static const xmlNode *Element(const xmlNode *n) noexcept
{
    while (n && n->type != XML_ELEMENT_NODE)
        n = n->next;

    return n;
}

/// The value of @p key in @p dict, nullptr if it has none.
static const xmlNode *Value(const xmlNode *dict, const std::string &key) noexcept
{
    for (const xmlNode *n { Element(dict->children) }; n; n = Element(n->next))
        if (Named(n, "key") && Text(n) == key)
            return Element(n->next);

    return nullptr;
}

/// In one line (they're stored one per line).
static std::string TextOf(const xmlNode *dict, const std::string &key) noexcept
{
    const xmlNode *n { Value(dict, key) };

    if (!Named(n, "string"))
        return {};

    std::string s { Text(n) };
    std::replace_if(s.begin(), s.end(), [](unsigned char c){ return c < 32 || c == 127; }, ' ');
    return Trim(s);
}

static UInt16 PortOf(const xmlNode *dict, const std::string &key) noexcept
{
    const xmlNode *n { Value(dict, key) };
    const int port { Named(n, "integer") ? std::atoi(Text(n).c_str()) : 0 };
    return port > 0 && port < 65536 ? UInt16(port) : 0;
}

static bool BoolOf(const xmlNode *dict, const std::string &key, bool otherwise) noexcept
{
    const xmlNode *n { Value(dict, key) };
    return Named(n, "true") ? true : Named(n, "false") ? false : otherwise;
}

/// A host name or IP address, and nothing else (no user, port or path).
static std::string HostOf(const xmlNode *dict, const std::string &key) noexcept
{
    std::string host { Lower(TextOf(dict, key)) };

    if (host.size() > 2 && host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);

    const bool ip6 { std::count(host.begin(), host.end(), ':') > 1 };
    const bool valid { !host.empty() && host.front() != '-' && std::all_of(host.begin(), host.end(), [ip6](unsigned char c){
        return c >= 128 || std::isalnum(c) || c == '.' || c == '-' || c == '_' || (ip6 && c == ':'); }) };

    return valid ? host : std::string();
}

static UInt32 ServicesOf(const xmlNode *dict, UInt32 otherwise) noexcept
{
    if (!Value(dict, KeyServices))
        return otherwise;

    const std::string names { "," + TextOf(dict, KeyServices) + "," };
    UInt32 services { 0 };

    for (const auto &[service, name] : ServiceNames)
        if ((otherwise & service) && names.find("," + std::string(name) + ",") != std::string::npos)
            services |= service;

    return services;
}

static SVMailServer ReadMailServer(const xmlNode *dict, const std::string &prefix, const char *securityKey, UInt16 tlsPort, UInt16 startPort) noexcept
{
    using Security = SVMailServer::Security;
    SVMailServer s;
    s.host = HostOf(dict, prefix + "MailServerHostName");
    s.port = PortOf(dict, prefix + "MailServerPortNumber");
    s.username = TextOf(dict, prefix + "MailServerUsername");

    const bool ssl { BoolOf(dict, prefix + "MailServerUseSSL", true) };
    const std::string security { TextOf(dict, securityKey) };

    if (s.port == 0)
        s.port = ssl ? tlsPort : startPort;

    // The standard key only tells whether it's encrypted: how is told by the port
    if (security == "tls")
        s.security = Security::TLS;
    else if (security == "starttls" || (ssl && (s.port == 143 || s.port == 110 || s.port == 587 || s.port == 25)))
        s.security = Security::STARTTLS;
    else
        s.security = ssl ? Security::TLS : Security::None;

    // Never in plain text through the network, whatever the file says
    if (s.security == Security::None && !s.local())
        s.security = Security::STARTTLS;

    return s;
}

static bool ReadMail(const xmlNode *dict, SVAccount &a) noexcept
{
    a.type = SVAccount::Type::Mail;
    a.email = TextOf(dict, "EmailAddress");
    a.fullName = TextOf(dict, "EmailAccountName");
    a.description = TextOf(dict, "EmailAccountDescription");
    a.services = ServicesOf(dict, SVAccount::Mail);

    const bool pop { TextOf(dict, "EmailAccountType") == "EmailTypePOP" };
    a.mail.protocol = pop ? SVMailSettings::Protocol::POP : SVMailSettings::Protocol::IMAP;
    a.mail.incoming = ReadMailServer(dict, "Incoming", KeyIncomingSecurity, pop ? 995 : 993, pop ? 110 : 143);
    a.mail.outgoing = ReadMailServer(dict, "Outgoing", KeyOutgoingSecurity, 465, 587);

    // Profiles for many users leave these for each of them to type
    if (a.email.find('@') == std::string::npos || a.mail.incoming.host.empty() || a.mail.outgoing.host.empty())
        return false;

    if (a.mail.incoming.username.empty())
        a.mail.incoming.username = a.email;

    if (TextOf(dict, "OutgoingMailServerAuthentication") == "EmailAuthNone")
        a.mail.outgoing.username.clear();
    else if (a.mail.outgoing.username.empty())
        a.mail.outgoing.username = a.mail.incoming.username;

    a.server = a.mail.incoming.host;
    a.username = a.mail.incoming.username;

    if (a.description.empty())
        a.description = a.email;

    return true;
}

static bool ReadDAV(const xmlNode *dict, const std::string &prefix, UInt32 services, SVAccount &a) noexcept
{
    std::string host { HostOf(dict, prefix + "HostName") };
    a.type = SVAccount::Type::CalDAV;
    a.username = TextOf(dict, prefix + "Username");
    a.description = TextOf(dict, prefix + "AccountDescription");
    a.services = ServicesOf(dict, services);

    if (host.empty() || a.username.empty())
        return false;

    const bool ssl { BoolOf(dict, prefix + "UseSSL", true) };
    const UInt16 port { PortOf(dict, prefix + "Port") };
    const std::string name { host };

    if (host.find(':') != std::string::npos)
        host = "[" + host + "]";

    a.server = (ssl ? "https://" : "http://") + host + (port && port != (ssl ? 443 : 80) ? ":" + std::to_string(port) : "") + "/";

    // The principal (a URL or a path) tells where in the server, but not to go to another one
    std::string principal { TextOf(dict, prefix + "PrincipalURL") };

    if (principal.starts_with('/'))
        principal = Origin(a.server) + principal;

    if (!principal.empty() && UrlPart(principal, CURLUPART_USER).empty() && Origin(principal) == Origin(a.server))
        a.server = a.principal = principal;

    if (a.description.empty())
        a.description = name;

    return true;
}

/// "contacts.icloud.com" → "icloud.com"
static std::string Domain(const std::string &url) noexcept
{
    const std::string host { Lower(UrlPart(url, CURLUPART_HOST)) };
    const auto last { host.rfind('.') };

    if (last == std::string::npos || last == 0 || host.find_first_not_of("0123456789.") == std::string::npos || host.front() == '[')
        return host;

    const auto dot { host.rfind('.', last - 1) };
    return dot == std::string::npos ? host : host.substr(dot + 1);
}

SVAccountProfile::Content SVAccountProfile::Read(const std::string &text) noexcept
{
    Content out;
    out.error = "It isn't a configuration profile.";

    // Signed ones have the XML inside
    const auto start { text.find("<?xml") }, end { text.rfind("</plist>") };

    if (start == std::string::npos || end == std::string::npos || end < start)
        return out;

    // Nothing is loaded from the network, and entities aren't expanded
    const std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc {
        xmlReadMemory(text.data() + start, int(end + 8 - start), nullptr, nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), &xmlFreeDoc };

    const xmlNode *plist { doc ? xmlDocGetRootElement(doc.get()) : nullptr };
    const xmlNode *root { Named(plist, "plist") ? Element(plist->children) : nullptr };
    const xmlNode *content { Named(root, "dict") ? Value(root, "PayloadContent") : nullptr };

    if (!Named(content, "array"))
        return out;

    out.error.clear();

    // Where each DAV payload came from: to put together the ones of the same account
    struct Part { size_t index; std::string group; bool calendars, contacts; };
    std::vector<Part> parts;

    for (const xmlNode *n { Element(content->children) }; n; n = Element(n->next))
    {
        if (!Named(n, "dict"))
            continue;

        const std::string type { TextOf(n, "PayloadType") };
        SVAccount a;

        if (type == TypeMail)
        {
            if (ReadMail(n, a))
                out.accounts.emplace_back(std::move(a));
            else
                out.unsupported++;
        }
        else if (type == TypeCalDAV || type == TypeCardDAV)
        {
            const bool calendars { type == TypeCalDAV };

            if (!(calendars ? ReadDAV(n, "CalDAV", SVAccount::Calendars | SVAccount::Reminders, a) : ReadDAV(n, "CardDAV", SVAccount::Contacts, a)))
            {
                out.unsupported++;
                continue;
            }

            const std::string group { TextOf(n, KeyAccount) };

            // The other half of an account: told by us, or the same user in the same provider
            const auto other { std::find_if(parts.begin(), parts.end(), [&](const Part &o){
                const SVAccount &b { out.accounts[o.index] };
                return (calendars ? !o.calendars : !o.contacts) && b.username == a.username && o.group == group &&
                    (!group.empty() || Domain(b.server) == Domain(a.server)); }) };

            if (other == parts.end())
            {
                parts.push_back({ out.accounts.size(), group, calendars, !calendars });
                out.accounts.emplace_back(std::move(a));
                continue;
            }

            SVAccount &b { out.accounts[other->index] };
            other->calendars = other->contacts = true;
            a.services |= b.services;

            // Found from its calendars' server
            if (calendars)
                b = std::move(a);
            else
                b.services = a.services;
        }
        else if (type == "com.apple.eas.account" || type == "com.apple.ews.account" || type == "com.apple.google-oauth" || type == "com.apple.ldap.account")
            out.unsupported++;
    }

    // Only contacts, in iCloud: the account is found from its calendars' server
    for (const Part &o : parts)
        if (SVAccount &a { out.accounts[o.index] }; !o.calendars && Domain(a.server) == "icloud.com")
        {
            a.server = "https://caldav.icloud.com/";
            a.principal.clear();
        }

    return out;
}

bool SVAccountProfile::Same(const SVAccount &a, const SVAccount &b) noexcept
{
    if (a.type != b.type)
        return false;

    if (a.type == SVAccount::Type::Mail)
        return a.mail.protocol == b.mail.protocol && Lower(a.mail.incoming.host) == Lower(b.mail.incoming.host) &&
               a.mail.incoming.username == b.mail.incoming.username;

    // iCloud answers from other hosts ("p42-caldav.icloud.com")
    return a.username == b.username && Domain(a.server) == Domain(b.server) &&
        (a.principal.empty() || b.principal.empty() || UrlPart(a.principal, CURLUPART_PATH) == UrlPart(b.principal, CURLUPART_PATH));
}
