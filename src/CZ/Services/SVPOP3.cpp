#include <CZ/Services/SVPOP3.h>
#include <CZ/Services/Private/SVMailConnection.h>
#include <cstdio>
#include <map>
#include <sstream>

using namespace CZ;

SVPOP3::SVPOP3() noexcept : m_connection(std::make_unique<SVMailConnection>()) {}
SVPOP3::~SVPOP3() noexcept { m_connection->close(); }

void SVPOP3::setCancelFlag(const std::atomic<bool> *flag) noexcept { m_connection->cancel = flag; }

bool SVPOP3::connect(const SVMailServer &server, const std::string &password) noexcept
{
    const bool ok { m_connection->open("pop3", server, password) };
    m_error = m_connection->error;
    return ok;
}

bool SVPOP3::disconnect() noexcept
{
    const bool ok { m_connection->isOpen() && command("QUIT") };
    m_connection->close();
    return ok;
}

bool SVPOP3::command(const std::string &text, std::string *lines) noexcept
{
    m_error = {};
    std::string line;

    if (!m_connection->isOpen())
    {
        m_error = { SVMailError::Kind::Network, "There’s no connection to the server.", {} };
        return false;
    }

    if (!m_connection->send(text + "\r\n") || !m_connection->readLine(line))
    {
        m_error = m_connection->error;
        return false;
    }

    if (!line.starts_with("+OK"))
    {
        const std::string why { line.substr(std::min(line.size(), line.find(' ') + 1)) };
        m_error = { SVMailError::Kind::Refused, "The server answered: " + why, why };
        return false;
    }

    if (!lines)
        return true;

    lines->clear();

    while (m_connection->readLine(line))
    {
        if (line == ".")
            return true;

        // Lines starting with a dot come with another one
        lines->append(line, line.starts_with("..") ? 1 : 0);
        *lines += "\r\n";
    }

    m_error = m_connection->error;
    return false;
}

bool SVPOP3::list(std::vector<Message> &messages) noexcept
{
    messages.clear();
    std::string uids, sizes;

    if (!command("UIDL", &uids) || !command("LIST", &sizes))
        return false;

    std::map<int, UInt32> sizeOf;
    std::istringstream sizeLines { sizes }, uidLines { uids };

    for (std::string line; std::getline(sizeLines, line); )
        if (unsigned n, size; std::sscanf(line.c_str(), "%u %u", &n, &size) == 2)
            sizeOf[int(n)] = size;

    for (std::string line; std::getline(uidLines, line); )
    {
        char uid[80];
        int n;

        if (std::sscanf(line.c_str(), "%d %79s", &n, uid) == 2)
            messages.push_back({ n, uid, sizeOf[n] });
    }

    return true;
}

bool SVPOP3::fetch(int number, std::string &source) noexcept
{
    return command("RETR " + std::to_string(number), &source);
}

bool SVPOP3::erase(int number) noexcept
{
    return command("DELE " + std::to_string(number));
}
