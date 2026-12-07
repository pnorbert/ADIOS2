/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FileGlobus.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <regex>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "adios2/core/ADIOS.h"
#include "adios2/helper/adiosSystem.h"

namespace adios2
{
namespace transport
{
namespace
{

struct Response
{
    char *buffer;
    size_t remaining;
    std::string contentRange;
};

bool IsUnreserved(const unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '_' || c == '.' || c == '~';
}

std::string EncodeCollectionPath(const std::string &name)
{
    std::string encoded;
    size_t offset = 0;
    while (offset < name.size())
    {
        const auto slash = name.find('/', offset);
        const auto segment =
            name.substr(offset, slash == std::string::npos ? slash : slash - offset);
        if (segment == "." || segment == ".." || segment.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid Globus collection path segment");
        if (!segment.empty())
        {
            encoded += '/';
            for (const unsigned char c : segment)
            {
                if (IsUnreserved(c))
                    encoded += static_cast<char>(c);
                else
                {
                    constexpr char hex[] = "0123456789ABCDEF";
                    encoded += '%';
                    encoded += hex[c >> 4];
                    encoded += hex[c & 15];
                }
            }
        }
        if (slash == std::string::npos)
            break;
        offset = slash + 1;
    }
    if (encoded.empty())
        throw std::invalid_argument("Globus requires a collection object path");
    return encoded;
}

size_t StoreBody(char *data, size_t size, size_t count, void *context)
{
    auto &response = *static_cast<Response *>(context);
    const auto bytes = size * count;
    if (bytes > response.remaining)
        return 0;
    std::memcpy(response.buffer, data, bytes);
    response.buffer += bytes;
    response.remaining -= bytes;
    return bytes;
}

size_t StoreHeader(char *data, size_t size, size_t count, void *context) noexcept
{
    auto &response = *static_cast<Response *>(context);
    const auto bytes = size * count;
    const std::string_view header(data, bytes);
    constexpr std::string_view name = "content-range:";
    if (header.substr(0, 5) == "HTTP/")
        response.contentRange.clear();
    else if (header.size() >= name.size() &&
             std::equal(name.begin(), name.end(), header.begin(), [](char lower, char input) {
                 return lower == input ||
                        (lower >= 'a' && lower <= 'z' && input == lower - 'a' + 'A');
             }))
    {
        const auto first = header.find_first_not_of(" \t", name.size());
        const auto last = header.find_last_not_of(" \t\r\n");
        try
        {
            if (first != std::string_view::npos && first <= last)
                response.contentRange.assign(header.substr(first, last - first + 1));
        }
        catch (...)
        {
            return 0;
        }
    }
    return bytes;
}

bool MatchesRange(const std::string &value, size_t start, size_t end)
{
    const auto expected = "bytes " + std::to_string(start) + "-" + std::to_string(end) + "/";
    if (value.compare(0, expected.size(), expected) != 0)
        return false;
    const std::string_view total(value.data() + expected.size(), value.size() - expected.size());
    if (total == "*")
        return true;
    size_t length = 0;
    const auto parsed = std::from_chars(total.data(), total.data() + total.size(), length);
    return parsed.ec == std::errc{} && parsed.ptr == total.data() + total.size() && length > end;
}

} // end anonymous namespace

FileGlobus::FileGlobus(helper::Comm const &comm) : Transport("File", "Globus", comm) {}

[[noreturn]] void FileGlobus::Fail(const std::string &reason) const
{
    throw std::ios_base::failure("Globus collection " + m_Collection + ": " + reason);
}

void FileGlobus::SetParameters(const Params &parameters)
{
    const auto it = parameters.find("collection_uuid");
    static const std::regex uuid("[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}");
    if (it == parameters.end() || !std::regex_match(it->second, uuid))
        throw std::invalid_argument("Globus transport requires a canonical collection_uuid");
    m_Collection = it->second;
}

FileGlobus::Credential FileGlobus::LoadCredential() const
{
    std::string directory;
    if (!helper::GetEnv("ADIOS2_GLOBUS_RUNTIME_DIR", directory) || directory.empty())
    {
        if (!helper::GetEnv("HOME", directory) || directory.empty())
            Fail("set ADIOS2_GLOBUS_RUNTIME_DIR to your private Globus credential directory");
        directory += "/.config/hpc-campaign/globus";
    }
    const int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir == -1)
    {
        if (errno == ENOENT)
            return {};
        Fail("cannot open the private Globus credential directory");
    }
    struct stat info
    {
    };
    const bool privateDir =
        fstat(dir, &info) == 0 && info.st_uid == geteuid() && !(info.st_mode & 077);
    const auto filename = m_Collection + ".json";
    const int fd =
        privateDir ? openat(dir, filename.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)
                   : -1;
    const int openError = errno;
    close(dir);
    if (!privateDir)
        Fail("the Globus runtime directory must be owner-only");
    if (fd == -1)
    {
        if (openError == ENOENT)
            return {};
        Fail("cannot open the Globus credential record");
    }

    std::unique_ptr<FILE, decltype(&fclose)> record(fdopen(fd, "r"), fclose);
    if (!record)
    {
        close(fd);
        Fail("cannot read the HTTPS runtime record");
    }
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() ||
        (info.st_mode & 077) || info.st_size > 65536)
        Fail("the HTTPS runtime record must be a private regular file");

    std::string contents(static_cast<size_t>(info.st_size), '\0');
    if (std::fread(contents.data(), 1, contents.size(), record.get()) != contents.size())
        Fail("cannot read the HTTPS runtime record");
    Credential credential;
    try
    {
        const auto json = nlohmann::json::parse(contents);
        credential.origin = json.at("origin").get<std::string>();
        credential.token = json.value("access_token", std::string{});
        credential.expiresAt = json.value("expires_at", int64_t{});
    }
    catch (const nlohmann::json::exception &)
    {
        Fail("invalid HTTPS runtime record");
    }

    static const std::regex bearer("[a-zA-Z0-9._~+/-]+=*");
    if (!credential.token.empty() && !std::regex_match(credential.token, bearer))
        Fail("invalid Globus bearer token");
    return credential;
}

void FileGlobus::Open(const std::string &name, Mode mode, bool, bool)
{
    if (mode != Mode::Read && mode != Mode::ReadRandomAccess)
        Fail("the transport is read-only");
    Close();
    m_Name = name;
    m_OpenMode = mode;
    const auto &hosts = core::ADIOS::GetHostOptions();
    const auto host = hosts.find(m_Collection);
    if (host == hosts.end())
        Fail("missing collection UUID in ~/.config/hpc-campaign/hosts.yaml");
    const auto config =
        std::find_if(host->second.begin(), host->second.end(), [](const HostConfig &option) {
            return option.protocol == HostAccessProtocol::HTTPS;
        });
    if (config == host->second.end())
        Fail("missing HTTPS access option in ~/.config/hpc-campaign/hosts.yaml");
    auto endpoint = config->endpoint;
    if (!endpoint.empty() && endpoint.back() == '/')
        endpoint.pop_back();
    static const std::regex origin("https://[a-zA-Z0-9.-]+(:[0-9]{1,5})?");
    if (!std::regex_match(endpoint, origin))
        Fail("invalid collection HTTPS origin in hosts.yaml");
    m_CaFile = config->caFile;
    m_Credential = LoadCredential();
    if (!m_Credential.token.empty() && m_Credential.origin != endpoint)
        Fail("stored token belongs to another HTTPS origin; run hpc_campaign globus login " +
             m_Collection);
    m_Url = endpoint + EncodeCollectionPath(name);
    // Keep libcurl initialized for other transports through process shutdown.
    static const CURLcode initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK)
        Fail("could not initialize libcurl");
    m_Handle.reset(curl_easy_init());
    if (!m_Handle)
        Fail("could not allocate an HTTPS connection");
    m_IsOpen = true;
}

void FileGlobus::Request(char *buffer, size_t size, size_t start)
{
    if (!m_IsOpen)
        Fail("HTTPS object is closed");
    if (!m_Credential.token.empty() && m_Credential.expiresAt <= std::time(nullptr))
        Fail("HTTPS token expired; run hpc_campaign globus login " + m_Collection);

    auto *curl = m_Handle.get();
    curl_easy_reset(curl);
    const bool head = buffer == nullptr;
    const auto end = head ? 0 : start + size - 1;
    Response response{buffer, size, {}};
    const auto range = head ? std::string{} : std::to_string(start) + "-" + std::to_string(end);
    const auto set = [this, curl](CURLoption option, auto value) {
        if (curl_easy_setopt(curl, option, value) != CURLE_OK)
            Fail("could not configure an HTTPS request");
    };
    set(CURLOPT_URL, m_Url.c_str());
    set(CURLOPT_FOLLOWLOCATION, 0L);
    set(CURLOPT_SSL_VERIFYPEER, 1L);
    set(CURLOPT_SSL_VERIFYHOST, 2L);
    std::string caFile = m_CaFile;
    if (caFile.empty())
        helper::GetEnv("SSL_CERT_FILE", caFile);
    if (!caFile.empty())
        set(CURLOPT_CAINFO, caFile.c_str());
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_CONNECTTIMEOUT, 15L);
    set(CURLOPT_TIMEOUT, 120L);
    set(CURLOPT_NOBODY, head ? 1L : 0L);
    set(CURLOPT_WRITEFUNCTION, StoreBody);
    set(CURLOPT_WRITEDATA, &response);
    set(CURLOPT_HEADERFUNCTION, StoreHeader);
    set(CURLOPT_HEADERDATA, &response);
    if (!m_Credential.token.empty())
    {
        set(CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_BEARER));
        set(CURLOPT_XOAUTH2_BEARER, m_Credential.token.c_str());
    }
    if (!head)
        set(CURLOPT_RANGE, range.c_str());

    const auto result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (status >= 300 && status < 400)
        Fail("HTTPS redirected the request; check collection access and log in if required");
    if (status == 401)
        Fail("HTTPS authentication required or expired; run hpc_campaign globus login " +
             m_Collection);
    if (status == 403)
        Fail("HTTPS access denied for the requested object");
    if (!head && status == 200)
        Fail("HTTPS endpoint ignored the byte range request");
    if (status && status != (head ? 200 : 206))
        Fail("HTTPS request failed with HTTP " + std::to_string(status));
    if (result != CURLE_OK)
        Fail(std::string("HTTPS request failed: ") + curl_easy_strerror(result));

    if (!head)
    {
        if (response.remaining != 0 || !MatchesRange(response.contentRange, start, end))
            Fail("HTTPS response did not match the requested byte range");
        return;
    }
    curl_off_t length = -1;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    if (length < 0 || static_cast<uintmax_t>(length) > MaxSizeT)
        Fail("HTTPS object size is unavailable");
    m_Size = static_cast<size_t>(length);
}

void FileGlobus::Read(char *buffer, size_t size, size_t start)
{
    if (size == 0)
        return;
    if (start == MaxSizeT)
        start = m_Position;
    if (size > MaxSizeT - start)
        Fail("byte range overflows the object offset");
    Request(buffer, size, start);
    m_Position = start + size;
}

size_t FileGlobus::GetSize()
{
    if (!m_Size)
        Request(nullptr, 0, 0);
    return *m_Size;
}

void FileGlobus::Close()
{
    m_Handle.reset();
    m_Credential = {};
    m_Size.reset();
    m_Position = 0;
    m_IsOpen = false;
}

void FileGlobus::SeekToEnd() { m_Position = GetSize(); }
void FileGlobus::SeekToBegin() { m_Position = 0; }
void FileGlobus::Seek(size_t start) { m_Position = start == MaxSizeT ? GetSize() : start; }
size_t FileGlobus::CurrentPos() { return m_Position; }
void FileGlobus::Write(const char *, size_t, size_t) { Fail("the transport is read-only"); }
void FileGlobus::Delete() { Fail("the transport is read-only"); }
void FileGlobus::Truncate(size_t) { Fail("the transport is read-only"); }
void FileGlobus::MkDir(const std::string &) { Fail("the transport is read-only"); }

} // end namespace transport
} // end namespace adios2
