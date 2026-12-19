#include <CZ/Services/SVNotificationApps.h>
#include <algorithm>
#include <cstdlib>
#include <fstream>

using namespace CZ;
namespace fs = std::filesystem;

fs::path SVNotificationApps::File() noexcept
{
    fs::path dir;

    if (const char *config { getenv("XDG_CONFIG_HOME") }; config && config[0] == '/')
        dir = config;
    else if (const char *home { getenv("HOME") }; home && home[0] == '/')
        dir = fs::path(home) / ".config";

    return dir / "cz-gazette" / "apps.conf";
}

bool SVNotificationApps::AlwaysAllowed(const std::string &id) noexcept
{
    return id == "org.cuarzo.Settings";
}

static std::string Trim(std::string_view s) noexcept
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return std::string(s);
}

SVNotificationApps SVNotificationApps::Load() noexcept
{
    SVNotificationApps out;
    std::ifstream f { File() };
    bool group { false };

    for (std::string line; std::getline(f, line); )
    {
        const std::string t { Trim(line) };

        if (t.empty() || t.starts_with('#'))
            continue;

        if (t.starts_with('['))
        {
            group = t == "[Apps]";
            continue;
        }

        const size_t eq { t.find('=') };

        if (!group || eq == std::string::npos)
            continue;

        const std::string id { Trim(std::string_view(t).substr(0, eq)) }, value { Trim(std::string_view(t).substr(eq + 1)) };

        if (!id.empty() && (value == "allow" || value == "deny"))
            out.set(id, value == "allow");
    }

    return out;
}

bool SVNotificationApps::save() const noexcept
{
    const fs::path path { File() };
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp { path.string() + ".tmp" };

    {
        std::ofstream f { tmp, std::ios::trunc };

        if (!f)
            return false;

        f << "[Apps]\n";

        for (const auto &app : apps)
            f << app.id << '=' << (app.allowed ? "allow" : "deny") << '\n';

        if (!f.flush())
            return false;
    }

    fs::rename(tmp, path, ec);

    if (ec)
        fs::remove(tmp, ec);

    return !ec;
}

SVNotificationApps::Permission SVNotificationApps::permission(const std::string &id) const noexcept
{
    if (AlwaysAllowed(id))
        return Permission::Allowed;

    for (const auto &app : apps)
        if (app.id == id)
            return app.allowed ? Permission::Allowed : Permission::Denied;

    return Permission::Ask;
}

void SVNotificationApps::set(const std::string &id, bool allowed) noexcept
{
    const auto it { std::lower_bound(apps.begin(), apps.end(), id, [](const App &a, const std::string &id){ return a.id < id; }) };

    if (it != apps.end() && it->id == id)
        it->allowed = allowed;
    else
        apps.insert(it, { id, allowed });
}
