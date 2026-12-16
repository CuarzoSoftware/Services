#include <CZ/Services/SVSMTP.h>
#include <CZ/Services/Private/SVDAVHelpers.h>
#include <CZ/Services/Private/SVMailConnection.h>
#include <curl/curl.h>
#include <algorithm>
#include <cstring>

using namespace CZ;

SVMailError SVSMTP::Check(const SVMailServer &server, const std::string &password, const std::atomic<bool> *cancel) noexcept
{
    SVMailConnection connection;
    connection.cancel = cancel;
    connection.open("smtp", server, password);
    return connection.error;
}

SVMailError SVSMTP::Send(const SVMailServer &server, const std::string &password, const std::string &from,
                         const std::vector<std::string> &to, const std::string &source, const std::atomic<bool> *cancel) noexcept
{
    SVMailConnection connection;
    connection.cancel = cancel;
    CURL *curl { static_cast<CURL*>(connection.prepare("smtp", server, password)) };

    if (!curl)
        return connection.error;

    curl_slist *recipients {};

    for (const std::string &address : to)
        recipients = curl_slist_append(recipients, ("<" + address + ">").c_str());

    struct Upload { const std::string &data; size_t pos; } upload { source, 0 };
    char details[CURL_ERROR_SIZE] {};
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 0L);
    curl_easy_setopt(curl, CURLOPT_MAIL_FROM, ("<" + from + ">").c_str());
    curl_easy_setopt(curl, CURLOPT_MAIL_RCPT, recipients);
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, curl_off_t(source.size()));
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, details);

    // Slow is fine, stuck isn't
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 120L);
    curl_easy_setopt(curl, CURLOPT_READDATA, &upload);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, +[](char *out, size_t size, size_t count, void *data) -> size_t {
        auto &u { *static_cast<Upload*>(data) };
        const size_t n { std::min(size * count, u.data.size() - u.pos) };
        std::memcpy(out, u.data.data() + u.pos, n);
        u.pos += n;
        return n;
    });

    const CURLcode code { curl_easy_perform(curl) };
    long answer { 0 };
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &answer);
    curl_slist_free_all(recipients);

    if (code == CURLE_OK)
        return {};

    SVMailError error { SVMailConnection::ErrorOf(code, server, connection.answer(), details) };

    // It said no (5xx: for good; 4xx: not now)
    if (error.kind == SVMailError::Kind::Network && answer >= 400 && (code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR || code == CURLE_WEIRD_SERVER_REPLY || code == CURLE_REMOTE_ACCESS_DENIED || code == CURLE_UPLOAD_FAILED || code == CURLE_QUOTE_ERROR))
    {
        error.kind = answer >= 500 ? SVMailError::Kind::Refused : SVMailError::Kind::Network;
        error.message = "The server “" + server.host + "” didn’t accept the message: " + connection.answer();
    }

    return error;
}
