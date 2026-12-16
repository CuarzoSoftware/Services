#ifndef CZ_SVMAILCONNECTION_H
#define CZ_SVMAILCONNECTION_H

/// @cond INTERNAL

#include <CZ/Services/SVMail.h>
#include <optional>
#include <string>
#include <string_view>

/**
 * A connection to a mail server: libcurl makes it (proxies, TLS, STARTTLS, signing in), then
 * commands are sent and their answers read by the clients of each protocol.
 */
class CZ::SVMailConnection
{
public:
    SVMailConnection() noexcept = default;
    ~SVMailConnection() noexcept { close(); }
    SVMailConnection(const SVMailConnection &) = delete;
    SVMailConnection &operator=(const SVMailConnection &) = delete;

    /// @p protocol: "imap", "pop3" or "smtp". Without a @p password it doesn't sign in.
    bool open(const std::string &protocol, const SVMailServer &server, const std::optional<std::string> &password) noexcept;
    void close() noexcept;

    /// The curl handle open() would connect with, not connected (nullptr if it can't be).
    void *prepare(const std::string &protocol, const SVMailServer &server, const std::optional<std::string> &password) noexcept;

    /// The last thing the server said while connecting (or sending, with the handle of prepare()).
    const std::string &answer() const noexcept { return m_answer; }

    int connectTimeout { 25 }; ///< Seconds
    bool isOpen() const noexcept { return m_curl; }

    bool send(std::string_view data) noexcept;

    /// The next line (without its end).
    bool readLine(std::string &line) noexcept;

    /// The next @p size bytes, added to @p out.
    bool read(std::string &out, size_t size) noexcept;

    enum class Wait { Data, Timeout, Woken, Failed };

    /// Waits for something to read, for @p ms, or until @p wakeFd (-1: none) can be read.
    Wait wait(int ms, int wakeFd) noexcept;

    /// Fails with @p kind (nothing else can be done with it).
    bool fail(SVMailError::Kind kind, const std::string &message, const std::string &answer = {}) noexcept;

    SVMailError error;
    const std::atomic<bool> *cancel {};

    /// What to tell for the curl error @p code.
    static SVMailError ErrorOf(int code, const SVMailServer &server, const std::string &answer, const std::string &details) noexcept;

private:
    bool cancelled() const noexcept { return cancel && cancel->load(); }
    int fill() noexcept; // What's there to read: 1 some, 0 nothing yet, -1 failed

    void *m_curl {};
    std::string m_in;
    size_t m_pos { 0 };
    std::string m_answer;
};

/// @endcond

#endif // CZ_SVMAILCONNECTION_H
