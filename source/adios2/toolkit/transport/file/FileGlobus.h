/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADIOS2_TOOLKIT_TRANSPORT_FILE_FILEGLOBUS_H_
#define ADIOS2_TOOLKIT_TRANSPORT_FILE_FILEGLOBUS_H_

#include <curl/curl.h>
#include <memory>
#include <optional>

#include "adios2/toolkit/transport/Transport.h"

namespace adios2
{
namespace transport
{

class FileGlobus : public Transport
{
public:
    explicit FileGlobus(helper::Comm const &comm);
    void SetParameters(const Params &parameters) override;
    void Open(const std::string &name, Mode mode, bool async, bool directio) override;
    void Read(char *buffer, size_t size, size_t start) override;
    size_t GetSize() override;
    void Close() override;
    void SeekToEnd() override;
    void SeekToBegin() override;
    void Seek(size_t start) override;
    size_t CurrentPos() override;
    void Write(const char *, size_t, size_t) override;
    void Delete() override;
    void Truncate(size_t) override;
    void MkDir(const std::string &) override;

private:
    struct Credential
    {
        std::string origin;
        std::string token;
        int64_t expiresAt = 0;
    };
    using CurlHandle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

    Credential LoadCredential() const;
    void Request(char *buffer, size_t size, size_t start);
    [[noreturn]] void Fail(const std::string &reason) const;

    CurlHandle m_Handle{nullptr, curl_easy_cleanup};
    std::string m_Collection;
    std::string m_Url;
    std::string m_CaFile;
    Credential m_Credential;
    std::optional<size_t> m_Size;
    size_t m_Position = 0;
};

} // end namespace transport
} // end namespace adios2

#endif
