#include <CZ/Services/Private/SVSecrets.h>
#include <CZ/Services/SVLog.h>
#include <systemd/sd-bus.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace CZ;
using namespace CZ::SVSecrets;

static constexpr const char *Dest        { "org.freedesktop.secrets" };
static constexpr const char *ServicePath { "/org/freedesktop/secrets" };
static constexpr const char *IService    { "org.freedesktop.Secret.Service" };
static constexpr const char *ICollection { "org.freedesktop.Secret.Collection" };
static constexpr const char *IItem       { "org.freedesktop.Secret.Item" };
static constexpr const char *IPrompt     { "org.freedesktop.Secret.Prompt" };
static constexpr const char *ISession    { "org.freedesktop.Secret.Session" };
static constexpr const char *Schema      { "org.cuarzo.Accounts" };

static constexpr std::chrono::seconds PromptTimeout { 120 };

/* ----------------------------------------- Keyring ------------------------------------------ */

namespace
{
    /// Why a keyring operation failed.
    enum class Failure { None, Unavailable, Dismissed, Other };

    struct BusError
    {
        sd_bus_error e = SD_BUS_ERROR_NULL;
        ~BusError() { sd_bus_error_free(&e); }
    };

    struct Message
    {
        sd_bus_message *m {};
        ~Message() { sd_bus_message_unref(m); }
    };

    /// A "plain" session (the secret travels unencrypted over the user's own bus), closed when destroyed.
    struct Session
    {
        sd_bus *bus {};
        std::string path;

        ~Session()
        {
            if (!path.empty())
                sd_bus_call_method(bus, Dest, path.c_str(), ISession, "Close", nullptr, nullptr, "");
        }
    };

    struct PromptState
    {
        bool done { false }, dismissed { true };
        std::string result; // The first object path of its result (o or ao)
    };
}

static int OnPromptCompleted(sd_bus_message *m, void *data, sd_bus_error *) noexcept
{
    auto *s { static_cast<PromptState*>(data) };
    int dismissed { 1 };
    sd_bus_message_read(m, "b", &dismissed);
    s->dismissed = dismissed;

    char type {};
    const char *contents {};

    if (sd_bus_message_peek_type(m, &type, &contents) > 0 && type == 'v' && contents &&
        sd_bus_message_enter_container(m, 'v', contents) >= 0)
    {
        const char *path {};

        if (std::strcmp(contents, "o") == 0 && sd_bus_message_read(m, "o", &path) > 0)
            s->result = path;
        else if (std::strcmp(contents, "ao") == 0 && sd_bus_message_enter_container(m, 'a', "o") >= 0 &&
                 sd_bus_message_read(m, "o", &path) > 0)
            s->result = path;
    }

    s->done = true;
    return 0;
}

/// Shows @p prompt (e.g. to unlock or create a keyring) and waits for the user. False if dismissed.
static bool RunPrompt(sd_bus *bus, const std::string &prompt, std::string *result = nullptr) noexcept
{
    if (prompt.empty() || prompt == "/")
        return true;

    PromptState state;
    sd_bus_slot *slot {};

    if (sd_bus_match_signal(bus, &slot, nullptr, prompt.c_str(), IPrompt, "Completed", OnPromptCompleted, &state) < 0)
        return false;

    BusError err;

    if (sd_bus_call_method(bus, Dest, prompt.c_str(), IPrompt, "Prompt", &err.e, nullptr, "s", "") < 0)
    {
        sd_bus_slot_unref(slot);
        return false;
    }

    // The user may take a while (typing the keyring's password)
    using Clock = std::chrono::steady_clock;
    const auto deadline { Clock::now() + PromptTimeout };

    while (!state.done)
    {
        const auto now { Clock::now() };

        if (now >= deadline)
            break;

        const int r { sd_bus_process(bus, nullptr) };

        if (r < 0)
            break;

        if (r == 0)
            sd_bus_wait(bus, UInt64(std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count()));
    }

    sd_bus_slot_unref(slot);

    if (result)
        *result = state.result;

    return state.done && !state.dismissed;
}

static Failure FailureOf(const sd_bus_error &e) noexcept
{
    if (!e.name)
        return Failure::Other;

    // No keyring service installed (or it can't start)
    if (sd_bus_error_has_name(&e, SD_BUS_ERROR_SERVICE_UNKNOWN) || sd_bus_error_has_name(&e, SD_BUS_ERROR_NAME_HAS_NO_OWNER) ||
        sd_bus_error_has_name(&e, SD_BUS_ERROR_NO_REPLY) || sd_bus_error_has_name(&e, SD_BUS_ERROR_TIMEOUT) ||
        std::strncmp(e.name, "org.freedesktop.DBus.Error.Spawn", 32) == 0)
        return Failure::Unavailable;

    return Failure::Other;
}

static Failure OpenSession(sd_bus *bus, Session &session) noexcept
{
    BusError err;
    Message reply;

    if (sd_bus_call_method(bus, Dest, ServicePath, IService, "OpenSession", &err.e, &reply.m, "sv", "plain", "s", "") < 0)
        return FailureOf(err.e);

    const char *path {};

    if (sd_bus_message_skip(reply.m, "v") < 0 || sd_bus_message_read(reply.m, "o", &path) < 0)
        return Failure::Other;

    session.bus = bus;
    session.path = path;
    return Failure::None;
}

static Failure Unlock(sd_bus *bus, const std::vector<std::string> &paths) noexcept
{
    Message m, reply;
    BusError err;

    if (sd_bus_message_new_method_call(bus, &m.m, Dest, ServicePath, IService, "Unlock") < 0 ||
        sd_bus_message_open_container(m.m, 'a', "o") < 0)
        return Failure::Other;

    for (const auto &p : paths)
        sd_bus_message_append(m.m, "o", p.c_str());

    sd_bus_message_close_container(m.m);

    if (sd_bus_call(bus, m.m, 0, &err.e, &reply.m) < 0)
        return FailureOf(err.e);

    const char *prompt {};

    if (sd_bus_message_skip(reply.m, "ao") < 0 || sd_bus_message_read(reply.m, "o", &prompt) < 0)
        return Failure::Other;

    return RunPrompt(bus, prompt) ? Failure::None : Failure::Dismissed;
}

/// The default collection (unlocked), made if there's none (the keyring asks for its password).
static Failure DefaultCollection(sd_bus *bus, std::string &collection) noexcept
{
    BusError err;
    Message reply;
    const char *path {};

    if (sd_bus_call_method(bus, Dest, ServicePath, IService, "ReadAlias", &err.e, &reply.m, "s", "default") < 0)
        return FailureOf(err.e);

    if (sd_bus_message_read(reply.m, "o", &path) < 0)
        return Failure::Other;

    collection = path;

    if (collection == "/")
    {
        Message m, created;
        BusError err2;

        if (sd_bus_message_new_method_call(bus, &m.m, Dest, ServicePath, IService, "CreateCollection") < 0 ||
            sd_bus_message_append(m.m, "a{sv}", 1, "org.freedesktop.Secret.Collection.Label", "s", "Login") < 0 ||
            sd_bus_message_append(m.m, "s", "default") < 0)
            return Failure::Other;

        if (sd_bus_call(bus, m.m, 0, &err2.e, &created.m) < 0)
            return FailureOf(err2.e);

        const char *col {}, *prompt {};

        if (sd_bus_message_read(created.m, "oo", &col, &prompt) < 0)
            return Failure::Other;

        collection = col;

        if (collection == "/" && !RunPrompt(bus, prompt, &collection))
            return Failure::Dismissed;

        if (collection.empty() || collection == "/")
            return Failure::Other;

        return Failure::None;
    }

    int locked {};
    BusError err3;

    if (sd_bus_get_property_trivial(bus, Dest, collection.c_str(), ICollection, "Locked", &err3.e, 'b', &locked) >= 0 && locked)
        return Unlock(bus, { collection });

    return Failure::None;
}

/// The items of the account @p id: unlocked, and locked.
static Failure Search(sd_bus *bus, const std::string &id, std::vector<std::string> &unlocked, std::vector<std::string> &locked) noexcept
{
    Message m, reply;
    BusError err;

    if (sd_bus_message_new_method_call(bus, &m.m, Dest, ServicePath, IService, "SearchItems") < 0 ||
        sd_bus_message_append(m.m, "a{ss}", 2, "xdg:schema", Schema, "account", id.c_str()) < 0)
        return Failure::Other;

    if (sd_bus_call(bus, m.m, 0, &err.e, &reply.m) < 0)
        return FailureOf(err.e);

    for (auto *list : { &unlocked, &locked })
    {
        if (sd_bus_message_enter_container(reply.m, 'a', "o") < 0)
            return Failure::Other;

        const char *path {};

        while (sd_bus_message_read(reply.m, "o", &path) > 0)
            list->emplace_back(path);

        sd_bus_message_exit_container(reply.m);
    }

    return Failure::None;
}

static Failure KeyringSave(sd_bus *bus, const std::string &id, const std::string &label, const std::string &secret) noexcept
{
    Session session;
    std::string collection;

    if (Failure f { OpenSession(bus, session) }; f != Failure::None)
        return f;

    if (Failure f { DefaultCollection(bus, collection) }; f != Failure::None)
        return f;

    Message m, reply;
    BusError err;

    if (sd_bus_message_new_method_call(bus, &m.m, Dest, collection.c_str(), ICollection, "CreateItem") < 0 ||
        sd_bus_message_open_container(m.m, 'a', "{sv}") < 0 ||
        sd_bus_message_append(m.m, "{sv}", "org.freedesktop.Secret.Item.Label", "s", label.c_str()) < 0 ||
        sd_bus_message_open_container(m.m, 'e', "sv") < 0 ||
        sd_bus_message_append(m.m, "s", "org.freedesktop.Secret.Item.Attributes") < 0 ||
        sd_bus_message_open_container(m.m, 'v', "a{ss}") < 0 ||
        sd_bus_message_append(m.m, "a{ss}", 2, "xdg:schema", Schema, "account", id.c_str()) < 0 ||
        sd_bus_message_close_container(m.m) < 0 ||
        sd_bus_message_close_container(m.m) < 0 ||
        sd_bus_message_close_container(m.m) < 0 ||
        sd_bus_message_open_container(m.m, 'r', "oayays") < 0 ||
        sd_bus_message_append(m.m, "o", session.path.c_str()) < 0 ||
        sd_bus_message_append_array(m.m, 'y', "", 0) < 0 ||
        sd_bus_message_append_array(m.m, 'y', secret.data(), secret.size()) < 0 ||
        sd_bus_message_append(m.m, "s", "text/plain") < 0 ||
        sd_bus_message_close_container(m.m) < 0 ||
        sd_bus_message_append(m.m, "b", 1) < 0)
        return Failure::Other;

    if (sd_bus_call(bus, m.m, 0, &err.e, &reply.m) < 0)
    {
        SVLog(CZWarning, CZLN, "The keyring couldn't store the secret: {}", err.e.message ? err.e.message : "");
        return FailureOf(err.e);
    }

    const char *item {}, *prompt {};

    if (sd_bus_message_read(reply.m, "oo", &item, &prompt) < 0)
        return Failure::Other;

    if (std::strcmp(item, "/") == 0 && !RunPrompt(bus, prompt))
        return Failure::Dismissed;

    return Failure::None;
}

static std::optional<std::string> KeyringLoad(sd_bus *bus, const std::string &id) noexcept
{
    Session session;
    std::vector<std::string> unlocked, locked;

    if (OpenSession(bus, session) != Failure::None || Search(bus, id, unlocked, locked) != Failure::None)
        return {};

    if (unlocked.empty())
    {
        if (locked.empty() || Unlock(bus, { locked.front() }) != Failure::None)
            return {};

        unlocked.push_back(locked.front());
    }

    Message reply;
    BusError err;

    if (sd_bus_call_method(bus, Dest, unlocked.front().c_str(), IItem, "GetSecret", &err.e, &reply.m, "o", session.path.c_str()) < 0)
        return {};

    const void *params {}, *value {};
    size_t paramsSize {}, valueSize {};
    const char *sessionPath {};

    if (sd_bus_message_enter_container(reply.m, 'r', "oayays") < 0 ||
        sd_bus_message_read(reply.m, "o", &sessionPath) < 0 ||
        sd_bus_message_read_array(reply.m, 'y', &params, &paramsSize) < 0 ||
        sd_bus_message_read_array(reply.m, 'y', &value, &valueSize) < 0)
        return {};

    return std::string(static_cast<const char*>(value), valueSize);
}

static void KeyringDelete(sd_bus *bus, const std::string &id) noexcept
{
    std::vector<std::string> unlocked, locked;

    if (Search(bus, id, unlocked, locked) != Failure::None)
        return;

    unlocked.insert(unlocked.end(), locked.begin(), locked.end());

    for (const auto &item : unlocked)
    {
        Message reply;
        BusError err;
        const char *prompt {};

        if (sd_bus_call_method(bus, Dest, item.c_str(), IItem, "Delete", &err.e, &reply.m, "") >= 0 &&
            sd_bus_message_read(reply.m, "o", &prompt) > 0)
            RunPrompt(bus, prompt);
    }
}

/* ------------------------------------------- File ------------------------------------------- */

static std::filesystem::path FilePath() noexcept
{
    std::filesystem::path dir;

    if (const char *data { getenv("XDG_DATA_HOME") }; data && data[0] == '/')
        dir = data;
    else if (const char *home { getenv("HOME") })
        dir = std::filesystem::path(home) / ".local" / "share";
    else
        return {};

    return dir / "cz-accounts" / "secrets";
}

static std::string Hex(const std::string &s) noexcept
{
    static constexpr char digits[] { "0123456789abcdef" };
    std::string out;
    out.reserve(s.size() * 2);

    for (unsigned char c : s)
    {
        out += digits[c >> 4];
        out += digits[c & 15];
    }

    return out;
}

static std::optional<std::string> Unhex(const std::string &s) noexcept
{
    if (s.size() % 2)
        return {};

    const auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };

    std::string out;

    for (size_t i = 0; i < s.size(); i += 2)
    {
        const int hi { value(s[i]) }, lo { value(s[i + 1]) };

        if (hi < 0 || lo < 0)
            return {};

        out += char(hi << 4 | lo);
    }

    return out;
}

/// id → secret
static std::map<std::string, std::string> FileRead() noexcept
{
    std::map<std::string, std::string> secrets;
    std::ifstream file { FilePath() };
    std::string line;

    while (std::getline(file, line))
    {
        const auto space { line.find(' ') };

        if (line.empty() || line[0] == '#' || space == std::string::npos)
            continue;

        if (auto secret { Unhex(line.substr(space + 1)) })
            secrets[line.substr(0, space)] = std::move(*secret);
    }

    return secrets;
}

static bool FileWrite(const std::map<std::string, std::string> &secrets) noexcept
{
    const auto path { FilePath() };

    if (path.empty())
        return false;

    // Only the user can read them
    mkdir(path.parent_path().parent_path().c_str(), 0700);
    mkdir(path.parent_path().c_str(), 0700);

    const auto tmp { std::filesystem::path(path).concat(".tmp") };
    const int fd { open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) };

    if (fd < 0)
        return false;

    fchmod(fd, 0600);

    std::string data { "# Internet Accounts' passwords (used when there's no keyring service): account id, hex\n" };

    for (const auto &[id, secret] : secrets)
        data += id + " " + Hex(secret) + "\n";

    bool ok { write(fd, data.data(), data.size()) == ssize_t(data.size()) };
    ok &= fsync(fd) == 0;
    close(fd);

    std::error_code ec;

    if (ok)
        std::filesystem::rename(tmp, path, ec);
    else
        std::filesystem::remove(tmp, ec);

    return ok && !ec;
}

/* ------------------------------------------- API -------------------------------------------- */

bool SVSecrets::Save(sd_bus *bus, const std::string &id, const std::string &label, const std::string &secret,
                     Store &where, std::string &error) noexcept
{
    if (bus)
    {
        switch (KeyringSave(bus, id, label, secret))
        {
        case Failure::None:
            where = Store::Keyring;

            // Not left in the file too (e.g. stored there while there was no keyring)
            if (auto secrets { FileRead() }; secrets.erase(id))
                FileWrite(secrets);

            return true;
        case Failure::Dismissed:
            error = "The keyring wasn't unlocked.";
            return false;
        case Failure::Unavailable:
            break;
        case Failure::Other:
            SVLog(CZWarning, CZLN, "The keyring failed: storing the password in a file instead");
            break;
        }
    }

    auto secrets { FileRead() };
    secrets[id] = secret;

    if (!FileWrite(secrets))
    {
        error = "The password couldn't be saved.";
        return false;
    }

    where = Store::File;
    return true;
}

std::optional<std::string> SVSecrets::Load(sd_bus *bus, const std::string &id, Store where) noexcept
{
    if (where == Store::Keyring)
        return bus ? KeyringLoad(bus, id) : std::nullopt;

    const auto secrets { FileRead() };

    if (const auto it { secrets.find(id) }; it != secrets.end())
        return it->second;

    return {};
}

void SVSecrets::Delete(sd_bus *bus, const std::string &id) noexcept
{
    if (bus)
        KeyringDelete(bus, id);

    if (auto secrets { FileRead() }; secrets.erase(id))
        FileWrite(secrets);
}
