#include <CZ/Services/SVAccounts.h>
#include <CZ/Services/SVCardDAV.h>
#include <CZ/Services/SVLog.h>
#include <CZ/Services/Private/SVSecrets.h>
#include <CZ/Services/Private/SVWorker.h>
#include <CZ/Core/CZBusWorker.h>
#include <CZ/Core/CZEventSource.h>
#include <CZ/Core/CZTimer.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cstring>
#include <spawn.h>
#include <sys/inotify.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

using namespace CZ;

/* ----------------------------------------- Helpers ------------------------------------------ */

static std::string Trim(const std::string &s) noexcept
{
    const auto b { s.find_first_not_of(" \t\r\n") };

    if (b == std::string::npos)
        return {};

    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

/// One line, no leading/trailing spaces (values are stored one per line).
static std::string Clean(const std::string &s) noexcept
{
    std::string out { s };
    std::replace_if(out.begin(), out.end(), [](char c){ return c == '\n' || c == '\r'; }, ' ');
    return Trim(out);
}

static std::filesystem::path ConfigDir() noexcept
{
    if (const char *config { getenv("XDG_CONFIG_HOME") }; config && config[0] == '/')
        return std::filesystem::path(config) / "cz-accounts";

    if (const char *home { getenv("HOME") })
        return std::filesystem::path(home) / ".config" / "cz-accounts";

    return {};
}

static std::string ReadFile(const std::filesystem::path &path) noexcept
{
    std::ifstream file { path };
    std::stringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

/// Written aside and renamed: readers never see half of it.
static void WriteFile(const std::filesystem::path &path, const std::string &text) noexcept
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp { std::filesystem::path(path).concat(".tmp") };

    {
        std::ofstream file { tmp, std::ios::trunc };

        if (!file)
        {
            SVLog(CZError, CZLN, "Can't write {}", tmp.string());
            return;
        }

        file << text;
    }

    std::filesystem::rename(tmp, path, ec);
}

static std::string NewId() noexcept
{
    unsigned char bytes[8] {};

    if (getrandom(bytes, sizeof(bytes), 0) != sizeof(bytes))
    {
        const UInt64 t { UInt64(std::chrono::steady_clock::now().time_since_epoch().count()) ^ UInt64(getpid()) };
        std::memcpy(bytes, &t, sizeof(bytes));
    }

    static constexpr char digits[] { "0123456789abcdef" };
    std::string id;

    for (unsigned char b : bytes)
    {
        id += digits[b >> 4];
        id += digits[b & 15];
    }

    return id;
}

static constexpr std::pair<SVAccount::Service, const char*> ServiceNames[] {
    { SVAccount::Calendars, "calendars" },
    { SVAccount::Reminders, "reminders" },
    { SVAccount::Contacts,  "contacts" },
    { SVAccount::Mail,      "mail" },
    { SVAccount::Notes,     "notes" },
};

/// "tls mail.example.com:993 user name"
static std::string MailServerText(const SVMailServer &s) noexcept
{
    const char *security { s.security == SVMailServer::Security::TLS ? "tls" : s.security == SVMailServer::Security::STARTTLS ? "starttls" : "none" };
    return std::string(security) + " " + s.address() + (s.username.empty() ? "" : " " + s.username);
}

static SVMailServer ParseMailServer(const std::string &text) noexcept
{
    SVMailServer s;
    std::istringstream in { text };
    std::string security, address;
    in >> security >> address;
    std::getline(in, s.username);
    s.username = Trim(s.username);
    s.security = security == "none" ? SVMailServer::Security::None : security == "starttls" ? SVMailServer::Security::STARTTLS : SVMailServer::Security::TLS;

    if (const auto colon { address.rfind(':') }; colon != std::string::npos)
    {
        s.port = UInt16(std::atoi(address.c_str() + colon + 1));
        s.host = address.substr(0, colon);

        if (s.host.starts_with('[') && s.host.ends_with(']'))
            s.host = s.host.substr(1, s.host.size() - 2);
    }

    return s;
}

std::string SVAccount::typeName() const noexcept
{
    switch (type)
    {
    case Type::CalDAV: return "CalDAV";
    case Type::Mail:   return mail.protocol == SVMailSettings::Protocol::POP ? "POP" : "IMAP";
    }

    return {};
}

/* ----------------------------------------- Private ------------------------------------------ */

struct SVAccounts::Private
{
    Private(SVAccounts &self) noexcept : self(self) {}

    SVAccounts &self;
    CZBusWorker secrets { CZBusWorker::User, 30000 }; // The keyring (its prompts may take a while)
    SVWorker network;                                 // CalDAV and mail requests
    std::shared_ptr<CZEventSource> watch;             // inotify: the config dir
    std::string accountsText, accessText;             // As last read or written

    // A dialog asking the user (System Settings' process)
    struct Request
    {
        std::string appId;
        pid_t pid { -1 };
        std::shared_ptr<CZEventSource> exited;
        std::unique_ptr<CZTimer> poll; // Without pidfd
        bool exitedSeen { false };
        std::vector<std::function<void(bool)>> waiting;
    };
    std::vector<std::unique_ptr<Request>> requests;

    void watchConfig() noexcept;
    void reload(bool emit) noexcept;
    void parseAccounts(const std::string &text) noexcept;
    void parseAccess(const std::string &text) noexcept;
    void saveAccounts() noexcept;
    void saveAccess() noexcept;
    void requestDone(Request *request) noexcept;
};

void SVAccounts::Private::watchConfig() noexcept
{
    const auto dir { ConfigDir() };

    if (dir.empty())
        return;

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const int fd { inotify_init1(IN_NONBLOCK | IN_CLOEXEC) };

    if (fd < 0)
        return;

    if (inotify_add_watch(fd, dir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_CREATE) < 0)
    {
        close(fd);
        return;
    }

    watch = CZEventSource::Make(fd, EPOLLIN, CZOwn::Own, [this](int fd, UInt32, CZEventSource*) {
        alignas(inotify_event) char buf[4096];

        while (read(fd, buf, sizeof(buf)) > 0) {}

        reload(true);
    });
}

void SVAccounts::Private::reload(bool emit) noexcept
{
    const auto dir { ConfigDir() };
    std::string accounts { ReadFile(dir / "accounts.conf") }, access { ReadFile(dir / "access.conf") };

    // Unchanged (e.g. what this process just wrote)
    if (accounts == accountsText && access == accessText)
        return;

    accountsText = std::move(accounts);
    accessText = std::move(access);
    parseAccounts(accountsText);
    parseAccess(accessText);

    if (emit)
        self.onChanged.notify();
}

void SVAccounts::Private::parseAccounts(const std::string &text) noexcept
{
    self.m_accounts.clear();
    std::istringstream in { text };
    std::string line;
    SVAccount *account {};
    std::vector<std::string> unknown; // Of types made by later versions

    while (std::getline(in, line))
    {
        line = Trim(line);

        if (line.empty() || line[0] == '#')
            continue;

        if (line[0] == '[')
        {
            account = nullptr;

            // [Account <id>]
            if (line.size() > 10 && line.compare(0, 9, "[Account ") == 0 && line.back() == ']')
            {
                account = &self.m_accounts.emplace_back();
                account->id = Trim(line.substr(9, line.size() - 10));
                account->services = 0;
            }

            continue;
        }

        const auto eq { line.find('=') };

        if (!account || eq == std::string::npos)
            continue;

        const std::string key { Trim(line.substr(0, eq)) }, value { Trim(line.substr(eq + 1)) };

        if (key == "Type")
        {
            if (value == "caldav")
                account->type = SVAccount::Type::CalDAV;
            else if (value == "mail")
                account->type = SVAccount::Type::Mail;
            else
                unknown.push_back(account->id);
        }
        else if (key == "Description")
            account->description = value;
        else if (key == "Server")
            account->server = value;
        else if (key == "User")
            account->username = value;
        else if (key == "Principal")
            account->principal = value;
        else if (key == "CalendarHome")
            account->calendarHome = value;
        else if (key == "AddressBookHome")
            account->addressBookHome = value;
        else if (key == "Email")
            account->email = value;
        else if (key == "FullName")
            account->fullName = value;
        else if (key == "Protocol")
            account->mail.protocol = value == "pop" ? SVMailSettings::Protocol::POP : SVMailSettings::Protocol::IMAP;
        else if (key == "Incoming")
            account->mail.incoming = ParseMailServer(value);
        else if (key == "Outgoing")
            account->mail.outgoing = ParseMailServer(value);
        else if (key == "Secret")
            account->secretInFile = value == "file";
        else if (key == "Services")
        {
            std::istringstream list { value };
            std::string name;

            while (std::getline(list, name, ','))
                for (const auto &[service, serviceName] : ServiceNames)
                    if (Trim(name) == serviceName)
                        account->services |= service;
        }
    }

    // Unknown types or without an id: ignored
    std::erase_if(self.m_accounts, [&unknown](const SVAccount &a){
        return a.id.empty() || a.server.empty() || std::find(unknown.begin(), unknown.end(), a.id) != unknown.end(); });
}

void SVAccounts::Private::parseAccess(const std::string &text) noexcept
{
    self.m_access.clear();
    std::istringstream in { text };
    std::string line;
    bool inAccess { false };

    while (std::getline(in, line))
    {
        line = Trim(line);

        if (line.empty() || line[0] == '#')
            continue;

        if (line[0] == '[')
        {
            inAccess = line == "[Access]";
            continue;
        }

        const auto eq { line.find('=') };

        if (!inAccess || eq == std::string::npos)
            continue;

        const std::string appId { Trim(line.substr(0, eq)) }, value { Trim(line.substr(eq + 1)) };

        if (appId.empty() || (value != "allow" && value != "deny"))
            continue;

        self.m_access.emplace_back(appId, value == "allow" ? Access::Allowed : Access::Denied);
    }
}

void SVAccounts::Private::saveAccounts() noexcept
{
    std::string text {
        "# Internet Accounts, written by System Settings (their passwords are in the keyring,\n"
        "# or in ~/.local/share/cz-accounts/secrets if there's no keyring service)\n" };

    for (const auto &a : self.m_accounts)
    {
        std::string services;

        for (const auto &[service, name] : ServiceNames)
            if (a.uses(service))
                services += (services.empty() ? "" : ",") + std::string(name);

        text += "\n[Account " + a.id + "]\n"
                "Type=" + (a.type == SVAccount::Type::Mail ? "mail" : "caldav") + "\n"
                "Description=" + Clean(a.description) + "\n"
                "Server=" + Clean(a.server) + "\n"
                "User=" + Clean(a.username) + "\n";

        if (a.type == SVAccount::Type::Mail)
            text += "Email=" + Clean(a.email) + "\n"
                    "FullName=" + Clean(a.fullName) + "\n"
                    "Protocol=" + (a.mail.protocol == SVMailSettings::Protocol::POP ? "pop" : "imap") + "\n"
                    "Incoming=" + Clean(MailServerText(a.mail.incoming)) + "\n"
                    "Outgoing=" + Clean(MailServerText(a.mail.outgoing)) + "\n";
        else
            text += "Principal=" + Clean(a.principal) + "\n"
                    "CalendarHome=" + Clean(a.calendarHome) + "\n"
                    "AddressBookHome=" + Clean(a.addressBookHome) + "\n";

        text += "Services=" + services + "\n"
                "Secret=" + (a.secretInFile ? "file" : "keyring") + "\n";
    }

    accountsText = text;
    WriteFile(ConfigDir() / "accounts.conf", text);
}

void SVAccounts::Private::saveAccess() noexcept
{
    std::string text {
        "# Apps allowed (or not) to use the Internet Accounts, by app id: allow or deny\n"
        "# (asked the first time an app wants them, changed in System Settings)\n"
        "[Access]\n" };

    for (const auto &[appId, access] : self.m_access)
        text += Clean(appId) + "=" + (access == Access::Allowed ? "allow" : "deny") + "\n";

    accessText = text;
    WriteFile(ConfigDir() / "access.conf", text);
}

void SVAccounts::Private::requestDone(Request *request) noexcept
{
    int status {};
    waitpid(request->pid, &status, 0);

    // The dialog wrote the answer
    reload(true);
    const bool allowed { self.access(request->appId) == Access::Allowed };

    std::unique_ptr<Request> owned;

    for (auto it = requests.begin(); it != requests.end(); it++)
        if (it->get() == request)
        {
            owned = std::move(*it);
            requests.erase(it);
            break;
        }

    if (!owned)
        return;

    for (auto &done : owned->waiting)
        if (done)
            done(allowed);
}

/* ------------------------------------------ Public ------------------------------------------ */

static std::weak_ptr<SVAccounts> s_instance;

std::shared_ptr<SVAccounts> SVAccounts::GetOrMake() noexcept
{
    auto instance { s_instance.lock() };

    if (!instance)
        s_instance = instance = std::shared_ptr<SVAccounts>(new SVAccounts());

    return instance;
}

std::shared_ptr<SVAccounts> SVAccounts::Get() noexcept
{
    return s_instance.lock();
}

SVAccounts::SVAccounts() noexcept : m_imp(std::make_unique<Private>(*this))
{
    m_imp->watchConfig();
    m_imp->reload(false);
}

SVAccounts::~SVAccounts() noexcept
{
    // Dialogs still open: left open (they write the answer anyway), not waited for
    for (auto &r : m_imp->requests)
        r->exited.reset();
}

const SVAccount *SVAccounts::find(const std::string &id) const noexcept
{
    for (const auto &a : m_accounts)
        if (a.id == id)
            return &a;

    return nullptr;
}

SVAccounts::Access SVAccounts::access(const std::string &appId) const noexcept
{
    if (appId == ManagerAppId)
        return Access::Allowed;

    for (const auto &[id, access] : m_access)
        if (id == appId)
            return access;

    return Access::Undecided;
}

void SVAccounts::setAccess(const std::string &appId, Access access) noexcept
{
    if (appId.empty() || appId == ManagerAppId)
        return;

    std::erase_if(m_access, [&appId](const auto &a){ return a.first == appId; });

    if (access != Access::Undecided)
        m_access.emplace_back(appId, access);

    m_imp->saveAccess();
    onChanged.notify();
}

void SVAccounts::requestAccess(const std::string &appId, std::function<void(bool)> done) noexcept
{
    if (const Access a { access(appId) }; a != Access::Undecided || appId.empty())
    {
        if (done)
            done(a == Access::Allowed);
        return;
    }

    // Already asking
    for (auto &r : m_imp->requests)
        if (r->appId == appId)
        {
            r->waiting.emplace_back(std::move(done));
            return;
        }

    // System Settings shows the dialog (CZ_ACCOUNTS_PROMPT: another executable, e.g. a build's)
    const char *prompt { getenv("CZ_ACCOUNTS_PROMPT") };

    if (!prompt || !prompt[0])
        prompt = "cz-settings";

    std::string arg0 { prompt }, arg1 { "--account-access" }, arg2 { appId };
    char *argv[] { arg0.data(), arg1.data(), arg2.data(), nullptr };
    pid_t pid {};

    if (posix_spawnp(&pid, prompt, nullptr, nullptr, argv, environ) != 0)
    {
        SVLog(CZError, CZLN, "Can't run {} to ask for access to the accounts", prompt);

        if (done)
            done(false);
        return;
    }

    auto &request { m_imp->requests.emplace_back(std::make_unique<Private::Request>()) };
    request->appId = appId;
    request->pid = pid;
    request->waiting.emplace_back(std::move(done));
    Private::Request *raw { request.get() };

    // Finished later (not from the event source's or timer's own callback)
    const auto finish = [raw]{
        CZTimer::OneShot(0, [raw](CZTimer*){
            auto self { s_instance.lock() };

            if (!self)
                return;

            for (auto &r : self->m_imp->requests)
                if (r.get() == raw)
                    return self->m_imp->requestDone(raw);
        });
    };

    if (const int pidfd { int(syscall(SYS_pidfd_open, pid, 0)) }; pidfd >= 0)
        request->exited = CZEventSource::Make(pidfd, EPOLLIN, CZOwn::Own, [raw, finish](int, UInt32, CZEventSource*) {
            if (raw->exitedSeen)
                return;

            raw->exitedSeen = true;
            finish();
        });

    // Without pidfd (old kernels): polled
    if (!request->exited)
    {
        request->poll = std::make_unique<CZTimer>([raw, finish](CZTimer *timer){
            if (raw->exitedSeen)
                return;

            // Still running (reaped by requestDone())
            siginfo_t info {};

            if (waitid(P_PID, id_t(raw->pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == 0)
                return timer->start(250);

            raw->exitedSeen = true;
            finish();
        });
        request->poll->start(250);
    }
}

void SVAccounts::password(const std::string &accountId, const std::string &appId,
                          std::function<void(std::optional<std::string>)> done) noexcept
{
    const SVAccount *account { find(accountId) };

    if (!account || access(appId) != Access::Allowed)
    {
        if (done)
            done(std::nullopt);
        return;
    }

    const SVSecrets::Store store { account->secretInFile ? SVSecrets::Store::File : SVSecrets::Store::Keyring };

    m_imp->secrets.run([accountId, store, done = std::move(done)](sd_bus *bus) -> std::function<void()> {
        auto secret { SVSecrets::Load(bus, accountId, store) };
        return [done, secret = std::move(secret)]{ if (done) done(secret); };
    });
}

void SVAccounts::discoverCalDAV(const std::string &address, const std::string &username, const std::string &password,
                                std::function<void(const SVCalDAVDiscovery&)> done) noexcept
{
    const std::atomic<bool> *cancel { &m_imp->network.cancelled() };

    m_imp->network.run([address, username, password, cancel, done = std::move(done)]() -> std::function<void()> {
        SVCalDAV client { username, password };
        client.setCancelFlag(cancel);
        SVCalDAVDiscovery discovery { client.discover(address) };

        if (discovery.ok())
        {
            SVCardDAV cards { username, password };
            SVDAV::Response failed;
            cards.setCancelFlag(cancel);
            discovery.addressBookHome = cards.findHome(discovery.server, discovery.principal, failed);
        }

        return [done, discovery = std::move(discovery)]{ if (done) done(discovery); };
    });
}

void SVAccounts::discoverMail(const SVMail::Request &request, std::function<void(const SVMailDiscovery&)> done) noexcept
{
    const std::atomic<bool> *cancel { &m_imp->network.cancelled() };

    m_imp->network.run([request, cancel, done = std::move(done)]() -> std::function<void()> {
        SVMailDiscovery discovery { SVMail::Discover(request, cancel) };
        return [done, discovery = std::move(discovery)]{ if (done) done(discovery); };
    });
}

void SVAccounts::checkMail(const SVMailSettings &settings, const std::string &password, std::function<void(const SVMailDiscovery&)> done) noexcept
{
    const std::atomic<bool> *cancel { &m_imp->network.cancelled() };

    m_imp->network.run([settings, password, cancel, done = std::move(done)]() -> std::function<void()> {
        SVMailDiscovery discovery { SVMail::Check(settings, password, cancel) };
        return [done, discovery = std::move(discovery)]{ if (done) done(discovery); };
    });
}

void SVAccounts::add(SVAccount account, const std::string &password, Done done) noexcept
{
    account.id = NewId();

    if (account.description.empty())
        account.description = account.server;

    const std::string label { "Internet Accounts: " + account.description + " (" + account.username + ")" };

    m_imp->secrets.run([this, account, label, password, done = std::move(done)](sd_bus *bus) mutable -> std::function<void()> {
        SVSecrets::Store where {};
        std::string error;
        const bool ok { SVSecrets::Save(bus, account.id, label, password, where, error) };

        return [this, account = std::move(account), where, ok, error, done = std::move(done)]() mutable {
            if (ok)
            {
                account.secretInFile = where == SVSecrets::Store::File;
                m_accounts.emplace_back(std::move(account));
                m_imp->saveAccounts();
                onChanged.notify();
            }

            if (done)
                done(ok, error);
        };
    });
}

void SVAccounts::update(const SVAccount &account) noexcept
{
    for (auto &a : m_accounts)
        if (a.id == account.id)
        {
            const bool secretInFile { a.secretInFile };
            a = account;
            a.secretInFile = secretInFile;
            m_imp->saveAccounts();
            onChanged.notify();
            return;
        }
}

void SVAccounts::remove(const std::string &id, Done done) noexcept
{
    const auto count { std::erase_if(m_accounts, [&id](const SVAccount &a){ return a.id == id; }) };

    if (count)
    {
        m_imp->saveAccounts();
        onChanged.notify();
    }

    m_imp->secrets.run([id, done = std::move(done)](sd_bus *bus) -> std::function<void()> {
        SVSecrets::Delete(bus, id);
        return [done]{ if (done) done(true, ""); };
    });
}
