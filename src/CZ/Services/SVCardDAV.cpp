#include <CZ/Services/SVCardDAV.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <algorithm>

using namespace CZ;
using namespace CZ::SVDAVHelpers;

std::string SVCardDAV::findHome(const std::string &server, const std::string &principal, Response &failed) noexcept
{
    static const std::string body {
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<d:propfind xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:carddav">)"
        R"(<d:prop><c:addressbook-home-set/><d:current-user-principal/></d:prop></d:propfind>)" };

    // Where to look for it, in order
    std::vector<std::string> candidates;
    const std::string host { Lower(UrlPart(server, CURLUPART_HOST)) };

    // Known providers with their contacts in another host
    static const std::vector<std::pair<std::string, std::string>> known {
        { "icloud.com", "https://contacts.icloud.com/" },
        { "fastmail.com", "https://carddav.fastmail.com/" },
        { "yahoo.com", "https://carddav.address.yahoo.com/" } };

    for (const auto &[domain, url] : known)
        if (host == domain || host.ends_with("." + domain))
            candidates.push_back(url);

    if (candidates.empty())
    {
        if (!principal.empty())
            candidates.push_back(principal);

        if (const std::string origin { Origin(server) }; !origin.empty())
        {
            candidates.push_back(server);
            candidates.push_back(origin + "/.well-known/carddav");
        }
    }

    failed = {};

    for (const std::string &candidate : candidates)
    {
        std::string url { candidate };

        // The address, then the principal it tells
        for (int i = 0; i < 2; i++)
        {
            Response r { request("PROPFIND", url, body, "0") };

            if (r.status != 207)
            {
                // It may have them: not known
                if (r.status == 0 || r.status == 401 || r.status == 429 || r.status >= 500)
                    failed = std::move(r);
                break;
            }

            std::string home, next;
            ForEachResponse(r.body, [&](const std::string &, const std::vector<xmlNode*> &props){
                if (home.empty())
                    home = Href(Prop(props, NsCardDAV, "addressbook-home-set"));

                if (next.empty())
                    next = Href(Prop(props, NsDAV, "current-user-principal"));
            });

            if (!home.empty())
            {
                failed = {};
                return Resolve(r.url, home);
            }

            if (next.empty())
                break;

            url = Resolve(r.url, next);
        }

        if (cancelled())
            break;
    }

    return {};
}

std::vector<SVCardDAVAddressBook> SVCardDAV::addressBooks(const std::string &home, Response &failed) noexcept
{
    static const std::string body {
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<d:propfind xmlns:d="DAV:" xmlns:cs="http://calendarserver.org/ns/">)"
        R"(<d:prop><d:resourcetype/><d:displayname/><cs:getctag/><d:sync-token/><d:current-user-privilege-set/></d:prop></d:propfind>)" };

    std::vector<SVCardDAVAddressBook> result;
    Response r { request("PROPFIND", home, body, "1") };

    const bool parsed { r.status == 207 && ForEachResponse(r.body, [&](const std::string &href, const std::vector<xmlNode*> &props){
        if (!Child(Prop(props, NsDAV, "resourcetype"), NsCardDAV, "addressbook"))
            return;

        SVCardDAVAddressBook book;
        book.url = Resolve(r.url, href);
        book.name = Text(Prop(props, NsDAV, "displayname"));
        book.ctag = Text(Prop(props, NsCS, "getctag"));
        book.readOnly = ReadOnly(props);

        if (book.ctag.empty())
            book.ctag = Text(Prop(props, NsDAV, "sync-token"));

        if (book.name.empty())
            book.name = LastPart(book.url);

        result.push_back(std::move(book));
    }) };

    if (!parsed)
    {
        failed = std::move(r);
        failed.error = failed.status == 207 ? "The server's answer isn't valid" : ErrorOf(failed);
    }

    return result;
}

std::vector<SVDAVResource> SVCardDAV::cardTags(const std::string &url, Response &failed) noexcept
{
    // Not an addressbook-query: some servers only return a part of what it finds
    static const std::string body {
        R"(<?xml version="1.0" encoding="utf-8"?>)"
        R"(<d:propfind xmlns:d="DAV:"><d:prop><d:resourcetype/><d:getetag/></d:prop></d:propfind>)" };

    std::vector<SVDAVResource> result;
    Response r { request("PROPFIND", url, body, "1") };

    const bool parsed { r.status == 207 && ForEachResponse(r.body, [&](const std::string &href, const std::vector<xmlNode*> &props){
        const std::string etag { Text(Prop(props, NsDAV, "getetag")) };

        // Not the address book itself
        if (!etag.empty() && !Child(Prop(props, NsDAV, "resourcetype"), NsDAV, "collection"))
            result.push_back({ Resolve(r.url, href), etag, {} });
    }) };

    if (!parsed)
    {
        failed = std::move(r);
        failed.error = failed.status == 207 ? "The server's answer isn't valid" : ErrorOf(failed);
    }

    return result;
}

std::vector<SVDAVResource> SVCardDAV::fetchCards(const std::string &url, const std::vector<std::string> &hrefs, Response &failed) noexcept
{
    static constexpr size_t Batch { 50 };
    std::vector<SVDAVResource> result;

    for (size_t first = 0; first < hrefs.size(); first += Batch)
    {
        std::string body {
            R"(<?xml version="1.0" encoding="utf-8"?>)"
            R"(<c:addressbook-multiget xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:carddav">)"
            R"(<d:prop><d:getetag/><c:address-data/></d:prop>)" };

        // Paths (what servers expect in hrefs), not whole URLs
        for (size_t i = first; i < std::min(hrefs.size(), first + Batch); i++)
        {
            const std::string path { UrlPart(hrefs[i], CURLUPART_PATH) };
            body += "<d:href>" + XmlEscape(path.empty() ? hrefs[i] : path) + "</d:href>";
        }

        body += "</c:addressbook-multiget>";

        Response r { request("REPORT", url, body, "0") };

        const bool parsed { r.status == 207 && ForEachResponse(r.body, [&](const std::string &href, const std::vector<xmlNode*> &props){
            if (std::string data { Text(Prop(props, NsCardDAV, "address-data")) }; !data.empty())
                result.push_back({ Resolve(r.url, href), Text(Prop(props, NsDAV, "getetag")), std::move(data) });
        }) };

        if (!parsed)
        {
            failed = std::move(r);
            failed.error = failed.status == 207 ? "The server's answer isn't valid" : ErrorOf(failed);
            return result;
        }
    }

    return result;
}

SVDAV::Response SVCardDAV::putCard(const std::string &href, const std::string &vcard, const std::string &etag) noexcept
{
    return request("PUT", href, vcard, "", "text/vcard; charset=utf-8",
                   { etag.empty() ? std::string("If-None-Match: *") : "If-Match: " + etag });
}

SVDAV::Response SVCardDAV::deleteCard(const std::string &href, const std::string &etag) noexcept
{
    return request("DELETE", href, "", "", "", etag.empty() ? std::vector<std::string>{} : std::vector<std::string>{ "If-Match: " + etag });
}

SVDAV::Response SVCardDAV::photo(const std::string &url, const std::string &home) noexcept
{
    const std::string host { Lower(UrlPart(url, CURLUPART_HOST)) }, homeHost { Lower(UrlPart(home, CURLUPART_HOST)) };
    const bool same { !host.empty() && Origin(url) == Origin(home) };
    const bool icloud { Lower(UrlPart(url, CURLUPART_SCHEME)) == "https" && host.ends_with(".icloud.com") && homeHost.ends_with(".icloud.com") };

    if (!same && !icloud)
        return {};

    return request("GET", url);
}
