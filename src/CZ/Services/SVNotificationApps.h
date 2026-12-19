#ifndef CZ_SVNOTIFICATIONAPPS_H
#define CZ_SVNOTIFICATIONAPPS_H

#include <CZ/Services/Services.h>
#include <filesystem>
#include <string>
#include <vector>

/**
 * @brief Which apps may send notifications: the user's answers, like macOS's.
 *
 * The notifications daemon (Gazette) asks the first time an app sends one, and System Settings'
 * Notifications pane turns each app's notifications on or off. Both read and write
 * `$XDG_CONFIG_HOME/cz-gazette/apps.conf`:
 *
 * @code
 * [Apps]
 * org.cuarzo.Calendar=allow
 * org.mozilla.firefox=deny
 * @endcode
 *
 * Apps are known by their desktop file id without ".desktop" (SVNotification::desktopEntry).
 */
struct CZ::SVNotificationApps
{
    /// What to do with an app's notifications.
    enum class Permission
    {
        Ask,     ///< Never answered: ask the user
        Allowed, ///< Shown
        Denied   ///< Dropped
    };

    /// An app answered for.
    struct App
    {
        std::string id;      ///< Its desktop file id, e.g. "org.cuarzo.Calendar"
        bool allowed { true };
    };

    /// The apps answered for, sorted by id.
    std::vector<App> apps;

    /// Reads the file (none: no apps).
    static SVNotificationApps Load() noexcept;

    /// Writes the file (replacing it at once, so its readers never see half of it).
    bool save() const noexcept;

    /// `$XDG_CONFIG_HOME/cz-gazette/apps.conf`
    static std::filesystem::path File() noexcept;

    /**
     * @brief The system's own alerts (System Settings' id, e.g. the low battery ones): always
     *        shown, never asked for nor listed.
     */
    static bool AlwaysAllowed(const std::string &id) noexcept;

    /// The answer for @p id (Allowed for AlwaysAllowed() ones).
    Permission permission(const std::string &id) const noexcept;

    /// Answers for @p id (added if it's not there).
    void set(const std::string &id, bool allowed) noexcept;
};

#endif // CZ_SVNOTIFICATIONAPPS_H
