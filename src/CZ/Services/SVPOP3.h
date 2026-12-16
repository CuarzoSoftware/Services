#ifndef CZ_SVPOP3_H
#define CZ_SVPOP3_H

#include <CZ/Services/SVMail.h>
#include <memory>
#include <string>
#include <vector>

/**
 * @brief A POP3 client (RFC 1939): downloads the messages of an account.
 *
 * Every function blocks (network requests): call them off the UI thread, and an instance only
 * from one. They return false if they fail: see error().
 *
 * The messages erased are so once disconnect() is called (not if the connection is lost before).
 */
class CZ::SVPOP3
{
public:
    struct Message
    {
        int number { 0 };       ///< In this connection: what the functions take
        std::string uid;        ///< Always the same
        CZ::UInt32 size { 0 };
    };

    SVPOP3() noexcept;
    ~SVPOP3() noexcept;

    /// Anything fails as cancelled while @p flag is true.
    void setCancelFlag(const std::atomic<bool> *flag) noexcept;

    bool connect(const SVMailServer &server, const std::string &password) noexcept;
    bool disconnect() noexcept;
    const SVMailError &error() const noexcept { return m_error; }

    bool list(std::vector<Message> &messages) noexcept;

    /// The whole message, as it was sent.
    bool fetch(int number, std::string &source) noexcept;
    bool erase(int number) noexcept;

private:
    bool command(const std::string &text, std::string *lines = nullptr) noexcept;

    std::unique_ptr<SVMailConnection> m_connection;
    SVMailError m_error;
};

#endif // CZ_SVPOP3_H
