#ifndef CZ_SVCARDDAV_H
#define CZ_SVCARDDAV_H

#include <CZ/Services/SVDAV.h>
#include <string>
#include <vector>

/// An address book of a CardDAV account (a collection of its address book home).
struct CZ::SVCardDAVAddressBook
{
    std::string url;            ///< Absolute
    std::string name;           ///< Its display name (the last part of its URL if it has none)
    std::string ctag;           ///< Changes whenever a card of it changes (its sync-token if it has no ctag, empty if neither is supported)
    bool readOnly { false };    ///< The account can't change it
};

/**
 * @brief A CardDAV (RFC 6352) client: the contacts of an account (vCards).
 *
 * Contacts are in the same accounts as calendars (see SVAccounts), usually in the same server but
 * not always (e.g. iCloud's are in another host): findHome() tells where.
 *
 * Every function blocks (network requests): call them off the UI thread (see SVDAV).
 */
class CZ::SVCardDAV : public CZ::SVDAV
{
public:
    using SVDAV::SVDAV;

    /**
     * @brief Finds where the account's address books are.
     *
     * @param server The account's server (SVAccount::server).
     * @param principal The user's principal there (SVAccount::principal, may be empty).
     * @param[out] failed Why it couldn't be known (e.g. the server couldn't be reached). Empty if
     *        it was: with an empty result, the account has no contacts.
     */
    std::string findHome(const std::string &server, const std::string &principal, Response &failed) noexcept;

    /// The address books in @p home. @p failed: the answer, if it wasn't what was expected.
    std::vector<SVCardDAVAddressBook> addressBooks(const std::string &home, Response &failed) noexcept;

    /// The cards of the address book @p url: their hrefs and ETags only.
    std::vector<SVDAVResource> cardTags(const std::string &url, Response &failed) noexcept;

    /**
     * @brief The cards @p hrefs of the address book @p url with their vCard text
     *        (addressbook-multiget, asked for in batches). Ones that are gone aren't returned.
     */
    std::vector<SVDAVResource> fetchCards(const std::string &url, const std::vector<std::string> &hrefs, Response &failed) noexcept;

    /**
     * @brief Creates or replaces the card @p href with the vCard text @p vcard.
     *
     * @param etag The ETag it's known to have (it's replaced only if it still has it, else the
     *        server answers 412), empty: creates it (only if it doesn't exist).
     */
    Response putCard(const std::string &href, const std::string &vcard, const std::string &etag) noexcept;

    /// Deletes the card @p href (only if it still has @p etag, if not empty).
    Response deleteCard(const std::string &href, const std::string &etag) noexcept;

    /**
     * @brief Reads the photo at @p url (cards may have its address instead of it, like iCloud's).
     *
     * Only from the account's own servers (the one of @p home): anyone can write an address in a
     * shared card, and the account's password must not be sent there. Else it isn't asked for (a
     * 0 status).
     */
    Response photo(const std::string &url, const std::string &home) noexcept;
};

#endif // CZ_SVCARDDAV_H
