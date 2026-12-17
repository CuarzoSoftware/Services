#ifndef CZ_SVACCOUNTS_H
#define CZ_SVACCOUNTS_H

#include <CZ/Services/Services.h>
#include <CZ/Services/SVCalDAV.h>
#include <CZ/Services/SVMail.h>
#include <CZ/Core/CZObject.h>
#include <CZ/Core/CZSignal.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

/// An Internet account added in System Settings (Internet Accounts).
struct CZ::SVAccount
{
    /// The kind of account.
    enum class Type
    {
        CalDAV, ///< A CalDAV server, with a user name and password
        Mail    ///< Mail servers (IMAP or POP, and SMTP), with a user name and password
    };

    /// What the account is used for (bit flags, see services).
    enum Service : CZ::UInt32
    {
        Calendars   = 1 << 0,
        Reminders   = 1 << 1,
        Contacts    = 1 << 2,
        Mail        = 1 << 3,
        Notes       = 1 << 4
    };

    std::string id;             ///< Unique, never changes (made by SVAccounts::add())
    Type type { Type::CalDAV };
    std::string description;    ///< Its name, shown in lists (e.g. "Work"; the server's name by default)
    std::string server;         ///< The URL its server answered at (Mail: the host of the incoming one)
    std::string username;
    std::string principal;      ///< CalDAV: the user's principal URL
    std::string calendarHome;   ///< CalDAV: where their calendars are
    std::string addressBookHome; ///< CardDAV: where their contacts are (empty: not known, see SVCardDAV::findHome())
    std::string email;          ///< Mail: its address
    std::string fullName;       ///< Mail: who its messages are from ("Ana Rojas")
    SVMailSettings mail;        ///< Mail: its servers
    CZ::UInt32 services { Calendars };  ///< Turned on (see Service)

    /// @p service is turned on.
    bool uses(Service service) const noexcept { return services & service; }

    /// "CalDAV", "IMAP" or "POP".
    std::string typeName() const noexcept;

    /// @cond INTERNAL
    bool secretInFile { false };
    /// @endcond
};

/**
 * @brief The Internet accounts added in System Settings, their passwords, and which apps may use them.
 *
 * The accounts are stored in `$XDG_CONFIG_HOME/cz-accounts/accounts.conf` (re-read when another
 * process changes it: see onChanged), their passwords in the keyring (the Secret Service, e.g.
 * gnome-keyring or KWallet) or, if there's no keyring service, in a file only the user can read
 * (`$XDG_DATA_HOME/cz-accounts/secrets`).
 *
 * **Apps** list accounts() freely, but get their passwords only once the user allowed them (like
 * macOS asks "“App” would like to access your accounts"): requestAccess() asks the first time,
 * with a dialog shown by System Settings (`cz-settings --account-access <app id>`). The answer is
 * remembered (see access()) and can be changed in System Settings.
 *
 * @note Like macOS's prompts for unsandboxed apps, this is consent, not isolation: any program the
 *       user runs can read their own files and keyring. It keeps well-behaved apps from using
 *       accounts the user didn't let them use.
 *
 * **System Settings** manages them: discoverCalDAV(), discoverMail(), add(), update(), remove(), setAccess().
 *
 * Shared by the process: see GetOrMake().
 */
class CZ::SVAccounts final : public CZ::CZObject
{
public:
    /// Whether an app may use the accounts' passwords.
    enum class Access
    {
        Undecided,  ///< Not asked yet
        Allowed,
        Denied
    };

    /// System Settings: always allowed (it manages them).
    static constexpr const char *ManagerAppId { "org.cuarzo.Settings" };

    /// The instance, made if there's none (it lives while some shared pointer to it does).
    static std::shared_ptr<SVAccounts> GetOrMake() noexcept;

    /// The instance, nullptr if there's none.
    static std::shared_ptr<SVAccounts> Get() noexcept;

    ~SVAccounts() noexcept;

    /// The accounts, in the order they were added.
    const std::vector<SVAccount> &accounts() const noexcept { return m_accounts; }

    /// The account @p id, nullptr if there's none.
    const SVAccount *find(const std::string &id) const noexcept;

    /// The accounts or the apps' access changed (here or in another process).
    CZ::CZSignal<> onChanged;

    /* --------------------------------------- Apps --------------------------------------- */

    /// Whether @p appId (its desktop entry id, e.g. "org.cuarzo.Calendar") may use the passwords.
    Access access(const std::string &appId) const noexcept;

    /**
     * @brief Asks the user whether @p appId may use the accounts, if not asked before.
     *
     * Calls @p done with the answer: right away if it was given before, else once the user
     * answers the dialog (false if they close it without answering, they'll be asked again).
     */
    void requestAccess(const std::string &appId, std::function<void(bool allowed)> done) noexcept;

    /**
     * @brief Reads the password of the account @p accountId for @p appId (allowed: see requestAccess()).
     *
     * Off the UI thread (the keyring may ask the user to unlock it). @p done gets nothing if
     * @p appId isn't allowed, there's no such account, or it couldn't be read.
     */
    void password(const std::string &accountId, const std::string &appId,
                  std::function<void(std::optional<std::string> password)> done) noexcept;

    /* ---------------------------------- System Settings ---------------------------------- */

    /// The apps that were asked (or set), and their answer, by app id.
    const std::vector<std::pair<std::string, Access>> &accessList() const noexcept { return m_access; }

    /// Changes (or, with Undecided, forgets) the answer of @p appId.
    void setAccess(const std::string &appId, Access access) noexcept;

    /**
     * @brief Finds the CalDAV server, principal and calendars of an account (see SVCalDAV::discover())
     *        and its contacts, if it has them (SVCalDAVDiscovery::addressBookHome), off the UI thread.
     *
     * @param address An email address, host name or URL.
     */
    void discoverCalDAV(const std::string &address, const std::string &username, const std::string &password,
                        std::function<void(const SVCalDAVDiscovery &discovery)> done) noexcept;

    /// Finds the servers of a mail account and signs in to them (see SVMail::Discover()), off the UI thread.
    void discoverMail(const SVMail::Request &request, std::function<void(const SVMailDiscovery &discovery)> done) noexcept;

    /// Signs in to the servers of @p settings, and only them (see SVMail::Check()), off the UI thread.
    void checkMail(const SVMailSettings &settings, const std::string &password, std::function<void(const SVMailDiscovery &discovery)> done) noexcept;

    /// Done with an operation: an error for the user if it failed.
    using Done = std::function<void(bool ok, const std::string &error)>;

    /**
     * @brief Adds @p account (its id made here) and stores @p password (the keyring may ask the
     *        user to unlock it, or to create one).
     */
    void add(SVAccount account, const std::string &password, Done done = {}) noexcept;

    /// Saves the changes of an account (everything but its id and password).
    void update(const SVAccount &account) noexcept;

    /// Removes the account @p id and its password.
    void remove(const std::string &id, Done done = {}) noexcept;

    /// @cond INTERNAL
    struct Private;
    /// @endcond

private:
    SVAccounts() noexcept;
    std::unique_ptr<Private> m_imp;
    std::vector<SVAccount> m_accounts;
    std::vector<std::pair<std::string, Access>> m_access;
};

#endif // CZ_SVACCOUNTS_H
