#ifndef CZ_SVDAVHELPERS_H
#define CZ_SVDAVHELPERS_H

/// @cond INTERNAL

#include <CZ/Services/SVDAV.h>
#include <curl/curl.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <functional>
#include <string_view>

/// Helpers of the WebDAV clients (SVCalDAV, SVCardDAV): URLs, their XML and DNS.
namespace CZ::SVDAVHelpers
{
    inline constexpr const char *NsDAV    { "DAV:" };
    inline constexpr const char *NsCalDAV { "urn:ietf:params:xml:ns:caldav" };
    inline constexpr const char *NsCardDAV { "urn:ietf:params:xml:ns:carddav" };
    inline constexpr const char *NsCS     { "http://calendarserver.org/ns/" };
    inline constexpr const char *NsApple  { "http://apple.com/ns/ical/" };

    std::string Trim(std::string_view s) noexcept;
    std::string Lower(std::string s) noexcept;
    bool StartsWith(std::string_view s, std::string_view prefix) noexcept;

    /// A part of @p url (CURLUPART_*), empty if it has none (or it isn't a URL).
    std::string UrlPart(const std::string &url, CURLUPart part) noexcept;

    /// "https://host[:port]" of @p url.
    std::string Origin(const std::string &url) noexcept;

    /// @p url without user name or password (curl puts them in the URLs of redirects).
    std::string WithoutCredentials(const std::string &url) noexcept;

    std::string UrlDecode(const std::string &s) noexcept;

    /// The last part of the path of @p url, decoded (a collection without a name is told by it).
    std::string LastPart(const std::string &url) noexcept;

    bool Is(const xmlNode *n, const char *ns, const char *name) noexcept;
    xmlNode *Child(const xmlNode *n, const char *ns, const char *name) noexcept;
    std::string Text(const xmlNode *n) noexcept;

    /// The href in @p n (e.g. a current-user-principal element).
    std::string Href(const xmlNode *n) noexcept;

    /**
     * @brief Calls @p fn with each response of a multistatus: its href and its props found (the
     *        prop elements of its 200 propstats, there may be more than one).
     *
     * @return false if @p body isn't a multistatus.
     */
    bool ForEachResponse(const std::string &body,
                         const std::function<void(const std::string &href, const std::vector<xmlNode*> &props)> &fn) noexcept;

    /// The first prop named @p name (in @p ns) among @p props.
    xmlNode *Prop(const std::vector<xmlNode*> &props, const char *ns, const char *name) noexcept;

    /// The account can't change the collection with these @p props (writable if the server doesn't say).
    bool ReadOnly(const std::vector<xmlNode*> &props) noexcept;

    std::string XmlEscape(const std::string &s) noexcept;

    /// The target and port of each SRV record of @p name (e.g. "_imaps._tcp.example.com"), by priority.
    std::vector<std::pair<std::string, UInt16>> LookupServers(const std::string &name) noexcept;

    /// The mail servers (MX records) of @p domain, by priority, lowercase.
    std::vector<std::string> LookupMX(const std::string &domain) noexcept;

    /// "https://target:port" of each `_caldavs._tcp.<domain>` SRV record, by priority.
    std::vector<std::string> LookupSRV(const std::string &domain) noexcept;

    /// Why @p r isn't the answer expected ("The server answered 500").
    std::string ErrorOf(const SVDAV::Response &r) noexcept;
}

/// @endcond

#endif // CZ_SVDAVHELPERS_H
