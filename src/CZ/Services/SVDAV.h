#ifndef CZ_SVDAV_H
#define CZ_SVDAV_H

#include <CZ/Services/Services.h>
#include <atomic>
#include <string>
#include <vector>

/// A resource of a WebDAV collection (an event of a calendar, a card of an address book).
struct CZ::SVDAVResource
{
    std::string href;           ///< Absolute URL
    std::string etag;           ///< Changes whenever it changes
    std::string data;           ///< Its text, iCalendar or vCard (empty if only its ETag was asked for)
};

/**
 * @brief Makes requests to a WebDAV server: what SVCalDAV (calendars) and SVCardDAV (contacts) share.
 *
 * Every function blocks (network requests): call them off the UI thread. Requests authenticate
 * with the user name and password given (Basic or Digest), over HTTPS (plain HTTP only if the
 * address given says so), and follow redirects (never from HTTPS to HTTP).
 */
class CZ::SVDAV
{
public:
    /// An HTTP response.
    struct Response
    {
        long status { 0 };      ///< The HTTP status, 0 if it failed before getting one (see error)
        std::string body;
        std::string url;        ///< The URL that answered (after redirects): relative hrefs resolve against it
        std::string etag;       ///< Its ETag header, if any
        std::string error;      ///< Why it failed (network or TLS), empty if it got an answer

        /// It did what was asked for (2xx).
        bool ok() const noexcept { return status >= 200 && status < 300; }

        /// What was asked for isn't there (any more).
        bool gone() const noexcept { return status == 404 || status == 410; }

        /// It failed, but it may work later (no connection, the password, a busy server), instead of being refused for good.
        bool temporary() const noexcept
        {
            return status == 0 || status == 401 || status == 407 || status == 408 || status == 429 || status >= 500;
        }

        /// Why it failed, for the user: @ref error, or the status the server answered.
        std::string reason() const noexcept { return error.empty() ? "The server answered " + std::to_string(status) : error; }
    };

    SVDAV(const std::string &username, const std::string &password) noexcept;

    /**
     * @brief Requests fail as cancelled while @p flag is true (checked as they transfer, e.g. to
     *        stop a worker thread right away).
     */
    void setCancelFlag(const std::atomic<bool> *flag) noexcept { m_cancel = flag; }

    /**
     * @brief Makes a request (e.g. PROPFIND, REPORT, GET, PUT, DELETE) to @p url.
     *
     * @param depth The Depth header ("0", "1"), none if empty.
     * @param contentType Of @p body ("application/xml; charset=utf-8" if empty and there's a body).
     * @param headers More headers, e.g. "If-Match: \"etag\"".
     */
    Response request(const std::string &method, const std::string &url, const std::string &body = "",
                     const std::string &depth = "", const std::string &contentType = "",
                     const std::vector<std::string> &headers = {}) noexcept;

    /// @p href (absolute, or relative to @p base) as an absolute URL.
    static std::string Resolve(const std::string &base, const std::string &href) noexcept;

protected:
    bool cancelled() const noexcept { return m_cancel && m_cancel->load(); }
    std::string m_username, m_password;
    const std::atomic<bool> *m_cancel {};
};

#endif // CZ_SVDAV_H
