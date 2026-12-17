#include <CZ/Services/Private/SVMailConnection.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <curl/curl.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <poll.h>

using namespace CZ;

static constexpr int AnswerTimeoutMs { 60000 };

bool SVMailServer::local() const noexcept
{
    // The IP addresses 127.x.x.x, not a name that starts like one ("127.example.com")
    return host == "localhost" || host == "::1" ||
        (host.starts_with("127.") && host.find_first_not_of("0123456789.") == std::string::npos);
}

std::string SVMailServer::address() const noexcept
{
    return (host.find(':') == std::string::npos ? host : "[" + host + "]") + ":" + std::to_string(port);
}

/// The last thing the server said (why it refused signing in: curl doesn't tell). Never what's sent: it has the password.
static int Debug(CURL *, curl_infotype type, char *data, size_t size, void *userdata) noexcept
{
    if (type != CURLINFO_HEADER_IN || size == 0)
        return 0;

    auto &answer { *static_cast<std::string*>(userdata) };
    std::string line { SVDAVHelpers::Trim({ data, size }) };

    // SMTP: the refusal (4xx, 5xx), not the goodbye after it
    if (line.empty() || (!answer.empty() && (answer[0] == '4' || answer[0] == '5') && line[0] == '2'))
        return 0;

    // IMAP: "A002 NO why"; POP: "-ERR why"
    for (const char *prefix : { " NO ", " BAD ", "-ERR " })
        if (const auto at { line.find(prefix) }; at != std::string::npos && at < 6)
        {
            line.erase(0, at + std::strlen(prefix));
            break;
        }

    answer = line.substr(0, 1000);

    return 0;
}

static int Progress(void *cancel, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept
{
    return cancel && static_cast<const std::atomic<bool>*>(cancel)->load() ? 1 : 0;
}

SVMailError SVMailConnection::ErrorOf(int code, const SVMailServer &server, const std::string &answer, const std::string &details) noexcept
{
    SVMailError e;
    e.kind = SVMailError::Kind::Network;
    e.answer = answer;

    switch (code)
    {
    case CURLE_ABORTED_BY_CALLBACK:
        e.kind = SVMailError::Kind::Cancelled;
        e.message = "Cancelled.";
        break;
    case CURLE_LOGIN_DENIED:
    case CURLE_AUTH_ERROR:
        e.kind = SVMailError::Kind::BadLogin;
        e.message = "The server “" + server.host + "” didn’t accept the user name or password.";
        break;
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
        e.kind = SVMailError::Kind::Security;
        e.message = "The identity of the server “" + server.host + "” can’t be verified: its certificate isn’t valid.";
        break;
    case CURLE_USE_SSL_FAILED:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CIPHER:
        e.kind = SVMailError::Kind::Security;
        e.message = "The connection to “" + server.host + "” can’t be encrypted.";
        break;
    case CURLE_COULDNT_RESOLVE_HOST:
        e.message = "The server “" + server.host + "” can’t be found.";
        break;
    case CURLE_COULDNT_CONNECT:
        e.message = "Can’t connect to “" + server.host + "” (port " + std::to_string(server.port) + ").";
        break;
    case CURLE_OPERATION_TIMEDOUT:
        e.message = "The server “" + server.host + "” isn’t answering.";
        break;
    case CURLE_GOT_NOTHING:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
        e.message = "The connection to “" + server.host + "” was lost.";
        break;
    default:
        e.message = "The connection to “" + server.host + "” failed" + (details.empty() ? "." : ": " + details + ".");
        break;
    }

    return e;
}

bool SVMailConnection::fail(SVMailError::Kind kind, const std::string &message, const std::string &answer) noexcept
{
    error = { kind, message, answer };
    close();
    return false;
}

void SVMailConnection::close() noexcept
{
    if (m_curl)
        curl_easy_cleanup(static_cast<CURL*>(m_curl));

    m_curl = nullptr;
    m_in.clear();
    m_pos = 0;
}

void *SVMailConnection::prepare(const std::string &protocol, const SVMailServer &server, const std::optional<std::string> &password) noexcept
{
    static std::once_flag once;
    std::call_once(once, []{ curl_global_init(CURL_GLOBAL_DEFAULT); });

    close();
    error = {};
    m_answer.clear();

    // Never in plain text out of this computer
    if (server.security == SVMailServer::Security::None && !server.local())
        return fail(SVMailError::Kind::Security, "The connection to “" + server.host + "” isn’t encrypted."), nullptr;

    if (server.host.empty() || server.host.find_first_of("/@?#\\ \t\r\n") != std::string::npos)
        return fail(SVMailError::Kind::Network, "“" + server.host + "” isn’t the name of a server."), nullptr;

    CURL *curl { curl_easy_init() };

    if (!curl)
        return fail(SVMailError::Kind::Network, "The connection failed."), nullptr;

    m_curl = curl;

    // SMTP: the name to say hello with, not this computer's
    const std::string url { protocol + (server.security == SVMailServer::Security::TLS ? "s" : "") + "://" + server.address() +
                            (protocol == "smtp" ? "/%5B127.0.0.1%5D" : "/") };
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, long(connectTimeout));
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_USE_SSL, long(server.security == SVMailServer::Security::None ? CURLUSESSL_NONE : CURLUSESSL_ALL));
    curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, &Debug);
    curl_easy_setopt(curl, CURLOPT_DEBUGDATA, &m_answer);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &Progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel);

    if (server.local())
    {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    if (password && !server.username.empty())
    {
        curl_easy_setopt(curl, CURLOPT_USERNAME, server.username.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, password->c_str());
    }

    return curl;
}

bool SVMailConnection::open(const std::string &protocol, const SVMailServer &server, const std::optional<std::string> &password) noexcept
{
    CURL *curl { static_cast<CURL*>(prepare(protocol, server, password)) };

    if (!curl)
        return false;

    char details[CURL_ERROR_SIZE] {};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, details);
    const CURLcode code { curl_easy_perform(curl) };
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);

    if (code != CURLE_OK)
    {
        error = ErrorOf(code, server, code == CURLE_LOGIN_DENIED ? m_answer : "", details);
        close();
        return false;
    }

    return true;
}

/// Waits for the socket of @p curl: > 0 ready, 0 timeout, -1 error.
static int Poll(CURL *curl, short events, int ms) noexcept
{
    curl_socket_t socket { CURL_SOCKET_BAD };

    if (curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &socket) != CURLE_OK || socket == CURL_SOCKET_BAD)
        return -1;

    pollfd fd { socket, events, 0 };
    const int n { poll(&fd, 1, ms) };
    return n < 0 && errno == EINTR ? 0 : n;
}

bool SVMailConnection::send(std::string_view data) noexcept
{
    int waited { 0 };

    while (m_curl && !data.empty())
    {
        size_t sent { 0 };
        const CURLcode code { curl_easy_send(static_cast<CURL*>(m_curl), data.data(), data.size(), &sent) };

        if (code == CURLE_OK && sent > 0)
        {
            data.remove_prefix(sent);
            waited = 0;
            continue;
        }

        if (cancelled())
            return fail(SVMailError::Kind::Cancelled, "Cancelled.");

        if ((code != CURLE_AGAIN && code != CURLE_OK) || waited >= AnswerTimeoutMs)
            return fail(SVMailError::Kind::Network, "The connection to the server was lost.");

        const int n { Poll(static_cast<CURL*>(m_curl), POLLOUT, 250) };

        if (n < 0)
            return fail(SVMailError::Kind::Network, "The connection to the server was lost.");

        if (n == 0)
            waited += 250;
    }

    return m_curl;
}

int SVMailConnection::fill() noexcept
{
    if (!m_curl)
        return -1;

    if (m_pos > 1 << 20 || m_pos == m_in.size())
    {
        m_in.erase(0, m_pos);
        m_pos = 0;
    }

    char buffer[16384];
    size_t size { 0 };
    const CURLcode code { curl_easy_recv(static_cast<CURL*>(m_curl), buffer, sizeof(buffer), &size) };

    if (code == CURLE_AGAIN)
        return 0;

    // 0 bytes: closed by the server
    if (code != CURLE_OK || size == 0)
    {
        fail(SVMailError::Kind::Network, "The connection to the server was lost.");
        return -1;
    }

    m_in.append(buffer, size);
    return 1;
}

bool SVMailConnection::readLine(std::string &line) noexcept
{
    size_t from { 0 };

    for (int waited = 0; m_curl; )
    {
        if (const auto end { m_in.find('\n', m_pos + from) }; end != std::string::npos)
        {
            line.assign(m_in, m_pos, end - m_pos);
            m_pos = end + 1;

            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            return true;
        }

        from = m_in.size() - m_pos;
        const int n { fill() };

        if (n < 0)
            return false;

        if (n > 0)
        {
            waited = 0;
            continue;
        }

        if (cancelled())
            return fail(SVMailError::Kind::Cancelled, "Cancelled.");

        const int ready { Poll(static_cast<CURL*>(m_curl), POLLIN, 250) };

        if (ready < 0 || (ready == 0 && (waited += 250) >= AnswerTimeoutMs))
            return fail(SVMailError::Kind::Network, "The server stopped answering.");
    }

    return false;
}

bool SVMailConnection::read(std::string &out, size_t size) noexcept
{
    for (int waited = 0; m_curl; )
    {
        const size_t n { std::min(size, m_in.size() - m_pos) };
        out.append(m_in, m_pos, n);
        m_pos += n;
        size -= n;

        if (size == 0)
            return true;

        const int filled { fill() };

        if (filled < 0)
            return false;

        if (filled > 0)
        {
            waited = 0;
            continue;
        }

        if (cancelled())
            return fail(SVMailError::Kind::Cancelled, "Cancelled.");

        const int ready { Poll(static_cast<CURL*>(m_curl), POLLIN, 250) };

        if (ready < 0 || (ready == 0 && (waited += 250) >= AnswerTimeoutMs))
            return fail(SVMailError::Kind::Network, "The server stopped answering.");
    }

    return false;
}

SVMailConnection::Wait SVMailConnection::wait(int ms, int wakeFd) noexcept
{
    if (!m_curl)
        return Wait::Failed;

    if (m_pos < m_in.size())
        return Wait::Data;

    // What TLS has read already doesn't show up in the socket
    if (const int n { fill() }; n != 0)
        return n > 0 ? Wait::Data : Wait::Failed;

    curl_socket_t socket { CURL_SOCKET_BAD };
    curl_easy_getinfo(static_cast<CURL*>(m_curl), CURLINFO_ACTIVESOCKET, &socket);

    if (socket == CURL_SOCKET_BAD)
        return Wait::Failed;

    pollfd fds[2] { { socket, POLLIN, 0 }, { wakeFd, POLLIN, 0 } };
    const int n { poll(fds, wakeFd < 0 ? 1 : 2, ms) };

    if (n > 0 && (fds[1].revents & POLLIN))
        return Wait::Woken;

    return n > 0 ? Wait::Data : Wait::Timeout;
}
