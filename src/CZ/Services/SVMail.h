#ifndef CZ_SVMAIL_H
#define CZ_SVMAIL_H

#include <CZ/Services/Services.h>
#include <atomic>
#include <string>

/// A mail server of an account.
struct CZ::SVMailServer
{
    /// How the connection is encrypted.
    enum class Security
    {
        TLS,        ///< From the start
        STARTTLS,   ///< It starts in plain text, and turns encrypted before signing in (or fails)
        None        ///< Not at all: only servers in this same computer (see local())
    };

    std::string host;
    CZ::UInt16 port { 0 };
    Security security { Security::TLS };
    std::string username;       ///< Empty: no signing in (only servers for sending)

    /// It's in this computer (e.g. a bridge): its certificate isn't checked, it's likely its own.
    bool local() const noexcept;

    /// "mail.example.com:993".
    std::string address() const noexcept;

    bool operator==(const SVMailServer &) const noexcept = default;
};

/// The servers of a mail account. The same password is used for both.
struct CZ::SVMailSettings
{
    /// How mail is received.
    enum class Protocol
    {
        IMAP,       ///< The mailboxes are in the server, the same ones in every device
        POP         ///< Messages are downloaded to this computer
    };

    Protocol protocol { Protocol::IMAP };
    SVMailServer incoming;      ///< IMAP or POP
    SVMailServer outgoing;      ///< SMTP

    bool operator==(const SVMailSettings &) const noexcept = default;
};

/// Why something couldn't be done with a mail server.
struct CZ::SVMailError
{
    enum class Kind
    {
        None,
        Network,    ///< No connection, or it was lost: it may work later
        Security,   ///< The connection can't be encrypted, or its certificate isn't valid
        BadLogin,   ///< The user name or password were refused
        Refused,    ///< The server said no
        Cancelled
    };

    Kind kind { Kind::None };
    std::string message;        ///< For the user
    std::string answer;         ///< What the server said, if it did

    explicit operator bool() const noexcept { return kind != Kind::None; }
};

/// What SVMail::Discover() found.
struct CZ::SVMailDiscovery
{
    SVMailSettings settings;
    SVMailError error;          ///< None: it signed in to both servers
    bool outgoingFailed { false }; ///< The error is of the outgoing server (the incoming one works)

    bool ok() const noexcept { return !error; }
};

/**
 * @brief Finds and checks the servers of mail accounts.
 *
 * Every function blocks (network requests): call them off the UI thread. To use the servers
 * see SVIMAP, SVPOP3 and SVSMTP.
 */
class CZ::SVMail
{
public:
    /// What's known of an account before signing in.
    struct Request
    {
        std::string email;
        std::string password;
        SVMailSettings::Protocol protocol { SVMailSettings::Protocol::IMAP };

        // Empty: found from the email address
        std::string username;       ///< The same for both servers
        std::string incoming;       ///< "host" or "host:port"
        std::string outgoing;
    };

    /**
     * @brief Finds the servers of an account, and signs in to them.
     *
     * The ones that aren't given are looked for, in order, in: the providers known by their
     * domain (Gmail, iCloud...), the domain's SRV records (RFC 6186), what the domain publishes
     * for mail apps (autoconfig), Mozilla's database of providers (asked only about the domain),
     * the provider its MX records tell, and the usual names ("imap.example.com"...).
     *
     * The password is only sent encrypted, and to the servers found.
     */
    static SVMailDiscovery Discover(const Request &request, const std::atomic<bool> *cancel = nullptr) noexcept;

    /// Signs in to both servers of @p settings (and nothing else).
    static SVMailDiscovery Check(const SVMailSettings &settings, const std::string &password,
                                 const std::atomic<bool> *cancel = nullptr) noexcept;
};

#endif // CZ_SVMAIL_H
