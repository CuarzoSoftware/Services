#include <CZ/Services/SVAudio.h>
#include <CZ/Services/SVLog.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

using namespace CZ;

// The virtual devices routing to some channels of another one (see SVAudio::select())
static constexpr const char *OutputRemap { "cz_channels_output" };
static constexpr const char *InputRemap { "cz_channels_input" };

/* ------------------------------------------ Helpers ------------------------------------------ */

// The environment with LC_ALL=C (untranslated output to parse)
static std::vector<char*> CEnv() noexcept
{
    std::vector<char*> env;

    for (char **e = environ; *e; e++)
        if (strncmp(*e, "LC_ALL=", 7) != 0)
            env.push_back(*e);

    env.push_back(const_cast<char*>("LC_ALL=C"));
    env.push_back(nullptr);
    return env;
}

/**
 * Starts @p args with its stdout in a pipe (if @p out isn't nullptr, its read end, non-blocking if
 * @p nonBlocking) and stderr discarded. Returns the pid, -1 on failure.
 */
static pid_t Spawn(const std::vector<std::string> &args, int *out, bool nonBlocking = false) noexcept
{
    std::vector<char*> argv;

    for (const auto &a : args)
        argv.push_back(const_cast<char*>(a.c_str()));

    argv.push_back(nullptr);

    int fds[2] { -1, -1 };

    if (out && pipe2(fds, O_CLOEXEC) != 0)
        return -1;

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

    if (out)
        posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    else
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);

    auto env { CEnv() };
    pid_t pid;
    const int ret { posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), env.data()) };
    posix_spawn_file_actions_destroy(&actions);

    if (out)
    {
        close(fds[1]);

        if (ret != 0)
        {
            close(fds[0]);
            return -1;
        }

        if (nonBlocking)
            fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

        *out = fds[0];
    }

    return ret == 0 ? pid : -1;
}

// Runs a command and waits for it (worker thread only). Its stdout, empty if it failed.
static std::string Run(const std::vector<std::string> &args, bool *ok = nullptr) noexcept
{
    int fd { -1 };
    const pid_t pid { Spawn(args, &fd) };

    if (ok)
        *ok = false;

    if (pid < 0)
        return {};

    std::string out;
    char buf[4096];
    ssize_t n;

    while ((n = read(fd, buf, sizeof(buf))) > 0)
        out.append(buf, size_t(n));

    close(fd);

    int status { 0 };
    waitpid(pid, &status, 0);

    if (ok)
        *ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;

    return out;
}

// Stops a child we don't wait for (reaped by a detached thread)
static void Stop(pid_t pid) noexcept
{
    if (pid <= 0)
        return;

    kill(pid, SIGTERM);
    std::thread([pid]{ waitpid(pid, nullptr, 0); }).detach();
}

static bool InPath(const std::string &program) noexcept
{
    const char *path { getenv("PATH") };
    std::istringstream dirs { path ? path : "/usr/local/bin:/usr/bin:/bin" };

    for (std::string dir; std::getline(dirs, dir, ':');)
        if (!dir.empty() && access((dir + "/" + program).c_str(), X_OK) == 0)
            return true;

    return false;
}

static std::string Trim(std::string s) noexcept
{
    const auto b { s.find_first_not_of(" \t\r\n") };

    if (b == std::string::npos)
        return {};

    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

/**
 * Parses `pactl list sinks` (or sources, @p input), in the C locale. Monitors of outputs are skipped.
 *
 * Sink #671
 *     Name: alsa_output...
 *     Description: Raptor Lake High Definition Audio Controller Speaker
 *     Mute: no
 *     Volume: front-left: 36863 /  56% / -14.99 dB,   front-right: 36863 /  56% / -14.99 dB
 *     Properties:
 *         device.bus = "pci"
 *     Active Port: [Out] Speaker
 */
static std::vector<SVAudioDevice> ParseDevices(const std::string &text, bool input) noexcept
{
    struct Raw
    {
        SVAudioDevice dev;
        std::string description, bus, api, cls, deviceDescription, port, factory, icon;
        bool virtualNode { false };
    };

    std::vector<Raw> raws;
    std::istringstream in { text };
    std::string line;
    bool inVolume { false };
    const std::string header { input ? "Source #" : "Sink #" };

    const auto prop = [](const std::string &line, const char *key, std::string &value) -> bool {
        const std::string k { std::string(key) + " = \"" };
        const auto p { line.find(k) };

        if (p == std::string::npos)
            return false;

        value = line.substr(p + k.size());

        if (!value.empty() && value.back() == '"')
            value.pop_back();

        return true;
    };

    while (std::getline(in, line))
    {
        if (line.rfind(header, 0) == 0)
        {
            raws.emplace_back();
            inVolume = false;
            continue;
        }

        if (raws.empty())
            continue;

        Raw &r { raws.back() };
        const std::string t { Trim(line) };
        std::string v;

        if (t.rfind("Name: ", 0) == 0)
            r.dev.name = t.substr(6);
        else if (t.rfind("Description: ", 0) == 0)
            r.description = t.substr(13);
        else if (t.rfind("Mute: ", 0) == 0)
            r.dev.muted = t.substr(6) == "yes";
        else if (t.rfind("Volume: ", 0) == 0 && !inVolume)
        {
            // The channels' percents, averaged
            inVolume = true;
            float sum { 0.f };
            int n { 0 };
            size_t pos { 0 };

            while ((pos = t.find('%', pos)) != std::string::npos)
            {
                size_t b { pos };

                while (b > 0 && std::isdigit(static_cast<unsigned char>(t[b - 1])))
                    b--;

                if (b < pos)
                {
                    sum += float(std::atoi(t.substr(b, pos - b).c_str()));
                    n++;
                }

                pos++;
            }

            r.dev.volume = n > 0 ? sum / float(n) / 100.f : 0.f;
        }
        else if (t.rfind("Active Port: ", 0) == 0)
            r.port = t.substr(13);
        else if (t.rfind("Channel Map: ", 0) == 0)
        {
            std::istringstream channels { t.substr(13) };
            std::string channel;

            while (std::getline(channels, channel, ','))
                r.dev.channels.push_back(Trim(channel));
        }
        else if (prop(t, "cz.master", v))
            r.dev.remapMaster = v;
        else if (prop(t, "cz.channels", v))
        {
            std::istringstream list { v };
            std::string n;

            while (std::getline(list, n, ','))
                r.dev.remapChannels.push_back(UInt32(std::atoi(n.c_str())));
        }
        else if (prop(t, "device.bus", v))
            r.bus = v;
        else if (prop(t, "device.api", v))
            r.api = v;
        else if (prop(t, "device.class", v))
            r.cls = v;
        else if (prop(t, "device.description", v))
            r.deviceDescription = v;
        else if (prop(t, "factory.name", v))
            r.factory = v;
        else if (prop(t, "device.icon_name", v))
            r.icon = v;
        else if (prop(t, "node.virtual", v))
            r.virtualNode = v == "true";
    }

    std::vector<SVAudioDevice> devices;

    for (Raw &r : raws)
    {
        if (r.dev.name.empty() || r.cls == "monitor" || r.dev.name.ends_with(".monitor"))
            continue;

        SVAudioDevice &d { r.dev };
        const bool hdmi { r.port.find("HDMI") != std::string::npos || r.description.find("HDMI") != std::string::npos };

        if (r.bus == "bluetooth" || r.api == "bluez5")
            d.type = "Bluetooth";
        else if (r.bus == "usb")
            d.type = "USB";
        else if (hdmi)
            d.type = "HDMI";
        else if (r.api.empty() || r.virtualNode || r.factory.find("null") != std::string::npos)
            d.type = "Virtual";
        else
            d.type = "Built-in";

        if (!d.remapMaster.empty())
        {
            d.type = "Virtual";
            d.displayName = r.description;
            devices.push_back(std::move(d));
            continue;
        }

        // Built-in ones: the part after the controller ("… Controller Speaker" → "Speaker")
        d.displayName = r.description;

        if ((d.type == "Built-in" || d.type == "HDMI") && !r.deviceDescription.empty() &&
            r.description.size() > r.deviceDescription.size() + 1 && r.description.rfind(r.deviceDescription + " ", 0) == 0)
            d.displayName = r.description.substr(r.deviceDescription.size() + 1);

        if (d.displayName.empty())
            d.displayName = d.name;

        devices.push_back(std::move(d));
    }

    return devices;
}

/* ---------------------------------------- SVAudioState --------------------------------------- */

const SVAudioDevice *SVAudioState::find(bool input, const std::string &name) const noexcept
{
    for (const auto &d : input ? inputs : outputs)
        if (d.name == name)
            return &d;

    return nullptr;
}

std::string SVAudioState::ChannelsName(bool input, const std::vector<UInt32> &channels) noexcept
{
    if (channels.empty())
        return {};

    if (channels.size() == 1)
        return "Channel " + std::to_string(channels[0] + 1);

    std::string name { input ? "Channels " : "Channels " };

    for (size_t i = 0; i < channels.size(); i++)
        name += (i ? "+" : "") + std::to_string(channels[i] + 1);

    return name;
}

/* ------------------------------------------- SVAudio ------------------------------------------ */

static std::filesystem::path ConfigDir() noexcept
{
    const char *config { getenv("XDG_CONFIG_HOME") };
    const char *home { getenv("HOME") };
    return config && *config ? std::filesystem::path(config) : std::filesystem::path(home ? home : "/tmp") / ".config";
}

// Where the chosen channels are remembered (recreated if missing, e.g. after logging in again)
static std::filesystem::path SelectionFile() noexcept
{
    return ConfigDir() / "cz-services" / "audio-channels";
}

static std::weak_ptr<SVAudio> s_instance;

std::shared_ptr<SVAudio> SVAudio::GetOrMake() noexcept
{
    auto instance { s_instance.lock() };

    if (!instance)
        s_instance = instance = std::shared_ptr<SVAudio>(new SVAudio());

    return instance;
}

std::shared_ptr<SVAudio> SVAudio::Get() noexcept
{
    return s_instance.lock();
}

SVAudio::SVAudio() noexcept
{
    m_refreshTimer = std::make_unique<CZTimer>([this](CZTimer*){ refresh(); });
    m_retryTimer = std::make_unique<CZTimer>([this](CZTimer*){ startMonitor(); });

    // Saved: "output <device> <channel>,<channel>"
    std::error_code ec;
    const bool saved { std::filesystem::exists(SelectionFile(), ec) };

    // Firmament kept it until it moved here
    std::ifstream file { saved ? SelectionFile() : ConfigDir() / "cz-firmament" / "audio-channels" };
    std::string direction, device, channels;

    while (file >> direction >> device >> channels)
    {
        Saved &saved { direction == "input" ? m_savedInput : m_savedOutput };
        saved.device = device;
        std::istringstream list { channels };
        std::string n;

        while (std::getline(list, n, ','))
            saved.channels.push_back(UInt32(std::atoi(n.c_str())));
    }

    startMonitor();
    refresh();
}

SVAudio::~SVAudio() noexcept
{
    stopInputLevel();
    stopMonitor();
}

void SVAudio::refresh() noexcept
{
    // Coalesced: one running, at most one more queued
    if (m_busy)
    {
        m_again = true;
        return;
    }

    m_busy = true;

    m_worker.run([this](sd_bus*) -> std::function<void()> {
        SVAudioState s;
        bool ok;
        const std::string sinks { Run({ "pactl", "list", "sinks" }, &ok) };
        s.available = ok;

        if (ok)
        {
            auto outputs { ParseDevices(sinks, false) };
            auto inputs { ParseDevices(Run({ "pactl", "list", "sources" }), true) };
            const std::string defaultOutput { Trim(Run({ "pactl", "get-default-sink" })) };
            const std::string defaultInput { Trim(Run({ "pactl", "get-default-source" })) };

            // Our remaps aren't listed: the device they route to is, with the channels chosen
            const auto split = [](std::vector<SVAudioDevice> &all, const std::string &def, SVAudioSelection &sel,
                                  std::vector<SVAudioDevice> &out) {
                for (auto &d : all)
                {
                    if (!d.remapMaster.empty())
                    {
                        if (d.name == def)
                        {
                            sel = { d.remapMaster, d.remapChannels, d.volume, d.muted, true };
                            sel.node = d.name;
                        }
                        continue;
                    }

                    out.push_back(d);
                }

                if (sel.device.empty())
                    for (const auto &d : out)
                        if (d.name == def)
                            sel = { d.name, {}, d.volume, d.muted, true, d.name };
            };

            split(outputs, defaultOutput, s.output, s.outputs);
            split(inputs, defaultInput, s.input, s.inputs);
        }

        s.loaded = true;

        return [this, s = std::move(s)]() mutable {
            m_busy = false;
            m_state = std::move(s);
            restoreSaved();
            onChanged.notify();

            if (m_again)
            {
                m_again = false;
                refresh();
            }
        };
    });
}

void SVAudio::restoreSaved() noexcept
{
    // Once (see restoreChannels()): the remap of the channels chosen last time, if missing (e.g. a
    // new session) and its device is there
    if (!m_restore || !m_state.loaded || !m_state.available)
        return;

    m_restore = false;

    for (bool input : { false, true })
    {
        const Saved &saved { input ? m_savedInput : m_savedOutput };
        const SVAudioSelection &current { input ? m_state.input : m_state.output };

        if (saved.device.empty() || saved.channels.empty() || !m_state.find(input, saved.device))
            continue;

        if (current.device == saved.device && current.channels == saved.channels)
            continue;

        select(input, saved.device, saved.channels);
    }
}

void SVAudio::restoreChannels() noexcept
{
    m_restore = true;
    restoreSaved();
}

void SVAudio::save() noexcept
{
    std::error_code ec;
    std::filesystem::create_directories(SelectionFile().parent_path(), ec);
    std::ofstream file { SelectionFile(), std::ios::trunc };

    for (const auto &[direction, saved] : { std::pair { "output", &m_savedOutput }, std::pair { "input", &m_savedInput } })
    {
        if (saved->device.empty() || saved->channels.empty())
            continue;

        std::string channels;

        for (size_t i = 0; i < saved->channels.size(); i++)
            channels += (i ? "," : "") + std::to_string(saved->channels[i]);

        file << direction << ' ' << saved->device << ' ' << channels << '\n';
    }
}

void SVAudio::select(bool input, const std::string &device, std::vector<UInt32> channels) noexcept
{
    const SVAudioDevice *dev { m_state.find(input, device) };

    if (!dev)
        return;

    // Only existing channels
    std::erase_if(channels, [dev](UInt32 c){ return c >= dev->channels.size(); });

    // Shown right away (confirmed by the refresh)
    SVAudioSelection &sel { input ? m_state.input : m_state.output };
    sel.device = device;
    sel.channels = channels;
    onChanged.notify();

    Saved &saved { input ? m_savedInput : m_savedOutput };
    saved = { device, channels };
    save();

    std::vector<std::string> masterMap;

    for (UInt32 c : channels)
        masterMap.push_back(dev->channels[c]);

    std::string description { dev->displayName + " (" + SVAudioState::ChannelsName(input, channels) + ")" };
    std::erase_if(description, [](char c){ return c == '"' || c == '\'' || c == '\\'; });

    m_worker.run([this, input, device, channels, masterMap, description](sd_bus*) -> std::function<void()> {
        const char *remap { input ? InputRemap : OutputRemap };

        // The previous remap (one per direction)
        std::istringstream modules { Run({ "pactl", "list", "modules", "short" }) };
        std::string line;

        while (std::getline(modules, line))
            if (line.find(std::string(input ? "source_name=" : "sink_name=") + remap) != std::string::npos)
                Run({ "pactl", "unload-module", line.substr(0, line.find_first_of(" \t")) });

        std::string node { device };

        if (!channels.empty())
        {
            std::string masterChannels, ids;

            for (size_t i = 0; i < masterMap.size(); i++)
            {
                masterChannels += (i ? "," : "") + masterMap[i];
                ids += (i ? "," : "") + std::to_string(channels[i]);
            }

            // Its channels: a stereo pair, or a mono input
            const std::string map { input ? (channels.size() == 1 ? "mono" : "front-left,front-right") :
                                            (channels.size() == 1 ? "mono" : "front-left,front-right") };
            const std::string props { std::string(input ? "source_properties=" : "sink_properties=") +
                "'device.description=\"" + description + "\" cz.master=\"" + device + "\" cz.channels=\"" + ids + "\"'" };

            bool ok;
            Run({ "pactl", "load-module", input ? "module-remap-source" : "module-remap-sink",
                  std::string(input ? "source_name=" : "sink_name=") + remap,
                  "master=" + device,
                  "channels=" + std::to_string(channels.size()),
                  "master_channel_map=" + masterChannels,
                  "channel_map=" + map,
                  "remix=no",
                  props }, &ok);

            if (ok)
                node = remap;
            else
                SVLog(CZWarning, CZLN, "Couldn't route to the channels {} of {}", ids, device);
        }

        Run({ "pactl", input ? "set-default-source" : "set-default-sink", node });
        return [this]{ refresh(); };
    });
}

void SVAudio::setVolume(bool input, float volume) noexcept
{
    SVAudioSelection &sel { input ? m_state.input : m_state.output };

    if (sel.node.empty())
        return;

    sel.volume = volume;
    sel.muted = volume <= 0.f;
    m_pendingVolume[input] = volume;
    m_pendingMute[input] = -1; // Follows the volume
    applyVolume();
}

void SVAudio::setMuted(bool input, bool muted) noexcept
{
    SVAudioSelection &sel { input ? m_state.input : m_state.output };

    if (sel.node.empty())
        return;

    sel.muted = muted;
    m_pendingMute[input] = muted;
    applyVolume();
}

void SVAudio::applyVolume() noexcept
{
    if (m_volumeBusy || (m_pendingVolume[0] < 0.f && m_pendingVolume[1] < 0.f && m_pendingMute[0] < 0 && m_pendingMute[1] < 0))
        return;

    m_volumeBusy = true;
    const float volumes[2] { m_pendingVolume[0], m_pendingVolume[1] };
    const int mutes[2] { m_pendingMute[0], m_pendingMute[1] };
    m_pendingVolume[0] = m_pendingVolume[1] = -1.f;
    m_pendingMute[0] = m_pendingMute[1] = -1;

    m_worker.run([this, volumes, mutes](sd_bus*) -> std::function<void()> {
        const auto percent = [](float v){ return std::to_string(std::lround(std::clamp(v, 0.f, 1.5f) * 100.f)) + "%"; };

        for (int input : { 0, 1 })
        {
            const char *node { input ? "@DEFAULT_SOURCE@" : "@DEFAULT_SINK@" };
            const char *mute { input ? "set-source-mute" : "set-sink-mute" };

            if (volumes[input] >= 0.f)
            {
                Run({ "pactl", input ? "set-source-volume" : "set-sink-volume", node, percent(volumes[input]) });
                Run({ "pactl", mute, node, volumes[input] > 0.f ? "0" : "1" });
            }

            if (mutes[input] >= 0)
                Run({ "pactl", mute, node, mutes[input] ? "1" : "0" });
        }

        return [this]{
            m_volumeBusy = false;
            applyVolume();
        };
    });
}

void SVAudio::play(const std::string &path, const std::string &device, float volume) noexcept
{
    if (path.empty())
        return;

    std::vector<std::string> args { "pw-play" };
    char volumeStr[16];
    snprintf(volumeStr, sizeof(volumeStr), "%.2f", double(std::clamp(volume, 0.f, 1.f)));
    args.push_back("--volume");
    args.push_back(volumeStr);

    if (!device.empty())
    {
        args.push_back("--target");
        args.push_back(device);
    }

    args.push_back(path);

    if (const pid_t pid { Spawn(args, nullptr) }; pid > 0)
        std::thread([pid]{ waitpid(pid, nullptr, 0); }).detach();
}

/* ------------------------------------------ Monitor ------------------------------------------ */

void SVAudio::startMonitor() noexcept
{
    stopMonitor();

    // A line per server event, e.g. "Event 'change' on sink #56"
    int fd { -1 };

    // It only notices that this process is gone when it has something to write, so it'd outlive it:
    // setpriv (util-linux) makes the kernel end it too, however this process ends
    if (InPath("pactl"))
    {
        m_monitorPid = Spawn({ "setpriv", "--pdeathsig", "TERM", "pactl", "subscribe" }, &fd, true);

        if (m_monitorPid < 0)
            m_monitorPid = Spawn({ "pactl", "subscribe" }, &fd, true);
    }

    if (m_monitorPid < 0)
    {
        m_monitorPid = -1;
        SVLog(CZWarning, CZLN, "Failed to run pactl subscribe: audio changes won't be tracked");
        return;
    }

    m_monitorSource = CZEventSource::Make(fd, EPOLLIN, CZOwn::Own, [this](int fd, UInt32 events, CZEventSource *) {
        char buf[1024];
        ssize_t n;
        bool changed { false };

        while ((n = read(fd, buf, sizeof(buf))) > 0)
            m_monitorBuffer.append(buf, size_t(n));

        size_t nl;

        while ((nl = m_monitorBuffer.find('\n')) != std::string::npos)
        {
            const std::string line { m_monitorBuffer.substr(0, nl) };
            m_monitorBuffer.erase(0, nl + 1);

            // Not the clients/streams (e.g. our own parec coming and going)
            if (line.find(" sink ") != std::string::npos || line.find(" source ") != std::string::npos ||
                line.find(" server") != std::string::npos || line.find(" card ") != std::string::npos)
                changed = true;
        }

        if (changed && !m_refreshTimer->running())
            m_refreshTimer->start(150);

        // pactl quit (e.g. the audio server restarted): again in a while
        if (n == 0 || (events & (EPOLLHUP | EPOLLERR)))
        {
            // Drop the dead pipe: epoll reports a hang-up whatever the events, so setEvents(0) would leave it
            // firing (100% CPU, and the retry restarted forever). CZCore keeps the source alive until this returns.
            m_monitorSource.reset();
            m_retryTimer->start(3000);
            m_refreshTimer->start(150);
        }
    });
}

void SVAudio::stopMonitor() noexcept
{
    m_monitorSource.reset();
    m_monitorBuffer.clear();
    Stop(m_monitorPid);
    m_monitorPid = -1;
}

/* ---------------------------------------- Input level ---------------------------------------- */

void SVAudio::startInputLevel(const std::string &name) noexcept
{
    stopInputLevel();

    if (name.empty())
        return;

    // Mono, 16-bit, 8 kHz: plenty for a meter. Small latency: the level follows the voice.
    int fd { -1 };
    m_levelPid = Spawn({ "parec", "-d", name, "--raw", "--format=s16le", "--rate=8000", "--channels=1",
                         "--latency-msec=40", std::string("--client-name=") + program_invocation_short_name }, &fd, true);

    if (m_levelPid < 0)
    {
        m_levelPid = -1;
        SVLog(CZWarning, CZLN, "Failed to run parec: no input level");
        return;
    }

    m_levelSource = CZEventSource::Make(fd, EPOLLIN, CZOwn::Own, [this](int fd, UInt32 events, CZEventSource *) {
        handleLevelData(fd);

        // parec quit (e.g. the device is gone): no level until started again
        if (events & (EPOLLHUP | EPOLLERR))
        {
            m_levelSource.reset(); // As the monitor's: a hung-up pipe can't be silenced with setEvents(0)
            m_level = 0.f;
            onInputLevel.notify(0.f);
        }
    });
}

void SVAudio::handleLevelData(int fd) noexcept
{
    Int16 samples[2048];
    ssize_t n;
    double sum { 0.0 };
    size_t count { 0 };

    while ((n = read(fd, samples, sizeof(samples))) > 0)
    {
        for (ssize_t i = 0; i < n / ssize_t(sizeof(Int16)); i++)
            sum += double(samples[i]) * double(samples[i]);

        count += size_t(n) / sizeof(Int16);
    }

    if (count == 0)
        return;

    // Loudness (RMS, not peaks: clicks don't pin it), in decibels over the last 60 dB
    const float amplitude { float(std::sqrt(sum / double(count))) / 32768.f };
    const float db { amplitude > 0.f ? 20.f * std::log10(amplitude) : -100.f };
    const float level { std::clamp((db + 60.f) / 60.f, 0.f, 1.f) };

    // Rises at once, falls smoothly
    m_level = level > m_level ? level : m_level * 0.8f + level * 0.2f;
    onInputLevel.notify(m_level);
}

void SVAudio::stopInputLevel() noexcept
{
    m_levelSource.reset();
    Stop(m_levelPid);
    m_levelPid = -1;

    if (m_level != 0.f)
    {
        m_level = 0.f;
        onInputLevel.notify(0.f);
    }
}
