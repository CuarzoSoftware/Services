#include <CZ/Services/SVDAV.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <mutex>

using namespace CZ;
using namespace CZ::SVDAVHelpers;

static constexpr size_t MaxBody      { 64 * 1024 * 1024 };
static constexpr int    MaxRedirects { 5 };

SVDAV::SVDAV(const std::string &username, const std::string &password) noexcept :
    m_username(username),
    m_password(password)
{
    static std::once_flag init;
    std::call_once(init, []{ curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::string SVDAV::Resolve(const std::string &base, const std::string &href) noexcept
{
    if (href.empty())
        return base;

    CURLU *h { curl_url() };
    std::string result;
    char *value {};

    // Setting a relative URL on a handle that holds one resolves it
    if (h && curl_url_set(h, CURLUPART_URL, base.c_str(), 0) == CURLUE_OK &&
        curl_url_set(h, CURLUPART_URL, href.c_str(), 0) == CURLUE_OK &&
        curl_url_get(h, CURLUPART_URL, &value, 0) == CURLUE_OK && value)
        result = value;

    curl_free(value);
    curl_url_cleanup(h);
    return result.empty() ? href : result;
}

namespace
{
    struct Transfer
    {
        std::string body, etag;
        const std::atomic<bool> *cancel {};
        bool tooBig { false };
    };
}

static size_t WriteBody(char *data, size_t size, size_t count, void *user) noexcept
{
    auto *t { static_cast<Transfer*>(user) };
    const size_t n { size * count };

    if (t->body.size() + n > MaxBody)
    {
        t->tooBig = true;
        return 0;
    }

    t->body.append(data, n);
    return n;
}

static size_t WriteHeader(char *data, size_t size, size_t count, void *user) noexcept
{
    auto *t { static_cast<Transfer*>(user) };
    const std::string_view line { data, size * count };

    // A new response (e.g. after an authentication challenge): its headers only
    if (StartsWith(line, "HTTP/"))
        t->etag.clear();
    else if (line.size() > 5 && Lower(std::string(line.substr(0, 5))) == "etag:")
        t->etag = Trim(line.substr(5));

    return size * count;
}

static int Progress(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept
{
    const auto *t { static_cast<Transfer*>(user) };
    return t->cancel && t->cancel->load() ? 1 : 0;
}

SVDAV::Response SVDAV::request(const std::string &method, const std::string &url, const std::string &body,
                               const std::string &depth, const std::string &contentType,
                               const std::vector<std::string> &headers) noexcept
{
    Response res;
    std::string current { url };

    for (int redirects = 0; redirects <= MaxRedirects; redirects++)
    {
        if (cancelled())
        {
            res.error = "Cancelled";
            return res;
        }

        CURL *curl { curl_easy_init() };

        if (!curl)
        {
            res.error = "Couldn't start the request";
            return res;
        }

        Transfer t;
        t.cancel = m_cancel;

        curl_slist *list {};

        if (!depth.empty())
            list = curl_slist_append(list, ("Depth: " + depth).c_str());

        if (!body.empty() || !contentType.empty())
            list = curl_slist_append(list, ("Content-Type: " + (contentType.empty() ? std::string("application/xml; charset=utf-8") : contentType)).c_str());

        for (const auto &h : headers)
            list = curl_slist_append(list, h.c_str());

        // No "Expect: 100-continue" round trip
        list = curl_slist_append(list, "Expect:");

        curl_easy_setopt(curl, CURLOPT_URL, current.c_str());
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Cuarzo-Accounts/1.0");
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC | CURLAUTH_DIGEST);
        curl_easy_setopt(curl, CURLOPT_USERNAME, m_username.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, m_password.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteBody);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &t);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, WriteHeader);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &t);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, Progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &t);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

        if (!body.empty())
        {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(body.size()));
        }

        const CURLcode code { curl_easy_perform(curl) };
        long status {};
        char *redirect {};
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redirect);
        const std::string next { redirect ? WithoutCredentials(redirect) : "" };
        curl_easy_cleanup(curl);
        curl_slist_free_all(list);

        if (code != CURLE_OK)
        {
            res.error = code == CURLE_ABORTED_BY_CALLBACK ? "Cancelled" :
                        t.tooBig ? "The server's answer is too big" : curl_easy_strerror(code);
            return res;
        }

        // Followed with the same request (PROPFIND, REPORT...), never from HTTPS to plain HTTP
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && !next.empty())
        {
            if (Lower(UrlPart(current, CURLUPART_SCHEME)) == "https" && Lower(UrlPart(next, CURLUPART_SCHEME)) != "https")
            {
                res.error = "The server redirected to an insecure (HTTP) address";
                return res;
            }

            current = next;
            continue;
        }

        res.status = status;
        res.body = std::move(t.body);
        res.etag = std::move(t.etag);
        res.url = current;
        return res;
    }

    res.error = "Too many redirects";
    return res;
}
