// Internet accounts in configuration profiles: written and read back, and the ones others make
#include <CZ/Services/SVAccountProfile.h>
#include <cstdio>

using namespace CZ;
using Security = SVMailServer::Security;

static int s_failed { 0 };
#define CHECK(x) do { if (!(x)) { s_failed++; std::printf("FAILED %d: %s\n", __LINE__, #x); } } while (0)

static std::string Profile(const std::string &payloads)
{
    return "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>PayloadContent</key><array>" + payloads + "</array></dict></plist>";
}

static std::string S(const char *key, const char *value) { return std::string("<key>") + key + "</key><string>" + value + "</string>"; }

int main()
{
    SVAccount mail;
    mail.id = "secret-id";
    mail.type = SVAccount::Type::Mail;
    mail.description = "Work & <Co>";
    mail.email = "ana@example.com";
    mail.fullName = "Ana Muñoz";
    mail.server = "imap.example.com";
    mail.username = "ana";
    mail.services = SVAccount::Mail;
    mail.mail.incoming = { "imap.example.com", 1993, Security::STARTTLS, "ana" };
    mail.mail.outgoing = { "smtp.example.com", 465, Security::TLS, "ana-out" };

    SVAccount dav;
    dav.description = "Cloud";
    dav.server = "https://cloud.example.com:8443/remote.php/dav/";
    dav.username = "ana";
    dav.principal = "https://cloud.example.com:8443/remote.php/dav/principals/users/ana/";
    dav.addressBookHome = "https://cloud.example.com:8443/remote.php/dav/addressbooks/users/ana/";
    dav.services = SVAccount::Calendars | SVAccount::Contacts;

    // Same provider and user as another one, contacts in another host, and turned off
    SVAccount icloud;
    icloud.description = "iCloud";
    icloud.server = "https://caldav.icloud.com/";
    icloud.username = "ana@example.com";
    icloud.principal = "https://p42-caldav.icloud.com/123/principal/";
    icloud.addressBookHome = "https://p42-contacts.icloud.com/123/carddavhome/";
    icloud.services = SVAccount::Contacts;
    SVAccount off { dav };
    off.username = "other";
    off.services = 0;

    const std::string text { SVAccountProfile::Write({ mail, dav, icloud, off }) };
    CHECK(text.find("secret-id") == std::string::npos);
    auto c { SVAccountProfile::Read(text) };
    CHECK(c.error.empty() && c.unsupported == 0 && c.accounts.size() == 4);

    if (c.accounts.size() == 4)
    {
        const SVAccount &m { c.accounts[0] }, &d { c.accounts[1] }, &i { c.accounts[2] }, &o { c.accounts[3] };
        CHECK(m.mail == mail.mail && m.email == mail.email && m.fullName == mail.fullName && m.description == mail.description);
        CHECK(m.services == mail.services && m.username == "ana" && m.id.empty() && SVAccountProfile::Same(m, mail));
        CHECK(d.server == dav.principal && d.username == "ana" && d.services == dav.services && SVAccountProfile::Same(d, dav));
        CHECK(i.server == "https://caldav.icloud.com/" && i.services == SVAccount::Contacts && SVAccountProfile::Same(i, icloud));
        CHECK(o.services == 0 && !SVAccountProfile::Same(o, dav));
    }

    // Made by others: two payloads of an account, a password (ignored), STARTTLS told by the port, Exchange
    c = SVAccountProfile::Read("\x30\x82signature" + Profile(
        "<dict>" + S("PayloadType", "com.apple.caldav.account") + S("CalDAVHostName", "caldav.fastmail.com") + S("CalDAVUsername", "a@b.c") + S("CalDAVPrincipalURL", "/dav/principals/user/a@b.c/") + S("CalDAVPassword", "hunter2") + "</dict>"
        "<dict>" + S("PayloadType", "com.apple.carddav.account") + S("CardDAVHostName", "carddav.fastmail.com") + S("CardDAVUsername", "a@b.c") + "</dict>"
        "<dict>" + S("PayloadType", "com.apple.mail.managed") + S("EmailAddress", "a@b.c") + S("EmailAccountType", "EmailTypePOP") + S("IncomingMailServerHostName", "pop.b.c") + S("IncomingPassword", "hunter2") +
            S("OutgoingMailServerHostName", "smtp.b.c") + "<key>OutgoingMailServerPortNumber</key><integer>587</integer><key>OutgoingMailServerUseSSL</key><true/></dict>"
        "<dict>" + S("PayloadType", "com.apple.eas.account") + "</dict><dict>" + S("PayloadType", "com.apple.wifi.managed") + "</dict>") + "signature");
    CHECK(c.error.empty() && c.unsupported == 1 && c.accounts.size() == 2);

    if (c.accounts.size() == 2)
    {
        CHECK(c.accounts[0].server == "https://caldav.fastmail.com/dav/principals/user/a@b.c/");
        CHECK(c.accounts[0].services == (SVAccount::Calendars | SVAccount::Reminders | SVAccount::Contacts));
        const auto &m { c.accounts[1].mail };
        CHECK(m.protocol == SVMailSettings::Protocol::POP && m.incoming.port == 995 && m.incoming.security == Security::TLS && m.incoming.username == "a@b.c");
        CHECK(m.outgoing.security == Security::STARTTLS && m.outgoing.username == "a@b.c");
        CHECK(SVAccountProfile::Write(c.accounts).find("hunter2") == std::string::npos);
    }

    // Not to be trusted: plain text, names that aren't hosts, a principal somewhere else
    c = SVAccountProfile::Read(Profile(
        "<dict>" + S("PayloadType", "com.apple.mail.managed") + S("EmailAddress", "a@b.c") + S("IncomingMailServerHostName", "127.evil.com") + "<key>IncomingMailServerUseSSL</key><false/>" + S("OutgoingMailServerHostName", "127.0.0.1") + "<key>OutgoingMailServerUseSSL</key><false/></dict>"
        "<dict>" + S("PayloadType", "com.apple.caldav.account") + S("CalDAVHostName", "good.com@evil.com/") + S("CalDAVUsername", "a") + "</dict>"
        "<dict>" + S("PayloadType", "com.apple.caldav.account") + S("CalDAVHostName", "good.com") + S("CalDAVUsername", "a") + S("CalDAVPrincipalURL", "https://evil.com/p/") + "</dict>"));
    CHECK(c.unsupported == 1 && c.accounts.size() == 2);

    if (c.accounts.size() == 2)
    {
        CHECK(c.accounts[0].mail.incoming.security == Security::STARTTLS && c.accounts[0].mail.outgoing.security == Security::None);
        CHECK(c.accounts[1].server == "https://good.com/" && c.accounts[1].principal.empty());
    }

    for (const char *bad : { "", "bplist00", "<?xml version=\"1.0\"?><plist><dict></dict></plist>", "<?xml </plist>", "</plist><?xml" })
        CHECK(!SVAccountProfile::Read(bad).error.empty());

    std::printf(s_failed ? "%d failed\n" : "All right\n", s_failed);
    return s_failed ? 1 : 0;
}
