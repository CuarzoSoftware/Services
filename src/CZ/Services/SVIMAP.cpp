#include <CZ/Services/SVIMAP.h>
#include <CZ/Services/SVLog.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <CZ/Services/Private/SVMailConnection.h>
#include <algorithm>
#include <cstring>

using namespace CZ;
using namespace CZ::SVDAVHelpers;

/* ------------------------------------------ Values ------------------------------------------ */

/// A part of a response: an atom, a string, NIL or a list of them.
struct SVIMAP::Value
{
    enum Kind { Atom, String, Nil, List } kind { Nil };
    std::string text;
    std::vector<Value> items;

    bool is(const char *atom) const noexcept { return kind == Atom && strcasecmp(text.c_str(), atom) == 0; }
    UInt64 number() const noexcept { return strtoull(text.c_str(), nullptr, 10); }
};

static std::string Upper(std::string s) noexcept
{
    for (char &c : s)
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
    return s;
}

static void ParseValues(const std::string &s, size_t &i, std::vector<SVIMAP::Value> &out, int depth) noexcept
{
    while (i < s.size())
    {
        const char c { s[i] };

        if (c == ' ' || c == '\r' || c == '\n')
        {
            i++;
            continue;
        }

        if (c == ')')
        {
            i++;

            if (depth > 0)
                return;
            continue;
        }

        SVIMAP::Value v;

        if (c == '(')
        {
            i++;
            v.kind = SVIMAP::Value::List;

            // Nested without end: not what servers say
            if (depth > 60)
                return;

            ParseValues(s, i, v.items, depth + 1);
        }
        else if (c == '"')
        {
            v.kind = SVIMAP::Value::String;

            for (i++; i < s.size() && s[i] != '"'; i++)
            {
                if (s[i] == '\\' && i + 1 < s.size())
                    i++;
                v.text += s[i];
            }
            i++;
        }
        else if (c == '{')
        {
            // {size}\r\n, then that many bytes
            const size_t size { size_t(strtoull(s.c_str() + i + 1, nullptr, 10)) };
            const size_t end { s.find('\n', i) };

            if (end == std::string::npos)
            {
                i = s.size();
                return;
            }

            v.kind = SVIMAP::Value::String;
            v.text = s.substr(end + 1, size);
            i = std::min(s.size(), end + 1 + size);
        }
        else
        {
            // BODY[HEADER.FIELDS (FROM TO)]<0>: the spaces in brackets are of it
            int brackets { 0 };
            v.kind = SVIMAP::Value::Atom;

            for (; i < s.size(); i++)
            {
                const char a { s[i] };

                if (a == '[')
                    brackets++;
                else if (a == ']' && brackets > 0)
                    brackets--;
                else if (brackets == 0 && (a == ' ' || a == '(' || a == ')' || a == '\r' || a == '\n'))
                    break;

                v.text += a;
            }

            if (strcasecmp(v.text.c_str(), "NIL") == 0)
                v.kind = SVIMAP::Value::Nil;
        }

        out.push_back(std::move(v));
    }
}

static std::string Quote(const std::string &s) noexcept
{
    std::string out { "\"" };

    for (char c : s)
    {
        if (c == '\r' || c == '\n' || c == '\0')
            continue;

        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }

    return out + "\"";
}

/// The number after @p key in @p text ("[UIDNEXT 30]"), 0 if it isn't there.
static UInt64 CodeNumber(const std::string &text, const std::string &key) noexcept
{
    const auto at { Upper(text).find("[" + key + " ") };
    return at == std::string::npos ? 0 : strtoull(text.c_str() + at + key.size() + 2, nullptr, 10);
}

std::string SVIMAP::Set(const std::vector<UInt32> &uids) noexcept
{
    std::string out;

    for (size_t i = 0; i < uids.size(); )
    {
        size_t j { i };

        while (j + 1 < uids.size() && uids[j + 1] == uids[j] + 1)
            j++;

        out += (out.empty() ? "" : ",") + std::to_string(uids[i]);

        if (j > i)
            out += ":" + std::to_string(uids[j]);

        i = j + 1;
    }

    return out;
}

std::vector<UInt32> SVIMAP::Uids(const std::string &set) noexcept
{
    std::vector<UInt32> out;
    const char *p { set.c_str() };

    while (*p >= '0' && *p <= '9')
    {
        char *end;
        UInt64 from { strtoull(p, &end, 10) }, to { from };

        if (*end == ':')
            to = strtoull(end + 1, &end, 10);

        if (to < from)
            std::swap(from, to);

        for (UInt64 uid = from; uid <= to && out.size() < 1000000; uid++)
            out.push_back(UInt32(uid));

        p = *end == ',' ? end + 1 : "";
    }

    return out;
}

/* ------------------------------------------ Names ------------------------------------------- */

static constexpr char Base64[] { "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+," };

std::string SVIMAP::EncodeName(const std::string &utf8) noexcept
{
    std::string out;
    std::vector<uint16_t> pending;
    const auto flush { [&]{
        if (pending.empty())
            return;

        out += '&';
        UInt32 bits { 0 };
        int count { 0 };

        for (uint16_t unit : pending)
        {
            bits = (bits << 16) | unit;
            count += 16;

            while (count >= 6)
            {
                count -= 6;
                out += Base64[(bits >> count) & 63];
            }
        }

        if (count > 0)
            out += Base64[(bits << (6 - count)) & 63];

        out += '-';
        pending.clear();
    } };

    for (size_t i = 0; i < utf8.size(); )
    {
        const auto c { uint8_t(utf8[i]) };

        if (c >= 0x20 && c < 0x7F)
        {
            flush();
            out += char(c);

            if (c == '&')
                out += '-';

            i++;
            continue;
        }

        const int extra { c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0 };
        UInt32 point { extra == 3 ? c & 7u : extra == 2 ? c & 15u : extra == 1 ? c & 31u : c };

        for (int k = 1; k <= extra && i + k < utf8.size(); k++)
            point = (point << 6) | (uint8_t(utf8[i + k]) & 63);

        i += 1 + extra;

        if (point >= 0x10000)
        {
            pending.push_back(uint16_t(0xD800 + ((point - 0x10000) >> 10)));
            pending.push_back(uint16_t(0xDC00 + ((point - 0x10000) & 0x3FF)));
        }
        else
            pending.push_back(uint16_t(point));
    }

    flush();
    return out;
}

std::string SVIMAP::DecodeName(const std::string &name) noexcept
{
    std::string out;
    const auto add { [&out](UInt32 p){
        if (p < 0x80)
            out += char(p);
        else if (p < 0x800)
            (out += char(0xC0 | (p >> 6))) += char(0x80 | (p & 63));
        else if (p < 0x10000)
            ((out += char(0xE0 | (p >> 12))) += char(0x80 | ((p >> 6) & 63))) += char(0x80 | (p & 63));
        else
            (((out += char(0xF0 | (p >> 18))) += char(0x80 | ((p >> 12) & 63))) += char(0x80 | ((p >> 6) & 63))) += char(0x80 | (p & 63));
    } };

    for (size_t i = 0; i < name.size(); i++)
    {
        const size_t end { name[i] == '&' ? name.find('-', i) : std::string::npos };

        if (end == std::string::npos)
        {
            out += name[i];
            continue;
        }

        if (end == i + 1)
            out += '&';

        UInt32 bits { 0 }, high { 0 };
        int count { 0 };

        for (size_t k = i + 1; k < end; k++)
        {
            const char *digit { std::strchr(Base64, name[k]) };

            if (!digit || !*digit)
                continue;

            bits = (bits << 6) | UInt32(digit - Base64);
            count += 6;

            if (count >= 16)
            {
                count -= 16;
                const UInt32 unit { (bits >> count) & 0xFFFF };

                if (unit >= 0xD800 && unit < 0xDC00)
                    high = unit;
                else if (unit >= 0xDC00 && unit < 0xE000)
                    add(0x10000 + ((high & 0x3FF) << 10) + (unit & 0x3FF));
                else
                    add(unit);
            }
        }

        i = end;
    }

    return out;
}

/// Servers that don't tell what their mailboxes are for: by their usual names.
static SVIMAP::Role RoleOf(const std::string &title) noexcept
{
    static const std::pair<const char*, SVIMAP::Role> names[] {
        { "sent", SVIMAP::Role::Sent }, { "sent items", SVIMAP::Role::Sent }, { "sent messages", SVIMAP::Role::Sent },
        { "sent mail", SVIMAP::Role::Sent }, { "enviados", SVIMAP::Role::Sent }, { "elementos enviados", SVIMAP::Role::Sent },
        { "drafts", SVIMAP::Role::Drafts }, { "draft", SVIMAP::Role::Drafts }, { "borradores", SVIMAP::Role::Drafts },
        { "trash", SVIMAP::Role::Trash }, { "deleted items", SVIMAP::Role::Trash }, { "deleted messages", SVIMAP::Role::Trash },
        { "papelera", SVIMAP::Role::Trash }, { "elementos eliminados", SVIMAP::Role::Trash },
        { "junk", SVIMAP::Role::Junk }, { "spam", SVIMAP::Role::Junk }, { "junk e-mail", SVIMAP::Role::Junk }, { "junk email", SVIMAP::Role::Junk },
        { "bulk mail", SVIMAP::Role::Junk }, { "correo no deseado", SVIMAP::Role::Junk },
        { "archive", SVIMAP::Role::Archive }, { "archives", SVIMAP::Role::Archive }, { "archivo", SVIMAP::Role::Archive } };

    const std::string lower { Lower(title) };

    for (const auto &[name, role] : names)
        if (lower == name)
            return role;

    return SVIMAP::Role::None;
}

/* ---------------------------------------- Connection ---------------------------------------- */

SVIMAP::SVIMAP() noexcept : m_connection(std::make_unique<SVMailConnection>()) {}
SVIMAP::~SVIMAP() noexcept { disconnect(); }

void SVIMAP::setCancelFlag(const std::atomic<bool> *flag) noexcept { m_connection->cancel = flag; }
bool SVIMAP::isOpen() const noexcept { return m_connection->isOpen(); }

bool SVIMAP::failed() noexcept
{
    m_error = m_connection->error;
    return false;
}

bool SVIMAP::connect(const SVMailServer &server, const std::string &password) noexcept
{
    m_error = {};
    m_capabilities.clear();

    if (!m_connection->open("imap", server, password))
        return failed();

    // Its capabilities may be others once signed in
    const bool ok { command("CAPABILITY", [this](const std::vector<Value> &r){
        if (!r.empty() && r[0].is("CAPABILITY"))
            for (size_t i = 1; i < r.size(); i++)
                m_capabilities.insert(Upper(r[i].text));
    }) };

    if (ok && has("ID"))
        command("ID NIL");

    return ok && isOpen();
}

void SVIMAP::disconnect() noexcept
{
    if (m_connection->isOpen())
        m_connection->send("Z LOGOUT\r\n");

    m_connection->close();
}

bool SVIMAP::readResponse(std::string &raw) noexcept
{
    raw.clear();
    std::string line;

    while (m_connection->readLine(line))
    {
        raw += line;

        // Ends with {size}: that many bytes follow, then the rest
        const auto open { line.empty() || line.back() != '}' ? std::string::npos : line.rfind('{') };

        if (open == std::string::npos || open + 2 >= line.size() ||
            line.find_first_not_of("0123456789+", open + 1) != line.size() - 1)
            return true;

        const UInt64 size { strtoull(line.c_str() + open + 1, nullptr, 10) };

        if (size > 512ull << 20)
        {
            m_connection->fail(SVMailError::Kind::Refused, "The server’s answer is too big.");
            return failed();
        }

        raw += "\r\n";

        if (!m_connection->read(raw, size))
            return failed();
    }

    return failed();
}

bool SVIMAP::command(const std::string &text, const Handler &untagged, const std::string *literal) noexcept
{
    m_error = {};
    m_tagged.clear();
    m_texts.clear();

    if (!isOpen())
    {
        m_error = { SVMailError::Kind::Network, "There’s no connection to the server.", {} };
        return false;
    }

    const std::string tag { "C" + std::to_string(++m_tag) };

    if (!m_connection->send(tag + " " + text + "\r\n"))
        return failed();

    std::string raw;

    while (readResponse(raw))
    {
        if (raw.starts_with("+"))
        {
            if (literal && (!m_connection->send(*literal) || !m_connection->send("\r\n")))
                return failed();

            literal = nullptr;
            continue;
        }

        if (raw.starts_with("* "))
        {
            const std::string_view rest { std::string_view(raw).substr(2) };

            if (const std::string word { Upper(std::string(rest.substr(0, 3))) }; word == "OK " || word == "NO " || word == "BAD")
            {
                m_texts.emplace_back(rest);
                continue;
            }

            if (Upper(std::string(rest.substr(0, 4))) == "BYE ")
            {
                m_connection->fail(SVMailError::Kind::Network, "The server closed the connection.", std::string(rest.substr(4)));
                return failed();
            }

            if (untagged)
            {
                std::vector<Value> values;
                size_t i { 2 };
                ParseValues(raw, i, values, 0);
                untagged(values);
            }
            continue;
        }

        if (!raw.starts_with(tag + " "))
            continue;

        m_tagged = raw.substr(tag.size() + 1);

        if (Upper(m_tagged.substr(0, 2)) == "OK")
            return true;

        std::string why { m_tagged.substr(std::min(m_tagged.size(), m_tagged.find(' ') + 1)) };
        m_error = { SVMailError::Kind::Refused, "The server answered: " + why, why };
        SVLog(CZDebug, CZLN, "IMAP: {}: {}", text.substr(0, text.find(' ')), m_tagged);
        return false;
    }

    return false;
}

/* ----------------------------------------- Mailboxes ----------------------------------------- */

bool SVIMAP::list(std::vector<Mailbox> &mailboxes) noexcept
{
    mailboxes.clear();
    const std::string options { has("LIST-EXTENDED") && has("SPECIAL-USE") ? " RETURN (SPECIAL-USE)" : "" };

    // * LIST (\HasNoChildren \Sent) "/" "Sent"
    const bool ok { command("LIST \"\" \"*\"" + options, [&mailboxes](const std::vector<Value> &r){
        if (r.size() < 4 || !r[0].is("LIST") || r[1].kind != Value::List)
            return;

        Mailbox m;
        m.name = r[3].text;
        m.separator = r[2].text.empty() ? '\0' : r[2].text[0];

        for (const Value &flag : r[1].items)
            if (flag.is("\\Noselect") || flag.is("\\NonExistent"))
                m.selectable = false;
            else if (flag.is("\\Sent"))
                m.role = Role::Sent;
            else if (flag.is("\\Drafts"))
                m.role = Role::Drafts;
            else if (flag.is("\\Junk") || flag.is("\\Spam"))
                m.role = Role::Junk;
            else if (flag.is("\\Trash"))
                m.role = Role::Trash;
            else if (flag.is("\\Archive"))
                m.role = Role::Archive;
            else if (flag.is("\\All") || flag.is("\\AllMail"))
                m.role = Role::All;
            else if (flag.is("\\Flagged") || flag.is("\\Starred"))
                m.role = Role::Flagged;

        if (strcasecmp(m.name.c_str(), "INBOX") == 0)
        {
            m.name = "INBOX";
            m.role = Role::Inbox;
        }

        const auto cut { m.separator ? m.name.rfind(m.separator) : std::string::npos };

        if (cut != std::string::npos)
            m.parent = m.name.substr(0, cut);

        m.title = m.role == Role::Inbox ? "Inbox" : DecodeName(cut == std::string::npos ? m.name : m.name.substr(cut + 1));

        if (!m.title.empty() && std::none_of(mailboxes.begin(), mailboxes.end(), [&m](const Mailbox &o){ return o.name == m.name; }))
            mailboxes.push_back(std::move(m));
    }) };

    // The ones not told, by their names (only at the top, or in the Inbox)
    for (Mailbox &m : mailboxes)
    {
        const Role role { m.role == Role::None && m.selectable && (m.parent.empty() || m.parent == "INBOX") ? RoleOf(m.title) : Role::None };

        if (role != Role::None && std::none_of(mailboxes.begin(), mailboxes.end(), [role](const Mailbox &o){ return o.role == role; }))
            m.role = role;
    }

    return ok;
}

bool SVIMAP::status(const std::string &mailbox, Status &status) noexcept
{
    status = {};
    return command("STATUS " + Quote(mailbox) + " (MESSAGES UNSEEN UIDNEXT UIDVALIDITY" + (has("CONDSTORE") ? " HIGHESTMODSEQ)" : ")"),
        [&status](const std::vector<Value> &r){
            if (r.size() < 3 || !r[0].is("STATUS") || r.back().kind != Value::List)
                return;

            const auto &items { r.back().items };

            for (size_t i = 0; i + 1 < items.size(); i += 2)
                if (items[i].is("MESSAGES"))
                    status.messages = UInt32(items[i + 1].number());
                else if (items[i].is("UNSEEN"))
                    status.unseen = UInt32(items[i + 1].number());
                else if (items[i].is("UIDNEXT"))
                    status.uidNext = UInt32(items[i + 1].number());
                else if (items[i].is("UIDVALIDITY"))
                    status.uidValidity = UInt32(items[i + 1].number());
                else if (items[i].is("HIGHESTMODSEQ"))
                    status.modSeq = items[i + 1].number();
        });
}

bool SVIMAP::select(const std::string &mailbox, Selected &selected) noexcept
{
    selected = {};
    const bool ok { command("SELECT " + Quote(mailbox) + (has("CONDSTORE") ? " (CONDSTORE)" : ""), [&selected](const std::vector<Value> &r){
        if (r.size() >= 2 && r[1].is("EXISTS"))
            selected.messages = UInt32(r[0].number());
    }) };

    for (const std::string &text : m_texts)
    {
        if (const UInt64 n { CodeNumber(text, "UIDVALIDITY") })
            selected.uidValidity = UInt32(n);
        if (const UInt64 n { CodeNumber(text, "UIDNEXT") })
            selected.uidNext = UInt32(n);
        if (const UInt64 n { CodeNumber(text, "HIGHESTMODSEQ") })
            selected.modSeq = n;
    }

    selected.readOnly = Upper(m_tagged).find("[READ-ONLY]") != std::string::npos;
    return ok;
}

bool SVIMAP::createMailbox(const std::string &title, const Mailbox *parent, char separator, std::string &name) noexcept
{
    std::string clean { title };

    if (separator)
        std::replace(clean.begin(), clean.end(), separator, '-');

    name = (parent && separator ? parent->name + separator : std::string()) + EncodeName(clean);

    // Servers with everything in the Inbox: it's made there
    if (!command("CREATE " + Quote(name)))
    {
        if (parent || !separator || !isOpen())
            return false;

        const SVMailError error { m_error };
        name = std::string("INBOX") + separator + EncodeName(clean);

        if (!command("CREATE " + Quote(name)))
        {
            m_error = error;
            return false;
        }
    }

    command("SUBSCRIBE " + Quote(name)); // Others only show these
    m_error = {};
    return true;
}

bool SVIMAP::renameMailbox(const Mailbox &mailbox, const std::string &title, std::string &name) noexcept
{
    std::string clean { title };

    if (mailbox.separator)
        std::replace(clean.begin(), clean.end(), mailbox.separator, '-');

    name = (mailbox.parent.empty() ? std::string() : mailbox.parent + mailbox.separator) + EncodeName(clean);

    if (!command("RENAME " + Quote(mailbox.name) + " " + Quote(name)))
        return false;

    command("UNSUBSCRIBE " + Quote(mailbox.name));
    command("SUBSCRIBE " + Quote(name));
    m_error = {};
    return true;
}

bool SVIMAP::deleteMailbox(const std::string &name) noexcept
{
    if (!command("DELETE " + Quote(name)))
        return false;

    command("UNSUBSCRIBE " + Quote(name));
    m_error = {};
    return true;
}

/* ----------------------------------------- Messages ----------------------------------------- */

bool SVIMAP::search(const std::string &query, std::vector<UInt32> &uids) noexcept
{
    uids.clear();
    const bool ok { command("UID SEARCH " + query, [&uids](const std::vector<Value> &r){
        if (!r.empty() && r[0].is("SEARCH"))
            for (size_t i = 1; i < r.size(); i++)
                if (r[i].kind == Value::Atom)
                    uids.push_back(UInt32(r[i].number()));
    }) };

    std::sort(uids.begin(), uids.end());
    return ok;
}

/// Calls @p fn with each item of a FETCH ("UID", "FLAGS", "BODY[]"...) and its value.
template <typename F>
static bool ForEachItem(const std::vector<SVIMAP::Value> &r, F fn) noexcept
{
    if (r.size() < 3 || !r[1].is("FETCH") || r[2].kind != SVIMAP::Value::List)
        return false;

    for (size_t i = 0; i + 1 < r[2].items.size(); i += 2)
        fn(Upper(r[2].items[i].text), r[2].items[i + 1]);

    return true;
}

static std::vector<std::string> FlagsOf(const SVIMAP::Value &list) noexcept
{
    std::vector<std::string> flags;

    for (const auto &flag : list.items)
        flags.push_back(flag.text);

    return flags;
}

bool SVIMAP::fetchFlags(const std::string &uids, const std::function<void(UInt32, std::vector<std::string>)> &fn) noexcept
{
    return command("UID FETCH " + uids + " (UID FLAGS)", [&fn](const std::vector<Value> &r){
        UInt32 uid { 0 };
        const Value *flags {};

        ForEachItem(r, [&](const std::string &item, const Value &value){
            if (item == "UID")
                uid = UInt32(value.number());
            else if (item == "FLAGS")
                flags = &value;
        });

        if (uid && flags)
            fn(uid, FlagsOf(*flags));
    });
}

/// A body structure has an attachment: a part said to be one, or a file that isn't shown.
static bool HasAttachments(const SVIMAP::Value &body) noexcept
{
    if (body.kind != SVIMAP::Value::List || body.items.empty())
        return false;

    // Several parts: each a list, then their kind
    if (body.items[0].kind == SVIMAP::Value::List)
    {
        for (const auto &part : body.items)
            if (part.kind != SVIMAP::Value::List)
                break;
            else if (HasAttachments(part))
                return true;
        return false;
    }

    for (const auto &item : body.items)
        if (item.kind == SVIMAP::Value::List && !item.items.empty() && strcasecmp(item.items[0].text.c_str(), "attachment") == 0)
            return true;

    const std::string type { Upper(body.items[0].text) };
    return type != "TEXT" && type != "IMAGE" && type != "MULTIPART" && body.items.size() > 1 &&
           Upper(body.items[1].text) != "PGP-SIGNATURE" && Upper(body.items[1].text) != "PKCS7-SIGNATURE";
}

bool SVIMAP::fetchMessages(const std::string &uids, const std::string &fields, size_t textSize, std::vector<Message> &messages) noexcept
{
    messages.clear();
    return command("UID FETCH " + uids + " (UID FLAGS RFC822.SIZE INTERNALDATE BODYSTRUCTURE BODY.PEEK[HEADER.FIELDS (" + fields + ")]" +
                   (textSize ? " BODY.PEEK[TEXT]<0." + std::to_string(textSize) + ">" : "") + ")", [&messages](const std::vector<Value> &r){
        Message m;
        bool header { false };

        ForEachItem(r, [&](const std::string &item, const Value &value){
            if (item == "UID")
                m.uid = UInt32(value.number());
            else if (item == "FLAGS")
                m.flags = FlagsOf(value);
            else if (item == "RFC822.SIZE")
                m.size = UInt32(value.number());
            else if (item == "INTERNALDATE")
                m.received = Trim(value.text);
            else if (item == "BODYSTRUCTURE")
                m.attachments = HasAttachments(value);
            else if (item.starts_with("BODY[HEADER"))
            {
                m.header = value.text;
                header = true;
            }
            else if (item.starts_with("BODY[TEXT]"))
                m.text = value.text;
        });

        // Others are flags that changed meanwhile
        if (m.uid && header)
            messages.push_back(std::move(m));
    });
}

bool SVIMAP::fetchMessage(UInt32 uid, std::string &source) noexcept
{
    bool found { false };
    const bool ok { command("UID FETCH " + std::to_string(uid) + " (UID BODY.PEEK[])", [&](const std::vector<Value> &r){
        ForEachItem(r, [&](const std::string &item, const Value &value){
            if (item == "BODY[]")
            {
                source = value.text;
                found = true;
            }
        });
    }) };

    if (ok && !found)
    {
        m_error = { SVMailError::Kind::Refused, "The message isn’t in the server anymore.", {} };
        return false;
    }

    return ok;
}

bool SVIMAP::store(const std::string &uids, bool add, const std::string &flags) noexcept
{
    return command("UID STORE " + uids + (add ? " +" : " -") + "FLAGS.SILENT (" + flags + ")");
}

bool SVIMAP::move(const std::string &uids, const std::string &mailbox, Moved &moved) noexcept
{
    moved.clear();
    const bool direct { has("MOVE") };

    if (!command(std::string("UID ") + (direct ? "MOVE " : "COPY ") + uids + " " + Quote(mailbox)))
        return false;

    // [COPYUID validity from to], in the answer or before it
    m_texts.push_back(m_tagged);

    for (const std::string &text : m_texts)
        if (const auto at { Upper(text).find("[COPYUID ") }; at != std::string::npos)
        {
            std::vector<Value> code;
            size_t i { 0 };
            ParseValues(text.substr(at + 9, text.find(']', at) - at - 9), i, code, 0);

            if (code.size() < 3)
                continue;

            const auto from { Uids(code[1].text) }, to { Uids(code[2].text) };

            for (size_t k = 0; k < from.size() && k < to.size(); k++)
                moved.emplace_back(from[k], to[k]);
        }

    return direct || erase(uids);
}

bool SVIMAP::erase(const std::string &uids) noexcept
{
    return store(uids, true, "\\Deleted") && command(has("UIDPLUS") ? "UID EXPUNGE " + uids : "EXPUNGE");
}

bool SVIMAP::append(const std::string &mailbox, const std::string &flags, const std::string &source, UInt32 &uid) noexcept
{
    uid = 0;

    if (!command("APPEND " + Quote(mailbox) + " (" + flags + ") {" + std::to_string(source.size()) + "}", {}, &source))
        return false;

    // [APPENDUID validity uid]
    if (const auto at { Upper(m_tagged).find("[APPENDUID ") }; at != std::string::npos)
        if (const auto space { m_tagged.find(' ', at + 11) }; space != std::string::npos)
            uid = UInt32(strtoul(m_tagged.c_str() + space + 1, nullptr, 10));

    return true;
}

SVIMAP::Idle SVIMAP::idle(int ms, int wakeFd) noexcept
{
    m_error = {};
    const std::string tag { "C" + std::to_string(++m_tag) };
    std::string raw;

    if (!m_connection->send(tag + " IDLE\r\n"))
        return failed(), Idle::Failed;

    Idle result { Idle::Timeout };
    bool idling { false };
    const auto read { [&]{
        if (!readResponse(raw))
            return false;

        if (raw.starts_with("+"))
            idling = true;
        else if (raw.starts_with("* "))
        {
            const std::string upper { Upper(raw.substr(0, 60)) };

            if (upper.starts_with("* BYE"))
            {
                m_connection->fail(SVMailError::Kind::Network, "The server closed the connection.");
                return failed();
            }

            if (upper.find(" EXISTS") != std::string::npos || upper.find(" EXPUNGE") != std::string::npos || upper.find(" FETCH ") != std::string::npos)
                result = Idle::Changed;
        }
        return true;
    } };

    while (!idling)
    {
        if (!read())
            return Idle::Failed;

        if (raw.starts_with(tag + " "))
        {
            m_error = { SVMailError::Kind::Refused, "The server can’t tell when mail arrives.", raw };
            return Idle::Failed;
        }
    }

    while (result == Idle::Timeout)
    {
        const auto w { m_connection->wait(ms, wakeFd) };

        if (w == SVMailConnection::Wait::Failed)
            return m_connection->error ? void() : void(m_connection->fail(SVMailError::Kind::Network, "The connection to the server was lost.")), failed(), Idle::Failed;

        if (w == SVMailConnection::Wait::Woken)
            result = Idle::Woken;
        else if (w == SVMailConnection::Wait::Timeout)
            break;
        else if (!read())
            return Idle::Failed;
    }

    const Idle was { result };

    if (!m_connection->send("DONE\r\n"))
        return failed(), Idle::Failed;

    do
        if (!read())
            return Idle::Failed;
    while (!raw.starts_with(tag + " "));

    return was == Idle::Woken ? was : result;
}
