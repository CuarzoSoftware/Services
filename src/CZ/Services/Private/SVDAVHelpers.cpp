#include <CZ/Services/Private/SVDAVHelpers.h>
#include <arpa/nameser.h>
#include <netinet/in.h>
#include <resolv.h>
#include <algorithm>
#include <cstring>

namespace CZ::SVDAVHelpers
{

std::string Trim(std::string_view s) noexcept
{
    const auto b { s.find_first_not_of(" \t\r\n") };

    if (b == std::string_view::npos)
        return {};

    return std::string(s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1));
}

std::string Lower(std::string s) noexcept
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return std::tolower(c); });
    return s;
}

bool StartsWith(std::string_view s, std::string_view prefix) noexcept
{
    return s.substr(0, prefix.size()) == prefix;
}

std::string UrlPart(const std::string &url, CURLUPart part) noexcept
{
    CURLU *h { curl_url() };
    std::string result;
    char *value {};

    if (h && curl_url_set(h, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK &&
        curl_url_get(h, part, &value, 0) == CURLUE_OK && value)
        result = value;

    curl_free(value);
    curl_url_cleanup(h);
    return result;
}

std::string Origin(const std::string &url) noexcept
{
    const std::string scheme { UrlPart(url, CURLUPART_SCHEME) }, host { UrlPart(url, CURLUPART_HOST) };

    if (scheme.empty() || host.empty())
        return {};

    const std::string port { UrlPart(url, CURLUPART_PORT) };
    return scheme + "://" + host + (port.empty() ? "" : ":" + port);
}

std::string WithoutCredentials(const std::string &url) noexcept
{
    CURLU *h { curl_url() };
    std::string result { url };
    char *value {};

    if (h && curl_url_set(h, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK)
    {
        curl_url_set(h, CURLUPART_USER, nullptr, 0);
        curl_url_set(h, CURLUPART_PASSWORD, nullptr, 0);

        if (curl_url_get(h, CURLUPART_URL, &value, 0) == CURLUE_OK && value)
            result = value;
    }

    curl_free(value);
    curl_url_cleanup(h);
    return result;
}

std::string UrlDecode(const std::string &s) noexcept
{
    int len {};
    char *decoded { curl_easy_unescape(nullptr, s.c_str(), int(s.size()), &len) };

    if (!decoded)
        return s;

    std::string result(decoded, size_t(len));
    curl_free(decoded);
    return result;
}

/* ------------------------------------------- XML -------------------------------------------- */

bool Is(const xmlNode *n, const char *ns, const char *name) noexcept
{
    return n && n->type == XML_ELEMENT_NODE && n->ns && n->ns->href &&
           std::strcmp(reinterpret_cast<const char*>(n->ns->href), ns) == 0 &&
           std::strcmp(reinterpret_cast<const char*>(n->name), name) == 0;
}

xmlNode *Child(const xmlNode *n, const char *ns, const char *name) noexcept
{
    if (!n)
        return nullptr;

    for (xmlNode *c { n->children }; c; c = c->next)
        if (Is(c, ns, name))
            return c;

    return nullptr;
}

std::string Text(const xmlNode *n) noexcept
{
    if (!n)
        return {};

    xmlChar *content { xmlNodeGetContent(n) };
    std::string s { content ? Trim(reinterpret_cast<const char*>(content)) : std::string() };
    xmlFree(content);
    return s;
}

std::string Href(const xmlNode *n) noexcept
{
    return Text(Child(n, NsDAV, "href"));
}

bool ForEachResponse(const std::string &body,
                            const std::function<void(const std::string &href, const std::vector<xmlNode*> &props)> &fn) noexcept
{
    // No network access nor entity expansion (untrusted input)
    xmlDoc *doc { xmlReadMemory(body.data(), int(body.size()), "response.xml", nullptr,
                                XML_PARSE_NONET | XML_PARSE_NOBLANKS | XML_PARSE_NOERROR | XML_PARSE_NOWARNING) };

    if (!doc)
        return false;

    const xmlNode *root { xmlDocGetRootElement(doc) };

    if (!Is(root, NsDAV, "multistatus"))
    {
        xmlFreeDoc(doc);
        return false;
    }

    for (xmlNode *r { root->children }; r; r = r->next)
    {
        if (!Is(r, NsDAV, "response"))
            continue;

        std::vector<xmlNode*> props;

        for (xmlNode *ps { r->children }; ps; ps = ps->next)
        {
            if (!Is(ps, NsDAV, "propstat"))
                continue;

            // "HTTP/1.1 200 OK"
            const std::string status { Text(Child(ps, NsDAV, "status")) };

            if (status.find(" 200") == std::string::npos)
                continue;

            if (xmlNode *prop { Child(ps, NsDAV, "prop") })
                props.push_back(prop);
        }

        fn(Href(r), props);
    }

    xmlFreeDoc(doc);
    return true;
}

xmlNode *Prop(const std::vector<xmlNode*> &props, const char *ns, const char *name) noexcept
{
    for (xmlNode *p : props)
        if (xmlNode *c { Child(p, ns, name) })
            return c;

    return nullptr;
}

/* ------------------------------------------- DNS -------------------------------------------- */

std::vector<std::pair<std::string, UInt16>> LookupServers(const std::string &name) noexcept
{
    struct Record { UInt16 priority, weight, port; std::string target; };
    std::vector<Record> records;
    unsigned char answer[4096];
    const int len { res_query(name.c_str(), ns_c_in, ns_t_srv, answer, sizeof(answer)) };

    ns_msg msg;

    if (len <= 0 || ns_initparse(answer, std::min<int>(len, sizeof(answer)), &msg) < 0)
        return {};

    for (int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
    {
        ns_rr rr;

        if (ns_parserr(&msg, ns_s_an, i, &rr) < 0 || ns_rr_type(rr) != ns_t_srv || ns_rr_rdlen(rr) < 7)
            continue;

        const unsigned char *rdata { ns_rr_rdata(rr) };
        char target[NS_MAXDNAME];

        if (dn_expand(ns_msg_base(msg), ns_msg_end(msg), rdata + 6, target, sizeof(target)) < 0)
            continue;

        // "." : the service isn't offered
        if (target[0] == '\0' || std::strcmp(target, ".") == 0)
            continue;

        records.push_back({ UInt16(ns_get16(rdata)), UInt16(ns_get16(rdata + 2)), UInt16(ns_get16(rdata + 4)), target });
    }

    std::stable_sort(records.begin(), records.end(), [](const Record &a, const Record &b){
        return a.priority < b.priority || (a.priority == b.priority && a.weight > b.weight);
    });

    std::vector<std::pair<std::string, UInt16>> servers;

    for (const auto &r : records)
        servers.emplace_back(r.target, r.port);

    return servers;
}

std::vector<std::string> LookupMX(const std::string &domain) noexcept
{
    std::vector<std::pair<UInt16, std::string>> records;
    unsigned char answer[4096];
    const int len { res_query(domain.c_str(), ns_c_in, ns_t_mx, answer, sizeof(answer)) };

    ns_msg msg;

    if (len <= 0 || ns_initparse(answer, std::min<int>(len, sizeof(answer)), &msg) < 0)
        return {};

    for (int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
    {
        ns_rr rr;
        char target[NS_MAXDNAME];

        if (ns_parserr(&msg, ns_s_an, i, &rr) == 0 && ns_rr_type(rr) == ns_t_mx && ns_rr_rdlen(rr) >= 3 &&
            dn_expand(ns_msg_base(msg), ns_msg_end(msg), ns_rr_rdata(rr) + 2, target, sizeof(target)) >= 0 && target[0] != '\0')
            records.emplace_back(ns_get16(ns_rr_rdata(rr)), Lower(target));
    }

    std::stable_sort(records.begin(), records.end(), [](const auto &a, const auto &b){ return a.first < b.first; });
    std::vector<std::string> servers;

    for (const auto &[priority, target] : records)
        servers.push_back(target);

    return servers;
}

std::vector<std::string> LookupSRV(const std::string &domain) noexcept
{
    std::vector<std::string> urls;

    for (const auto &[target, port] : LookupServers("_caldavs._tcp." + domain))
        urls.emplace_back("https://" + target + (port == 443 ? "" : ":" + std::to_string(port)));

    return urls;
}

std::string LastPart(const std::string &url) noexcept
{
    std::string path { UrlPart(url, CURLUPART_PATH) };

    while (!path.empty() && path.back() == '/')
        path.pop_back();

    return UrlDecode(path.substr(path.find_last_of('/') + 1));
}

bool ReadOnly(const std::vector<xmlNode*> &props) noexcept
{
    const xmlNode *privileges { Prop(props, NsDAV, "current-user-privilege-set") };

    if (!privileges)
        return false;

    // Without any of these
    for (xmlNode *p { privileges->children }; p; p = p->next)
        if (Is(p, NsDAV, "privilege") && (Child(p, NsDAV, "write") || Child(p, NsDAV, "write-content") || Child(p, NsDAV, "all")))
            return false;

    return true;
}

std::string ErrorOf(const SVDAV::Response &r) noexcept
{
    return !r.error.empty() ? r.error : "The server answered " + std::to_string(r.status);
}

std::string XmlEscape(const std::string &s) noexcept
{
    std::string out;

    for (char c : s)
    {
        switch (c)
        {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }

    return out;
}

}
