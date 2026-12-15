#ifndef CZ_SVSECRETS_H
#define CZ_SVSECRETS_H

#include <optional>
#include <string>

struct sd_bus;

namespace CZ::SVSecrets
{
    /// Where an account's password is stored.
    enum class Store
    {
        Keyring,    ///< The Secret Service (gnome-keyring, KWallet...)
        File        ///< $XDG_DATA_HOME/cz-accounts/secrets (0600), when there's no Secret Service
    };

    /**
     * @brief Stores @p secret for the account @p id (replacing its previous one), in the keyring
     *        if there's one (it may ask the user to unlock it or create one), else in the file.
     *
     * Blocking: @p bus is a user bus connection of the calling thread (nullptr: the file).
     *
     * @param where Set to where it was stored.
     * @return false if it couldn't be stored (see @p error), e.g. the user refused to unlock the keyring.
     */
    bool Save(sd_bus *bus, const std::string &id, const std::string &label, const std::string &secret,
              Store &where, std::string &error) noexcept;

    /// The secret of the account @p id, stored in @p where (it may ask the user to unlock the keyring).
    std::optional<std::string> Load(sd_bus *bus, const std::string &id, Store where) noexcept;

    /// Deletes the secret of the account @p id from both stores.
    void Delete(sd_bus *bus, const std::string &id) noexcept;
}

#endif // CZ_SVSECRETS_H
