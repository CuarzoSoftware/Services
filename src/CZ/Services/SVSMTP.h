#ifndef CZ_SVSMTP_H
#define CZ_SVSMTP_H

#include <CZ/Services/SVMail.h>
#include <string>
#include <vector>

/// @brief Sends messages (SMTP).
class CZ::SVSMTP
{
public:
    /**
     * @brief Sends @p source (a whole message, its lines ended with CRLF) through @p server.
     *
     * It blocks: call it off the UI thread. It fails if the server refuses any recipient, then
     * nobody gets it.
     *
     * @param from The sender's address ("ana@example.com").
     * @param to Every recipient's address, the hidden ones (Bcc) too: they're not told in the
     *           message, take that field out of it before.
     */
    static SVMailError Send(const SVMailServer &server, const std::string &password, const std::string &from,
                            const std::vector<std::string> &to, const std::string &source,
                            const std::atomic<bool> *cancel = nullptr) noexcept;

    /// Connects and signs in, nothing else.
    static SVMailError Check(const SVMailServer &server, const std::string &password,
                             const std::atomic<bool> *cancel = nullptr) noexcept;
};

#endif // CZ_SVSMTP_H
