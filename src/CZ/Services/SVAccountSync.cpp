#include <CZ/Services/SVAccountSync.h>
#include <format>

using namespace CZ;

static constexpr UInt32 PeriodMs { 5 * 60 * 1000 };
static constexpr UInt32 RetryMs { 60 * 1000 }; // With changes to send

bool SVAccountSync::Result::fail(const SVDAV::Response &response, const std::string &where) noexcept
{
    unauthorized = response.status == 401;
    return fail(response.reason(), where);
}

bool SVAccountSync::Result::fail(const std::string &reason, const std::string &where) noexcept
{
    error = where.empty() ? reason : where + ": " + reason;
    return false;
}

SVAccountSync::SVAccountSync(Client client) noexcept :
    m_client(std::move(client)), m_worker(std::make_unique<CZBusWorker>(CZBusWorker::User))
{
    for (const SVAccount &account : m_accounts->accounts())
        m_client.idle(account.id);

    m_timer.setCallback([this](CZTimer*){ sync(false); });

    m_accounts->onChanged.subscribe(this, [this]{
        m_passwords.clear();
        sync(true);
    });

    sync(true);
}

SVAccountSync::~SVAccountSync() noexcept
{
    m_quit = true; // Requests stop
    m_worker.reset();
}

bool SVAccountSync::used(const SVAccount &account) const noexcept
{
    return m_accounts->access(m_client.appId) == SVAccounts::Access::Allowed && account.type == SVAccount::Type::CalDAV && account.uses(m_client.service);
}

void SVAccountSync::filesChanged(bool requested) noexcept
{
    if (requested)
        return sync(true);

    for (const SVAccount &account : m_accounts->accounts())
        if (!m_busy.contains(account.id) && m_client.pending(account.id))
            return sync(false);
}

void SVAccountSync::sync(bool now) noexcept
{
    m_timer.start(PeriodMs);

    if (now)
        m_stopped.clear();

    // Accounts removed, or that the app can't use any more
    for (const std::string &id : m_client.stored())
        if (const SVAccount *account { m_accounts->find(id) }; (!account || !used(*account)) && !m_busy.contains(id))
        {
            m_client.log(CZInfo, std::format("{} of the account {} removed", m_client.content, id));
            m_client.remove(id);
        }

    // A copy: an answer given right away may change them
    for (const SVAccount &account : std::vector<SVAccount>(m_accounts->accounts()))
    {
        if (!used(account) || m_stopped.contains(account.id))
            continue;

        if (const auto it { m_busy.find(account.id) }; it != m_busy.end())
        {
            it->second = true;
            continue;
        }

        m_busy[account.id] = false;

        if (const auto it { m_passwords.find(account.id) }; it != m_passwords.end())
        {
            syncAccount(account, it->second);
            continue;
        }

        std::weak_ptr<int> alive { m_alive };
        m_accounts->password(account.id, m_client.appId, [this, alive, id { account.id }](std::optional<std::string> password){
            if (alive.expired())
                return;

            const SVAccount *account { m_accounts->find(id) };

            if (!password || !account)
            {
                m_busy.erase(id);
                m_stopped[id] = true; // Not again until something changes: the keyring may ask each time
                m_client.log(CZWarning, std::format("The password of the account {} couldn't be read", id));
                return;
            }

            m_passwords[id] = *password;
            syncAccount(*account, *password);
        });
    }
}

void SVAccountSync::syncAccount(const SVAccount &account, const std::string &password) noexcept
{
    m_worker->run([this, account, password](sd_bus*) -> std::function<void()> {
        auto result { std::make_shared<Result>() };
        m_client.sync(account, password, m_quit, *result);
        return [this, id { account.id }, result]{ done(id, *result); };
    });
}

void SVAccountSync::done(const std::string &id, const Result &result) noexcept
{
    const bool again { m_busy[id] };
    m_busy.erase(id);

    for (const std::string &line : result.log)
        m_client.log(CZInfo, line);

    if (result.unauthorized)
    {
        m_client.log(CZWarning, std::format("The server rejected the password of the account {}", id));
        m_passwords.erase(id);
        m_stopped[id] = true;
        return;
    }

    if (!result.ok)
        m_client.log(CZWarning, std::format("The account {} couldn't be synced: {}", id, result.error));

    // Removed or turned off meanwhile
    const SVAccount *account { m_accounts->find(id) };

    if (!account || !used(*account) || (again && result.ok))
        sync(false);
    else if (m_client.pending(id))
        result.ok ? sync(false) : m_timer.start(RetryMs); // Changed while it was syncing, or not sent
}
