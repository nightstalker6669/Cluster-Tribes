#include "transport.hpp"
#include <windows.h>
#include <winhttp.h>

using Json = nlohmann::json;

namespace {
struct HttpHandle {
    HINTERNET handle{};
    ~HttpHandle() { if (handle) WinHttpCloseHandle(handle); }
};

std::wstring Wide(const std::string& str)
{
    return std::wstring(str.begin(), str.end());
}

}

std::pair<int, Json> Call(unsigned short service_port, const std::string& map_id, const std::string& token, const std::string& action, const Json& body)
{
    HttpHandle session{WinHttpOpen(L"ClusterTribes/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0)};
    if (!session.handle) return {0, {}};
    WinHttpSetTimeouts(session.handle, 2000, 2000, 3000, 3000);
    HttpHandle connection{WinHttpConnect(session.handle, L"127.0.0.1", service_port, 0)};
    if (!connection.handle) return {0, {}};
    const auto path = Wide("/v1/" + map_id + "/" + action);
    HttpHandle req{WinHttpOpenRequest(connection.handle, L"POST", path.c_str(), nullptr, nullptr, nullptr, 0)};
    if (!req.handle) return {0, {}};
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(req.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect)))
        return {0, {}};
    const auto headers = Wide("Content-Type: application/json\r\nAuthorization: Bearer " + token + "\r\n");
    auto content = body.dump();
    const auto bytes = static_cast<DWORD>(content.size());
    if (!WinHttpSendRequest(req.handle, headers.c_str(), static_cast<DWORD>(headers.size()),
                            content.data(), bytes, bytes, 0) ||
        !WinHttpReceiveResponse(req.handle, nullptr)) return {0, {}};
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(req.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) return {0, {}};
    std::string response;
    char buffer[8192];
    DWORD read = 0;
    do {
        if (!WinHttpReadData(req.handle, buffer, sizeof(buffer), &read)) return {0, {}};
        response.append(buffer, read);
        if (response.size() > 8'000'000) return {0, {}};
    } while (read);
    return {static_cast<int>(status), Json::parse(response)};
}

