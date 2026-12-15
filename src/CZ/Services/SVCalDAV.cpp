#include <CZ/Services/SVCalDAV.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <algorithm>

using namespace CZ;
using namespace CZ::SVDAVHelpers;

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
            *error = ErrorOf(r);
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
            cal.name = LastPart(cal.url);

        // "#RRGGBB" or "#RRGGBBAA"
        if (const std::string color { Text(Prop(props, NsApple, "calendar-color")) }; color.size() >= 7 && color[0] == '#')
            cal.color = color.substr(0, 7);

        // Without the set it holds anything
        cal.todos = true;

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

        cal.readOnly = ReadOnly(props);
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
            *error = ErrorOf(r);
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
                *error = ErrorOf(r);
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
    return CalendarError(makeCalendar(url, name, color, "VEVENT"));
}

SVCalDAV::Response SVCalDAV::makeCalendar(const std::string &url, const std::string &name, const std::string &color, const std::string &component) noexcept
{
    return request("MKCALENDAR", url,
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<c:mkcalendar xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav" xmlns:a="http://apple.com/ns/ical/"><d:set><d:prop>)"
        + CalendarProps(name, color) +
        "<c:supported-calendar-component-set><c:comp name=\"" + XmlEscape(component) + "\"/></c:supported-calendar-component-set>"
        R"(</d:prop></d:set></c:mkcalendar>)");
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
