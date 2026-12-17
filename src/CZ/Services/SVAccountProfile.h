#ifndef CZ_SVACCOUNTPROFILE_H
#define CZ_SVACCOUNTPROFILE_H

#include <CZ/Services/SVAccounts.h>
#include <string>
#include <vector>

/**
 * @brief Internet accounts in a file, to take them to another computer: without their passwords.
 *
 * The format is the configuration profile of Apple's devices (`.mobileconfig`, an XML property
 * list), which macOS and iOS also open, with a payload for each thing an account is used for:
 *
 * - `com.apple.mail.managed`: IMAP or POP, and SMTP
 * - `com.apple.caldav.account`: calendars and reminders
 * - `com.apple.carddav.account`: contacts
 *
 * Some keys of our own (`Cuarzo...`, others ignore them) tell what the standard ones can't: which
 * payloads are the same account, what it's used for and how its mail servers are encrypted.
 *
 * Passwords are never written, and the ones a file may have are ignored.
 */
class CZ::SVAccountProfile
{
public:
    /// What Read() found.
    struct Content
    {
        /// Without id. CalDAV: only what's needed to find the rest again (see SVAccounts::discoverCalDAV()
        /// with SVAccount::server).
        std::vector<SVAccount> accounts;
        CZ::UInt32 unsupported { 0 };   ///< Accounts of other kinds (e.g. Exchange), or incomplete
        std::string error;              ///< For the user: it's not a profile (empty: it is)
    };

    static constexpr const char *Extension { ".mobileconfig" };
    static constexpr const char *MimeType { "application/x-apple-aspen-config" };

    /// The profile with @p accounts.
    static std::string Write(const std::vector<SVAccount> &accounts) noexcept;

    /**
     * @brief The accounts of the profile @p text.
     *
     * Signed profiles are read too, but their signature isn't checked: show the user the servers
     * before asking for a password.
     */
    static Content Read(const std::string &text) noexcept;

    /// @p a and @p b are the same user of the same server.
    static bool Same(const SVAccount &a, const SVAccount &b) noexcept;
};

#endif // CZ_SVACCOUNTPROFILE_H
