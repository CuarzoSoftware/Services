#ifndef CZ_SVCALDAV_H
#define CZ_SVCALDAV_H

#include <CZ/Services/SVDAV.h>
#include <string>
#include <vector>

/// A calendar of a CalDAV account (a collection of its calendar home).
struct CZ::SVCalDAVCalendar
{
    std::string url;            ///< Absolute
    std::string name;           ///< Its display name (the last part of its URL if it has none)
    std::string color;          ///< "#RRGGBB", empty if it has none
    std::string ctag;           ///< Changes whenever an event of it changes (empty if not supported)
    std::string syncToken;      ///< For sync-collection reports (empty if not supported)
    bool events { true };       ///< Holds events (VEVENT)
    bool todos { false };       ///< Holds reminders (VTODO)
    bool readOnly { false };    ///< The account can't change it (e.g. a subscription or shared read-only)
};

/// What SVCalDAV::discover() found (or why it failed).
struct CZ::SVCalDAVDiscovery
{
    /// Why it failed.
    enum class Error
    {
        None,           ///< It didn't
        InvalidInput,   ///< The address isn't a URL, host name or email address
        Unsupported,    ///< A provider that doesn't allow CalDAV with a password (e.g. Google)
        NotFound,       ///< No CalDAV server answered there
        Unauthorized,   ///< The user name or password was rejected
        Network,        ///< The server couldn't be reached (or its certificate isn't valid)
        Server,         ///< It answered something unexpected
        Cancelled       ///< See SVDAV::setCancelFlag()
    };

    Error error { Error::None };
    std::string message;        ///< For the user, empty if it didn't fail
    std::string server;         ///< The URL that answered (what to store as the account's server)
    std::string principal;      ///< The user's principal URL
    std::string calendarHome;   ///< Where their calendars are
    std::string addressBookHome; ///< Where their contacts are, if SVAccounts::discoverCalDAV() found them (see SVCardDAV)
    std::string displayName;    ///< The user's name, as the server knows it (may be empty)
    std::vector<SVCalDAVCalendar> calendars; ///< Found in calendarHome

    /// It found the account's calendars.
    bool ok() const noexcept { return error == Error::None; }
};

/**
 * @brief A CalDAV (RFC 4791) client: finds an account's calendars, and makes requests to its server.
 *
 * Every function blocks (network requests): call them off the UI thread (see SVDAV).
 */
class CZ::SVCalDAV : public CZ::SVDAV
{
public:
    using SVDAV::SVDAV;

    /**
     * @brief Finds the user's principal, calendar home and calendars.
     *
     * @param address An email address (the server is found from its domain: known providers,
     *        `/.well-known/caldav`, then DNS SRV records, see RFC 6764), a host name
     *        ("dav.example.com", HTTPS) or a URL (its path tried first if it has one).
     */
    SVCalDAVDiscovery discover(const std::string &address) noexcept;

    /// The calendars in @p calendarHome (empty if it failed: see @p error).
    std::vector<SVCalDAVCalendar> calendars(const std::string &calendarHome, std::string *error = nullptr) noexcept;

    /**
     * @brief The events of the calendar @p calendarUrl: their hrefs and ETags only (empty if it
     *        failed: see @p error).
     *
     * @param component What to list instead, e.g. "VTODO" for its reminders.
     */
    std::vector<SVCalDAVResource> eventTags(const std::string &calendarUrl, std::string *error = nullptr,
                                            const std::string &component = "VEVENT") noexcept;

    /**
     * @brief The resources @p hrefs of the calendar @p calendarUrl with their iCalendar text
     *        (calendar-multiget, asked for in batches). Ones that are gone aren't returned.
     */
    std::vector<SVCalDAVResource> fetchEvents(const std::string &calendarUrl, const std::vector<std::string> &hrefs,
                                              std::string *error = nullptr) noexcept;

    /**
     * @brief Creates or replaces the resource @p href with the iCalendar text @p ics.
     *
     * @param etag The ETag it's known to have (it's replaced only if it still has it, else the
     *        server answers 412), empty: creates it (only if it doesn't exist).
     */
    Response putEvent(const std::string &href, const std::string &ics, const std::string &etag) noexcept;

    /**
     * @brief Creates a calendar for events at @p url (a new one in the account's calendar home).
     *
     * @param color "#RRGGBB" (empty: the server's choice).
     * @return Why it failed, empty if it didn't.
     */
    std::string createCalendar(const std::string &url, const std::string &name, const std::string &color) noexcept;

    /**
     * @brief Creates a calendar that holds @p component ("VEVENT", or "VTODO": a list of reminders).
     *
     * The server's answer as it came (see createCalendar() for a text for the user): e.g. status 0
     * if it couldn't be reached (it can be tried again), 403 if it isn't allowed.
     */
    Response makeCalendar(const std::string &url, const std::string &name, const std::string &color, const std::string &component) noexcept;

    /**
     * @brief Changes the name (if not empty) or the color ("#RRGGBB", if not empty) of the
     *        calendar @p url. All or nothing: servers apply both or none.
     *
     * The response's status is the one of the change itself (200, or e.g. 403 if it isn't
     * allowed), not 207.
     */
    Response updateCalendar(const std::string &url, const std::string &name, const std::string &color) noexcept;

    /// Deletes the calendar @p url with all its events (for everyone who has it): there's no way back.
    std::string deleteCalendar(const std::string &url) noexcept;

    /// Deletes the resource @p href (only if it still has @p etag, if not empty).
    Response deleteEvent(const std::string &href, const std::string &etag) noexcept;
};

#endif // CZ_SVCALDAV_H
