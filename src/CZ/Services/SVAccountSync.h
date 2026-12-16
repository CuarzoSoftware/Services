#ifndef CZ_SVACCOUNTSYNC_H
#define CZ_SVACCOUNTSYNC_H

#include <CZ/Services/SVAccounts.h>
#include <CZ/Services/SVDAV.h>
#include <CZ/Core/CZBusWorker.h>
#include <CZ/Core/CZLogger.h>
#include <CZ/Core/CZObject.h>
#include <CZ/Core/CZTimer.h>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

/**
 * @brief Keeps what an app has of the Internet accounts up to date (e.g. the calendars of
 *        Calendar), deciding when to sync each one.
 *
 * Used by the app's task (see cz-taskd), so it works while the app is closed. What is synced, and
 * how, is up to the app: see Client. This class:
 *
 * - Syncs every few minutes, when the accounts change, and when told that there are changes to
 *   send or that the user asked for it (see filesChanged()). Sooner if changes couldn't be sent.
 * - Only uses the accounts which have the service on, and only if the user lets the app use them
 *   (see SVAccounts::access(); it never asks). What's stored of the others is removed.
 * - Reads their passwords once. An account whose password is rejected, or can't be read, waits
 *   until something changes (the keyring may ask the user each time).
 * - Never syncs an account twice at once: if it's asked to meanwhile, it does it again afterwards.
 */
class CZ::SVAccountSync final : public CZObject
{
public:
    /// How a sync went.
    struct Result
    {
        bool ok { false };              ///< Everything is up to date
        bool unauthorized { false };    ///< The server rejected the password
        std::string error;              ///< Why it isn't ok, for the log
        std::vector<std::string> log;   ///< Things to tell in the log

        /// @p response isn't what was expected (@p where: e.g. the calendar). Returns false.
        bool fail(const SVDAV::Response &response, const std::string &where = {}) noexcept;

        /// As above, for something else.
        bool fail(const std::string &reason, const std::string &where = {}) noexcept;
    };

    /// What the app provides. Every function is called from the main thread, except @ref sync.
    struct Client
    {
        std::string appId;              ///< The app the accounts are used as (e.g. "org.cuarzo.Calendar")
        std::string content;            ///< What's synced, for the log (e.g. "Calendars")
        SVAccount::Service service { SVAccount::Calendars }; ///< What the accounts must have on

        /// The ids of the accounts there's something stored of.
        std::function<std::vector<std::string>()> stored;

        /// Removes what's stored of an account.
        std::function<void(const std::string &id)> remove;

        /// Whether there are changes to send to an account.
        std::function<bool(const std::string &id)> pending;

        /// An account isn't being synced (called for each one at the start: the last process may have crashed).
        std::function<void(const std::string &id)> idle;

        /**
         * @brief Syncs @p account, **in a worker thread** (one at a time).
         *
         * It must not use anything the main thread does. Requests should stop once @p cancel is
         * true (see SVDAV::setCancelFlag()): the destructor waits for it.
         */
        std::function<void(const SVAccount &account, const std::string &password, const std::atomic<bool> &cancel, Result &result)> sync;

        /// Writes to the log.
        std::function<void(CZLogLevel level, const std::string &text)> log;
    };

    /// Starts syncing. Every function of @p client is needed.
    explicit SVAccountSync(Client client) noexcept;

    /// Cancels what's being synced, and waits for it.
    ~SVAccountSync() noexcept;

    /**
     * @brief The files of the app changed: syncs if there are changes to send.
     *
     * @param requested The user asked for it: syncs everything, also the accounts that were waiting.
     */
    void filesChanged(bool requested) noexcept;

private:
    /// @p now: also the accounts which are waiting.
    void sync(bool now) noexcept;
    void syncAccount(const SVAccount &account, const std::string &password) noexcept;
    void done(const std::string &id, const Result &result) noexcept;
    bool used(const SVAccount &account) const noexcept;

    Client m_client;
    std::shared_ptr<SVAccounts> m_accounts { SVAccounts::GetOrMake() };
    std::map<std::string, std::string> m_passwords;     // Of accounts already synced, by id
    std::map<std::string, bool> m_stopped;              // Accounts whose password failed, or couldn't be read
    std::map<std::string, bool> m_busy;                 // Syncing (true: once more after it)
    std::shared_ptr<int> m_alive { std::make_shared<int>(0) };
    std::atomic<bool> m_quit { false };
    CZTimer m_timer;
    std::unique_ptr<CZBusWorker> m_worker;
};

#endif // CZ_SVACCOUNTSYNC_H
