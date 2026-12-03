#include "CodexUsageFetcher.h"

#include "JsonLite.h"
#include "Net.h"
#include "ProxyConfig.h"

#include <Windows.h>
#include <Shlwapi.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <regex>
#include <map>
#include <sstream>
#include <stdexcept>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "crypt32.lib")

namespace {

std::wstring Utf8ToWide(const std::string& input) {
    if (input.empty()) {
        return {};
    }

    const int size = MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);
    std::wstring output(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), output.data(), size);
    return output;
}

std::wstring FormatRadarToken(const std::string& token) {
    if (token == "gpt") {
        return L"GPT";
    }
    if (token == "glm") {
        return L"GLM";
    }
    if (token == "grok") {
        return L"Grok";
    }

    std::wstring wide = Utf8ToWide(token);
    if (!wide.empty() && wide[0] >= L'a' && wide[0] <= L'z') {
        wide[0] = static_cast<wchar_t>(wide[0] - (L'a' - L'A'));
    }
    return wide;
}

bool TokenLooksLikeVersion(const std::string& token) {
    for (char ch : token) {
        if (ch >= '0' && ch <= '9') {
            return true;
        }
    }
    return false;
}

std::wstring FormatRadarModelLabel(const std::string& model, const std::string& effort) {
    std::wstring result;
    size_t start = 0;
    while (start <= model.size()) {
        const size_t end = std::min(model.find('-', start), model.size());
        const std::string token = model.substr(start, end - start);
        if (!token.empty()) {
            const std::wstring part = FormatRadarToken(token);
            if (result.empty()) {
                result = part;
            } else if (TokenLooksLikeVersion(token)) {
                result += L'-';
                result += part;
            } else {
                result += L' ';
                result += part;
            }
        }
        if (end == model.size()) {
            break;
        }
        start = end + 1;
    }
    if (!effort.empty()) {
        if (!result.empty()) {
            result += L' ';
        }
        result += Utf8ToWide(effort);
    }
    return result;
}

std::string ExtractRadarFamilyKey(const std::string& model) {
    std::string lower = model;
    for (char& ch : lower) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    const size_t dash = lower.find('-');
    const std::string token = (dash == std::string::npos) ? lower : lower.substr(0, dash);
    return token.empty() ? lower : token;
}

bool FillModelIqScoreFromPoint(const jsonlite::Value& pointNode, ModelIqScore* score) {
    if (score == nullptr) {
        return false;
    }

    const jsonlite::Value* scoreNode = pointNode.Find("iq");
    if (scoreNode == nullptr) {
        return false;
    }
    const auto scoreValue = scoreNode->AsNumber();
    if (!scoreValue.has_value() || !std::isfinite(*scoreValue)) {
        return false;
    }

    score->score = *scoreValue;
    std::string modelUtf8;
    std::string effortUtf8;
    if (const jsonlite::Value* modelNode = pointNode.Find("model"); modelNode != nullptr) {
        if (auto model = modelNode->AsString(); model.has_value() && !model->empty()) {
            modelUtf8 = std::string(*model);
            score->model = Utf8ToWide(modelUtf8);
        }
    }
    if (const jsonlite::Value* effortNode = pointNode.Find("effort"); effortNode != nullptr) {
        if (auto effort = effortNode->AsString(); effort.has_value() && !effort->empty()) {
            effortUtf8 = std::string(*effort);
            score->effort = Utf8ToWide(effortUtf8);
        }
    }
    if (const jsonlite::Value* passedNode = pointNode.Find("passed"); passedNode != nullptr) {
        if (auto passed = passedNode->AsNumber(); passed.has_value()) {
            score->passed = static_cast<int>(*passed);
        }
    }
    const jsonlite::Value* totalNode = pointNode.Find("total");
    if (totalNode == nullptr) {
        totalNode = pointNode.Find("valid_tasks");
    }
    if (totalNode != nullptr) {
        if (auto total = totalNode->AsNumber(); total.has_value()) {
            score->tasks = static_cast<int>(*total);
        }
    }
    if (const jsonlite::Value* priceNode = pointNode.Find("average_price_usd");
        priceNode != nullptr && !priceNode->IsNull()) {
        if (auto price = priceNode->AsNumber(); price.has_value() && std::isfinite(*price)) {
            score->averagePriceUsd = *price;
            score->hasPrice = true;
        }
    }
    if (const jsonlite::Value* minutesNode = pointNode.Find("average_minutes");
        minutesNode != nullptr && !minutesNode->IsNull()) {
        if (auto minutes = minutesNode->AsNumber(); minutes.has_value() && std::isfinite(*minutes) && *minutes >= 0.0) {
            score->averageMinutes = *minutes;
            score->hasDuration = true;
        }
    }
    if (const jsonlite::Value* gradedAt = pointNode.Find("latest_graded_at"); gradedAt != nullptr) {
        if (auto text = gradedAt->AsString(); text.has_value() && !text->empty()) {
            score->updatedAt = Utf8ToWide(std::string(*text));
            score->updatedAtDay = false;
        }
    }
    if (score->score >= 100.0) {
        score->status = L"green";
    } else if (score->score >= 85.0) {
        score->status = L"yellow";
    } else {
        score->status = L"red";
    }
    score->label = FormatRadarModelLabel(modelUtf8, effortUtf8);
    const std::string familyKey = ExtractRadarFamilyKey(modelUtf8);
    score->familyKey = Utf8ToWide(familyKey);
    score->familyLabel = FormatRadarModelLabel(familyKey, "");
    return !score->label.empty();
}

bool FillModelIqScoreFromFourTasks(
    const jsonlite::Value& row,
    const jsonlite::Value& weights,
    const jsonlite::Value* updatedAt,
    ModelIqScore* score) {
    jsonlite::Value::Object point;
    for (const char* key : {"model", "effort"}) {
        const jsonlite::Value* value = row.Find(key);
        if (value == nullptr || !value->AsString().has_value() || value->AsString()->empty()) {
            return false;
        }
        point.emplace(key, *value);
    }

    double total = 0.0;
    double totalWeight = 0.0;
    double cost = 0.0;
    double seconds = 0.0;
    bool hasCost = true;
    bool hasTime = true;
    for (const char* key : {"combined", "pompeii", "pelican", "candy"}) {
        const jsonlite::Value* task = row.Find(key);
        const jsonlite::Value* weightNode = weights.Find(key);
        const auto weight = weightNode != nullptr ? weightNode->AsNumber() : std::nullopt;
        if (task == nullptr || !weight.has_value() || !std::isfinite(*weight) || *weight < 0.0) {
            return false;
        }
        double reward = 0.0;
        if (std::string_view(key) == "candy") {
            const jsonlite::Value* correctNode = task->Find("correct");
            const auto correct = correctNode != nullptr ? correctNode->AsBool() : std::nullopt;
            if (!correct.has_value()) {
                return false;
            }
            reward = *correct ? 1.0 : 0.0;
        } else {
            const bool pompeii = std::string_view(key) == "pompeii";
            const jsonlite::Value* value = task->Find(pompeii ? "reward" : "score");
            const auto number = value != nullptr ? value->AsNumber() : std::nullopt;
            if (!number.has_value() || !std::isfinite(*number)) {
                return false;
            }
            reward = *number / (pompeii ? 1.0 : 100.0);
            if (reward < 0.0 || reward > 1.0) {
                return false;
            }
        }
        total += reward * *weight;
        totalWeight += *weight;
        const jsonlite::Value* costNode = task->Find("cost_usd");
        const jsonlite::Value* costKindNode = task->Find("cost_kind");
        const auto taskCost = costNode != nullptr ? costNode->AsNumber() : std::nullopt;
        const auto costKind = costKindNode != nullptr ? costKindNode->AsString() : std::nullopt;
        if (taskCost.has_value() && std::isfinite(*taskCost) && *taskCost >= 0.0
            && costKind == "api_equivalent_estimate") {
            cost += *taskCost;
        } else {
            hasCost = false;
        }
        const jsonlite::Value* timeNode = task->Find("model_elapsed_seconds");
        const auto taskTime = timeNode != nullptr ? timeNode->AsNumber() : std::nullopt;
        if (taskTime.has_value() && std::isfinite(*taskTime) && *taskTime >= 0.0) {
            seconds += *taskTime;
        } else {
            hasTime = false;
        }
    }
    if (std::abs(totalWeight - 150.0) > 1e-9) {
        return false;
    }
    point.emplace("iq", jsonlite::Value(total));
    if (hasCost) {
        point.emplace("average_price_usd", jsonlite::Value(cost));
    }
    if (hasTime) {
        point.emplace("average_minutes", jsonlite::Value(seconds / 60.0));
    }
    if (updatedAt != nullptr) {
        point.emplace("latest_graded_at", *updatedAt);
    }
    return FillModelIqScoreFromPoint(jsonlite::Value(std::move(point)), score);
}

std::wstring ModelIqDedupKey(const ModelIqScore& score) {
    if (!score.model.empty() || !score.effort.empty()) {
        return score.model + L"|" + score.effort;
    }
    return score.label;
}

std::wstring SanitizeFileStem(const std::wstring& label) {
    std::wstring stem;
    stem.reserve(label.size());
    for (wchar_t ch : label) {
        const bool keep = (ch >= L'a' && ch <= L'z')
            || (ch >= L'A' && ch <= L'Z')
            || (ch >= L'0' && ch <= L'9')
            || ch == L'.' || ch == L'-' || ch == L'_';
        if (keep) {
            stem.push_back(ch);
        } else if (ch == L'@' || ch == L' ' || ch == L'+') {
            stem.push_back(L'_');
        }
    }
    while (!stem.empty() && (stem.front() == L'.' || stem.back() == L'.')) {
        if (stem.front() == L'.') {
            stem.erase(stem.begin());
        }
        if (!stem.empty() && stem.back() == L'.') {
            stem.pop_back();
        }
    }
    if (stem.empty()) {
        stem = L"account";
    }
    if (stem.size() > 80) {
        stem.resize(80);
    }
    return stem;
}

std::wstring ModuleDirectory() {
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH) == 0) {
        return L".";
    }
    const std::wstring directory = std::filesystem::path(modulePath).parent_path().wstring();
    return directory.empty() ? L"." : directory;
}

bool SameFilePath(const std::wstring& left, const std::wstring& right) {
    if (_wcsicmp(left.c_str(), right.c_str()) == 0) {
        return true;
    }
    std::error_code error;
    return std::filesystem::equivalent(left, right, error);
}

std::wstring JoinPath(const std::wstring& base, const std::wstring& child) {
    std::wstring result = base;
    if (!result.empty() && result.back() != L'\\' && result.back() != L'/') {
        result.push_back(L'\\');
    }
    result += child;
    return result;
}

std::wstring AccountsDirectory() {
    return JoinPath(ModuleDirectory(), L"accounts");
}

std::optional<std::wstring> ReadEnv(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) {
        return std::nullopt;
    }

    std::wstring value(size - 1, L'\0');
    GetEnvironmentVariableW(name, value.data(), size);
    return value;
}

// Parses ISO-8601 timestamps:
// - 2026-07-18T00:39:53Z
// - 2026-07-18T00:39:53.868059Z
// - 2026-06-14T09:54:55+08:00
std::optional<long long> ParseIso8601UnixSeconds(const std::string& text) {
    if (text.size() < 19) {
        return std::nullopt;
    }

    try {
        std::tm tm = {};
        tm.tm_year = std::stoi(text.substr(0, 4)) - 1900;
        tm.tm_mon = std::stoi(text.substr(5, 2)) - 1;
        tm.tm_mday = std::stoi(text.substr(8, 2));
        tm.tm_hour = std::stoi(text.substr(11, 2));
        tm.tm_min = std::stoi(text.substr(14, 2));
        tm.tm_sec = std::stoi(text.substr(17, 2));
        tm.tm_isdst = 0;

        long long offsetSeconds = 0;
        size_t pos = 19;
        if (pos < text.size() && text[pos] == '.') {
            ++pos;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                ++pos;
            }
        }
        if (pos < text.size()) {
            if (text[pos] == 'Z' || text[pos] == 'z') {
                // UTC
            } else if ((text[pos] == '+' || text[pos] == '-') && pos + 5 < text.size()) {
                const int sign = text[pos] == '+' ? 1 : -1;
                const int oh = std::stoi(text.substr(pos + 1, 2));
                int om = 0;
                if (text[pos + 3] == ':' && pos + 5 < text.size()) {
                    om = std::stoi(text.substr(pos + 4, 2));
                } else {
                    om = std::stoi(text.substr(pos + 3, 2));
                }
                // Value is local wall time in that offset; convert to UTC.
                offsetSeconds = -static_cast<long long>(sign) * (oh * 3600LL + om * 60LL);
            }
        }

        const time_t utc = _mkgmtime(&tm);
        if (utc == static_cast<time_t>(-1)) {
            return std::nullopt;
        }
        return static_cast<long long>(utc) + offsetSeconds;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

struct ResolvedProxy {
    bool useNamedProxy = false;
    std::wstring server;  // host:port for WINHTTP_ACCESS_TYPE_NAMED_PROXY
    std::wstring bypass;  // semicolon-separated WinHTTP bypass list
};

std::wstring TrimAsciiWs(std::wstring value) {
    while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) {
        value.erase(value.begin());
    }
    while (!value.empty() && (value.back() == L' ' || value.back() == L'\t')) {
        value.pop_back();
    }
    return value;
}

// Accept http(s)://host:port, host:port, or scheme-relative forms. Auth userinfo is ignored (KISS).
std::wstring NormalizeProxyServer(std::wstring value) {
    value = TrimAsciiWs(std::move(value));
    if (value.empty()) {
        return {};
    }

    // Strip surrounding quotes sometimes present in shell env values.
    if (value.size() >= 2 && ((value.front() == L'"' && value.back() == L'"')
        || (value.front() == L'\'' && value.back() == L'\''))) {
        value = value.substr(1, value.size() - 2);
        value = TrimAsciiWs(std::move(value));
    }

    auto stripScheme = [&](const std::wstring& scheme) {
        if (value.size() < scheme.size()) {
            return;
        }
        for (size_t i = 0; i < scheme.size(); ++i) {
            const wchar_t a = value[i] >= L'A' && value[i] <= L'Z'
                ? static_cast<wchar_t>(value[i] - L'A' + L'a')
                : value[i];
            const wchar_t b = scheme[i] >= L'A' && scheme[i] <= L'Z'
                ? static_cast<wchar_t>(scheme[i] - L'A' + L'a')
                : scheme[i];
            if (a != b) {
                return;
            }
        }
        value.erase(0, scheme.size());
    };
    stripScheme(L"https://");
    stripScheme(L"http://");

    // Drop credentials if present: user:pass@host:port
    const size_t at = value.find(L'@');
    if (at != std::wstring::npos) {
        value.erase(0, at + 1);
    }

    // If path/query sneaks in, keep host:port only.
    const size_t slash = value.find(L'/');
    if (slash != std::wstring::npos) {
        value.resize(slash);
    }

    return TrimAsciiWs(std::move(value));
}

std::wstring NormalizeProxyBypass(std::wstring value) {
    value = TrimAsciiWs(std::move(value));
    if (value.empty()) {
        return {};
    }
    for (wchar_t& ch : value) {
        if (ch == L',') {
            ch = L';';
        }
    }
    return value;
}

ResolvedProxy ResolveHttpProxyFromEnv() {
    ResolvedProxy proxy;
    // Windows env lookup is case-insensitive; still prefer common names in priority order.
    const wchar_t* proxyNames[] = {
        L"HTTPS_PROXY", L"https_proxy", L"HTTP_PROXY", L"http_proxy",
    };
    for (const wchar_t* name : proxyNames) {
        if (const auto raw = ReadEnv(name)) {
            const std::wstring server = NormalizeProxyServer(*raw);
            if (!server.empty()) {
                proxy.useNamedProxy = true;
                proxy.server = server;
                break;
            }
        }
    }
    if (!proxy.useNamedProxy) {
        return proxy;
    }

    const wchar_t* bypassNames[] = { L"NO_PROXY", L"no_proxy" };
    for (const wchar_t* name : bypassNames) {
        if (const auto raw = ReadEnv(name)) {
            proxy.bypass = NormalizeProxyBypass(*raw);
            if (!proxy.bypass.empty()) {
                break;
            }
        }
    }
    return proxy;
}

std::optional<std::string> HttpExchange(
    const std::wstring& userAgent,
    const std::wstring& host,
    const std::wstring& path,
    const std::wstring& method,
    const std::vector<std::wstring>& headers,
    const std::string* body,
    std::wstring* errorMessage,
    const char* stopMarker = nullptr) {
    if (errorMessage != nullptr) {
        errorMessage->clear();
    }

    const ProxyConfig configured = GetProcessProxy();
    if (configured.mode == ProxyConfig::Mode::Socks5) {
        return Socks5Https(host, path, method, headers, body, configured, errorMessage);
    }
    ResolvedProxy proxy = ResolveHttpProxyFromEnv();
    if (configured.mode == ProxyConfig::Mode::Http) {
        if (configured.server.empty()) {
            if (errorMessage != nullptr) {
                *errorMessage = L"HTTP proxy server is empty";
            }
            return std::nullopt;
        }
        proxy.useNamedProxy = true;
        proxy.server = configured.server;
        proxy.bypass.clear();
    }
    HINTERNET session = nullptr;
    if (proxy.useNamedProxy) {
        session = WinHttpOpen(
            userAgent.c_str(),
            WINHTTP_ACCESS_TYPE_NAMED_PROXY,
            proxy.server.c_str(),
            proxy.bypass.empty() ? WINHTTP_NO_PROXY_BYPASS : proxy.bypass.c_str(),
            0);
    } else {
        session = WinHttpOpen(
            userAgent.c_str(),
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
    }
    if (session == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = proxy.useNamedProxy
                ? (L"WinHttpOpen failed (proxy " + proxy.server + L")")
                : std::wstring(L"WinHttpOpen failed");
        }
        return std::nullopt;
    }

    std::optional<std::string> responseBody;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;

    do {
        connect = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (connect == nullptr) {
            if (errorMessage != nullptr) {
                *errorMessage = L"WinHttpConnect failed";
            }
            break;
        }

        request = WinHttpOpenRequest(connect, method.c_str(), path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (request == nullptr) {
            if (errorMessage != nullptr) {
                *errorMessage = L"WinHttpOpenRequest failed";
            }
            break;
        }

        for (const std::wstring& header : headers) {
            if (!WinHttpAddRequestHeaders(request, header.c_str(), static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD)) {
                if (errorMessage != nullptr) {
                    *errorMessage = L"WinHttpAddRequestHeaders failed";
                }
                break;
            }
        }
        if (errorMessage != nullptr && !errorMessage->empty()) {
            break;
        }

        DWORD timeout = 15000;
        WinHttpSetTimeouts(request, timeout, timeout, timeout, timeout);
        if (stopMarker != nullptr) {
            const DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
            WinHttpSetOption(request, WINHTTP_OPTION_DECOMPRESSION,
                const_cast<DWORD*>(&decompression), sizeof(decompression));
        }
        if (configured.mode == ProxyConfig::Mode::Http && !configured.user.empty()) {
            WinHttpSetOption(request, WINHTTP_OPTION_PROXY_USERNAME,
                const_cast<wchar_t*>(configured.user.c_str()),
                static_cast<DWORD>(configured.user.size() * sizeof(wchar_t)));
            WinHttpSetOption(request, WINHTTP_OPTION_PROXY_PASSWORD,
                const_cast<wchar_t*>(configured.password.c_str()),
                static_cast<DWORD>(configured.password.size() * sizeof(wchar_t)));
        }

        LPVOID bodyPtr = body != nullptr ? const_cast<char*>(body->data()) : WINHTTP_NO_REQUEST_DATA;
        DWORD bodySize = body != nullptr ? static_cast<DWORD>(body->size()) : 0;
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, bodyPtr, bodySize, bodySize, 0)) {
            if (errorMessage != nullptr) {
                *errorMessage = L"WinHttpSendRequest failed";
            }
            break;
        }

        if (!WinHttpReceiveResponse(request, nullptr)) {
            if (errorMessage != nullptr) {
                *errorMessage = L"WinHttpReceiveResponse failed";
            }
            break;
        }

        DWORD statusCode = 0;
        DWORD statusCodeSize = sizeof(statusCode);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusCodeSize, WINHTTP_NO_HEADER_INDEX);
        if (statusCode < 200 || statusCode > 299) {
            std::string errBody;
            for (;;) {
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(request, &available) || available == 0) {
                    break;
                }
                std::string chunk(static_cast<size_t>(available), '\0');
                DWORD downloaded = 0;
                if (!WinHttpReadData(request, chunk.data(), available, &downloaded)) {
                    break;
                }
                chunk.resize(downloaded);
                errBody.append(chunk);
                if (errBody.size() >= 512) {
                    break;
                }
            }
            if (errorMessage != nullptr) {
                *errorMessage = host + path + L" returned HTTP " + std::to_wstring(statusCode);
                if (statusCode == 401) {
                    *errorMessage += L"; access token may be expired";
                }
                const bool secret = errBody.find("access_token") != std::string::npos
                    || errBody.find("refresh_token") != std::string::npos
                    || errBody.find("Bearer ") != std::string::npos;
                if (!errBody.empty() && !secret) {
                    if (errBody.size() > 180) {
                        errBody.resize(180);
                    }
                    *errorMessage += L" ";
                    *errorMessage += Utf8ToWide(errBody);
                }
            }
            break;
        }

        std::string response;
        for (;;) {
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(request, &available)) {
                if (errorMessage != nullptr) {
                    *errorMessage = L"WinHttpQueryDataAvailable failed";
                }
                break;
            }
            if (available == 0) {
                responseBody = std::move(response);
                break;
            }

            std::string chunk(static_cast<size_t>(available), '\0');
            DWORD downloaded = 0;
            if (!WinHttpReadData(request, chunk.data(), available, &downloaded)) {
                if (errorMessage != nullptr) {
                    *errorMessage = L"WinHttpReadData failed";
                }
                break;
            }

            chunk.resize(downloaded);
            response.append(chunk);
            if (stopMarker != nullptr && response.find(stopMarker) != std::string::npos) {
                responseBody = std::move(response);
                break;
            }
        }
    } while (false);

    if (request != nullptr) {
        WinHttpCloseHandle(request);
    }
    if (connect != nullptr) {
        WinHttpCloseHandle(connect);
    }
    WinHttpCloseHandle(session);

    return responseBody;
}

std::optional<std::string> HttpGetJson(
    const std::wstring& userAgent,
    const std::wstring& host,
    const std::wstring& path,
    const std::vector<std::wstring>& headers,
    std::wstring* errorMessage) {
    return HttpExchange(userAgent, host, path, L"GET", headers, nullptr, errorMessage);
}

std::vector<std::wstring> BuildCodexAuthHeaders(
    const std::string& accessToken,
    const std::string& accountId,
    bool forResetCredits) {
    std::vector<std::wstring> headers = {
        L"Authorization: Bearer " + Utf8ToWide(accessToken),
        L"Accept: application/json",
    };
    if (forResetCredits) {
        headers.push_back(L"OpenAI-Beta: codex-1");
        headers.push_back(L"originator: Codex Desktop");
    }
    if (!accountId.empty()) {
        headers.push_back(L"ChatGPT-Account-Id: " + Utf8ToWide(accountId));
    }
    return headers;
}

bool ExtractWindow(const jsonlite::Value* windowNode, UsageWindow* output) {
    if (windowNode == nullptr || output == nullptr || windowNode->IsNull()) {
        return false;
    }

    const jsonlite::Value* usedPercent = windowNode->Find("used_percent");
    const jsonlite::Value* limitWindowSeconds = windowNode->Find("limit_window_seconds");
    const jsonlite::Value* resetAfterSeconds = windowNode->Find("reset_after_seconds");
    const jsonlite::Value* resetAt = windowNode->Find("reset_at");
    if (usedPercent == nullptr || limitWindowSeconds == nullptr || resetAfterSeconds == nullptr || resetAt == nullptr) {
        return false;
    }

    auto used = usedPercent->AsInt();
    auto limit = limitWindowSeconds->AsInt();
    auto resetAfter = resetAfterSeconds->AsInt();
    auto resetAtValue = resetAt->AsNumber();
    if (!used.has_value() || !limit.has_value() || !resetAfter.has_value() || !resetAtValue.has_value()) {
        return false;
    }

    output->usedPercent = std::clamp(*used, 0, 100);
    output->remainingPercent = 100 - output->usedPercent;
    output->windowSeconds = std::max(*limit, 0);
    output->resetAfterSeconds = std::max(*resetAfter, 0);
    output->resetAtUnixSeconds = static_cast<long long>(*resetAtValue);
    if (output->windowSeconds > 0 && output->resetAtUnixSeconds > 0) {
        output->startAtUnixSeconds = output->resetAtUnixSeconds - output->windowSeconds;
        output->hasStartAt = true;
    }
    output->available = true;
    return true;
}

// Windows shorter than this are treated as the 5-hour session lane.
constexpr int kShortRateLimitWindowMaxSeconds = 12 * 60 * 60;

bool IsShortRateLimitWindow(const UsageWindow& window) {
    return window.available && window.windowSeconds > 0
        && window.windowSeconds <= kShortRateLimitWindowMaxSeconds;
}

void AssignRateLimitWindows(UsageWindow primary, UsageWindow secondary, UsageSnapshot* snapshot) {
    if (snapshot == nullptr) {
        return;
    }

    snapshot->fiveHour = {};
    snapshot->weekly = {};

    if (primary.available && secondary.available) {
        // Prefer duration classification; fall back to classic primary=session, secondary=weekly.
        if (IsShortRateLimitWindow(primary) && !IsShortRateLimitWindow(secondary)) {
            snapshot->fiveHour = primary;
            snapshot->weekly = secondary;
        } else if (!IsShortRateLimitWindow(primary) && IsShortRateLimitWindow(secondary)) {
            snapshot->weekly = primary;
            snapshot->fiveHour = secondary;
        } else if (primary.windowSeconds <= secondary.windowSeconds) {
            snapshot->fiveHour = primary;
            snapshot->weekly = secondary;
        } else {
            snapshot->weekly = primary;
            snapshot->fiveHour = secondary;
        }
        return;
    }

    if (primary.available) {
        if (IsShortRateLimitWindow(primary)) {
            snapshot->fiveHour = primary;
        } else {
            // Current Codex API: only weekly remains, returned as primary_window.
            snapshot->weekly = primary;
        }
        return;
    }

    if (secondary.available) {
        if (IsShortRateLimitWindow(secondary)) {
            snapshot->fiveHour = secondary;
        } else {
            snapshot->weekly = secondary;
        }
    }
}

std::optional<std::string> Base64UrlDecode(const std::string& input) {
    std::string normalized;
    normalized.reserve(input.size() + 4);
    for (char ch : input) {
        if (ch == '-') {
            normalized.push_back('+');
        } else if (ch == '_') {
            normalized.push_back('/');
        } else {
            normalized.push_back(ch);
        }
    }
    while (normalized.size() % 4 != 0) {
        normalized.push_back('=');
    }

    DWORD required = 0;
    if (!CryptStringToBinaryA(
            normalized.c_str(),
            static_cast<DWORD>(normalized.size()),
            CRYPT_STRING_BASE64,
            nullptr,
            &required,
            nullptr,
            nullptr) || required == 0) {
        return std::nullopt;
    }

    std::string output(required, '\0');
    if (!CryptStringToBinaryA(
            normalized.c_str(),
            static_cast<DWORD>(normalized.size()),
            CRYPT_STRING_BASE64,
            reinterpret_cast<BYTE*>(output.data()),
            &required,
            nullptr,
            nullptr)) {
        return std::nullopt;
    }
    output.resize(required);
    return output;
}

std::optional<std::string> DecodeJwtPayloadJson(const std::string& jwt) {
    const size_t firstDot = jwt.find('.');
    if (firstDot == std::string::npos) {
        return std::nullopt;
    }
    const size_t secondDot = jwt.find('.', firstDot + 1);
    if (secondDot == std::string::npos) {
        return std::nullopt;
    }
    return Base64UrlDecode(jwt.substr(firstDot + 1, secondDot - firstDot - 1));
}

std::optional<std::string> EmailFromAuthPayload(const jsonlite::Value& root) {
    auto readEmail = [](const jsonlite::Value* node) -> std::optional<std::string> {
        if (node == nullptr) {
            return std::nullopt;
        }
        const jsonlite::Value* email = node->Find("email");
        auto text = email != nullptr ? email->AsString() : std::nullopt;
        if (!text.has_value() || text->empty()) {
            return std::nullopt;
        }
        return std::string(*text);
    };
    if (auto email = readEmail(&root); email.has_value()) {
        return email;
    }
    return readEmail(root.Find("https://api.openai.com/profile"));
}

std::optional<std::string> EmailFromIdToken(const std::string& idToken) {
    if (idToken.empty()) {
        return std::nullopt;
    }
    const std::optional<std::string> payloadJson = DecodeJwtPayloadJson(idToken);
    if (!payloadJson.has_value()) {
        return std::nullopt;
    }
    jsonlite::Parser parser(*payloadJson);
    const std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        return std::nullopt;
    }
    return EmailFromAuthPayload(*root);
}

std::optional<long long> JwtExpUnixSeconds(const std::string& jwt) {
    std::optional<std::string> payloadJson = DecodeJwtPayloadJson(jwt);
    if (!payloadJson.has_value()) {
        return std::nullopt;
    }
    jsonlite::Parser parser(*payloadJson);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        return std::nullopt;
    }
    const jsonlite::Value* exp = root->Find("exp");
    if (exp == nullptr) {
        return std::nullopt;
    }
    if (auto asInt = exp->AsInt(); asInt.has_value()) {
        return static_cast<long long>(*asInt);
    }
    if (auto asNum = exp->AsNumber(); asNum.has_value()) {
        return static_cast<long long>(*asNum);
    }
    return std::nullopt;
}

bool ReplaceJsonStringField(std::string* json, const std::string& key, const std::string& newValue) {
    if (json == nullptr || key.empty()) {
        return false;
    }
    const std::string needle = "\"" + key + "\"";
    size_t pos = json->find(needle);
    if (pos == std::string::npos) {
        return false;
    }
    pos = json->find(':', pos + needle.size());
    if (pos == std::string::npos) {
        return false;
    }
    ++pos;
    while (pos < json->size() && ((*json)[pos] == ' ' || (*json)[pos] == '\t' || (*json)[pos] == '\r' || (*json)[pos] == '\n')) {
        ++pos;
    }
    if (pos >= json->size() || (*json)[pos] != '"') {
        return false;
    }
    const size_t valueStart = pos + 1;
    size_t valueEnd = valueStart;
    while (valueEnd < json->size()) {
        if ((*json)[valueEnd] == '\\' && valueEnd + 1 < json->size()) {
            valueEnd += 2;
            continue;
        }
        if ((*json)[valueEnd] == '"') {
            break;
        }
        ++valueEnd;
    }
    if (valueEnd >= json->size()) {
        return false;
    }

    std::string escaped;
    escaped.reserve(newValue.size() + 8);
    for (char ch : newValue) {
        if (ch == '\\' || ch == '"') {
            escaped.push_back('\\');
        }
        escaped.push_back(ch);
    }
    json->replace(valueStart, valueEnd - valueStart, escaped);
    return true;
}

std::string EscapeJsonString(const std::string& value) {
    std::string escaped;
    escaped.reserve(value.size() + 8);
    for (char ch : value) {
        if (ch == '\\' || ch == '"') {
            escaped.push_back('\\');
        }
        escaped.push_back(ch);
    }
    return escaped;
}

std::string UnixToUtcIso8601(long long unixSeconds) {
    const std::time_t when = static_cast<std::time_t>(unixSeconds);
    std::tm utc = {};
    if (gmtime_s(&utc, &when) != 0) {
        return {};
    }
    char buffer[40] = {};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
        return {};
    }
    return buffer;
}

std::string CurrentUtcIso8601() {
    return UnixToUtcIso8601(static_cast<long long>(std::time(nullptr)));
}

std::optional<std::string> JsonStringField(const jsonlite::Value* object, const char* key) {
    if (object == nullptr || key == nullptr) {
        return std::nullopt;
    }
    const jsonlite::Value* node = object->Find(key);
    if (node == nullptr) {
        return std::nullopt;
    }
    auto value = node->AsString();
    if (!value.has_value() || value->empty()) {
        return std::nullopt;
    }
    return std::string(*value);
}

// Codex native auth.json nests credentials under "tokens".
// CPA export is flat: access_token / id_token / refresh_token / account_id at the root.
std::optional<std::string> AuthStringField(
    const jsonlite::Value* tokens,
    const jsonlite::Value& root,
    const char* key) {
    if (auto nested = JsonStringField(tokens, key); nested.has_value()) {
        return nested;
    }
    return JsonStringField(&root, key);
}

// Refresh one day before JWT exp (also covers already-expired tokens).
constexpr long long kAuthRefreshLeadSeconds = 24LL * 60 * 60;

bool TokenNeedsProactiveRefresh(const std::string& jwt, long long nowUnix) {
    const auto exp = JwtExpUnixSeconds(jwt);
    if (!exp.has_value()) {
        // Unknown expiry: do not thrash refresh every poll; rely on 401 retry.
        return false;
    }
    return *exp <= nowUnix + kAuthRefreshLeadSeconds;
}

bool CredentialsNeedProactiveRefresh(const CodexUsageFetcher::AuthCredentials& credentials) {
    if (credentials.refreshToken.empty()) {
        return false;
    }
    // Usage and reset-credit APIs authenticate with access_token. id_token often
    // expires days earlier; treating that as a refresh trigger spams
    // auth.openai.com/oauth/token and paints HTTP 401 on the usage card while
    // weekly limits still load.
    if (credentials.accessToken.empty()) {
        return true;
    }
    const long long nowUnix = static_cast<long long>(std::time(nullptr));
    return TokenNeedsProactiveRefresh(credentials.accessToken, nowUnix);
}

}  // namespace

UsageSnapshot CodexUsageFetcher::Fetch(const std::wstring& authPath) const {
    UsageSnapshot snapshot;

    std::wstring errorMessage;
    std::optional<AuthCredentials> credentials = ReadAuthCredentials(authPath, &errorMessage);
    if (!credentials.has_value()) {
        snapshot.errorMessage = errorMessage;
        return snapshot;
    }

    // Proactive OAuth refresh only when access_token is within 1 day of exp.
    // Failures fall back to existing tokens so usage still loads.
    if (CredentialsNeedProactiveRefresh(*credentials)) {
        std::wstring refreshError;
        RefreshAuthCredentials(&*credentials, &refreshError);
    }

    std::optional<std::string> usageJson = HttpGetUsageJson(*credentials, &errorMessage);
    if (!usageJson.has_value()) {
        // Reactive refresh on auth failures even if not yet inside the 1-day window.
        if (!credentials->refreshToken.empty()
            && (errorMessage.find(L"HTTP 401") != std::wstring::npos
                || errorMessage.find(L"HTTP 403") != std::wstring::npos)) {
            std::wstring refreshError;
            if (RefreshAuthCredentials(&*credentials, &refreshError)) {
                usageJson = HttpGetUsageJson(*credentials, &errorMessage);
            } else if (!refreshError.empty()) {
                errorMessage = refreshError;
            }
        }
        if (!usageJson.has_value()) {
            snapshot.errorMessage = errorMessage;
            return snapshot;
        }
    }

    // Full replace from live usage every refresh.
    snapshot = ParseUsageJson(*usageJson, &errorMessage);
    if (!snapshot.success) {
        snapshot.errorMessage = errorMessage;
        return snapshot;
    }

    // Always re-apply plan dates/type from the freshest id_token (overwrites stale values).
    if (!credentials->idToken.empty()) {
        EnrichSubscriptionFromIdToken(&snapshot, credentials->idToken);
    }

    // Best-effort inventory; usage success is preserved even if this fails.
    std::wstring resetError;
    std::optional<std::string> resetJson = HttpGetRateLimitResetCreditsJson(*credentials, &resetError);
    if (resetJson.has_value()) {
        snapshot.resetCredits = ParseRateLimitResetCreditsJson(*resetJson, &resetError);
        if (!snapshot.resetCredits.fetched) {
            snapshot.resetCredits.errorMessage = resetError;
        }
    } else {
        snapshot.resetCredits = {};
        snapshot.resetCredits.fetched = false;
        snapshot.resetCredits.errorMessage = resetError;
    }

    return snapshot;
}

TokenRefreshResult CodexUsageFetcher::ForceRefreshAuthTokens(const std::wstring& authPath) const {
    TokenRefreshResult result;

    std::wstring errorMessage;
    std::optional<AuthCredentials> credentials = ReadAuthCredentials(authPath, &errorMessage);
    if (!credentials.has_value()) {
        result.errorMessage = errorMessage;
        return result;
    }
    if (credentials->refreshToken.empty()) {
        result.errorMessage = L"auth.json missing refresh_token";
        return result;
    }

    result.attempted = true;
    if (!RefreshAuthCredentials(&*credentials, &errorMessage)) {
        result.errorMessage = errorMessage.empty() ? L"token refresh failed" : errorMessage;
        return result;
    }

    result.success = true;
    result.wroteAuthFile = !credentials->authPath.empty();
    return result;
}

TokenRefreshResult CodexUsageFetcher::RefreshAuthIfNeeded(const std::wstring& authPath) const {
    TokenRefreshResult result;
    std::wstring errorMessage;
    std::optional<AuthCredentials> credentials = ReadAuthCredentials(authPath, &errorMessage);
    if (!credentials.has_value()) {
        result.attempted = true;
        result.errorMessage = errorMessage;
        return result;
    }
    if (credentials->refreshToken.empty() || !CredentialsNeedProactiveRefresh(*credentials)) {
        result.success = true;
        return result;
    }
    return ForceRefreshAuthTokens(authPath);
}

ConsumeResetCreditResult CodexUsageFetcher::ConsumeRateLimitResetCredit(
    const std::wstring& redeemRequestId,
    const std::wstring& authPath) const {
    ConsumeResetCreditResult result;
    if (redeemRequestId.empty()) {
        result.errorMessage = L"redeem_request_id is required";
        return result;
    }

    std::wstring errorMessage;
    std::optional<AuthCredentials> credentials = ReadAuthCredentials(authPath, &errorMessage);
    if (!credentials.has_value()) {
        result.errorMessage = errorMessage;
        return result;
    }

    // Prefer a fresh access token for write paths (spend must not fail on near-expiry).
    if (!credentials->refreshToken.empty()) {
        std::wstring refreshError;
        RefreshAuthCredentials(&*credentials, &refreshError);
    }

    if (!HttpPostConsumeRateLimitResetCredit(*credentials, redeemRequestId, &errorMessage)) {
        if (!credentials->refreshToken.empty()
            && (errorMessage.find(L"HTTP 401") != std::wstring::npos
                || errorMessage.find(L"HTTP 403") != std::wstring::npos)) {
            std::wstring refreshError;
            if (RefreshAuthCredentials(&*credentials, &refreshError)) {
                errorMessage.clear();
                if (HttpPostConsumeRateLimitResetCredit(*credentials, redeemRequestId, &errorMessage)) {
                    result.success = true;
                    return result;
                }
            }
        }
        result.errorMessage = errorMessage;
        return result;
    }

    result.success = true;
    return result;
}

ReleaseVersionInfo CodexUsageFetcher::FetchLatestRelease() const {
    ReleaseVersionInfo info;

    std::wstring errorMessage;
    std::optional<std::string> releaseJson = HttpGetLatestReleaseJson(&errorMessage);
    if (!releaseJson.has_value()) {
        info.errorMessage = errorMessage;
        return info;
    }

    info = ParseLatestReleaseJson(*releaseJson, &errorMessage);
    if (!info.success) {
        info.errorMessage = errorMessage;
    }
    return info;
}

std::optional<std::string> ExtractGeminiMetricsPathFromJs(const std::string& jsText) {
    static const std::regex assignment(R"(\bMETRICS_URL\s*=\s*(['"])([^'"]*)\1)");
    std::smatch match;
    if (!std::regex_search(jsText, match, assignment)) return std::nullopt;
    const std::string path = match[2].str();
    if (path.empty() || path[0] != '/' || path.compare(0, 2, "//") == 0
        || path.size() < 5 || path.compare(path.size() - 5, 5, ".json") != 0
        || std::any_of(path.begin(), path.end(), [](unsigned char ch) {
            return std::isspace(ch) || std::iscntrl(ch);
        })) return std::nullopt;
    return path;
}

std::string Sha256HexUtf8(const std::string& bytes) {
    struct Handles {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        ~Handles() {
            if (hash != nullptr) BCryptDestroyHash(hash);
            if (algorithm != nullptr) BCryptCloseAlgorithmProvider(algorithm, 0);
        }
    } handles;
    if (BCryptOpenAlgorithmProvider(&handles.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0
        || BCryptCreateHash(handles.algorithm, &handles.hash, nullptr, 0, nullptr, 0, 0) < 0) {
        throw std::runtime_error("SHA-256 initialization failed");
    }
    for (size_t offset = 0; offset < bytes.size();) {
        const ULONG size = static_cast<ULONG>(
            std::min(bytes.size() - offset, static_cast<size_t>(std::numeric_limits<ULONG>::max())));
        if (BCryptHashData(handles.hash,
            reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data() + offset)), size, 0) < 0) {
            throw std::runtime_error("SHA-256 update failed");
        }
        offset += size;
    }
    unsigned char digest[32];
    if (BCryptFinishHash(handles.hash, digest, sizeof(digest), 0) < 0) {
        throw std::runtime_error("SHA-256 finish failed");
    }
    const char* hex = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (unsigned char byte : digest) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

ModelIqSnapshot MergeModelIqSnapshots(
    const ModelIqSnapshot& gptSnapshot, const ModelIqSnapshot& geminiSnapshot, RadarMetricKind kind) {
    ModelIqSnapshot result;
    result.kind = kind;
    std::map<std::wstring, ModelIqScore> unique;
    for (const ModelIqSnapshot* source : {&gptSnapshot, &geminiSnapshot}) {
        if (!source->success) continue;
        if (result.updatedAt.empty()) result.updatedAt = source->updatedAt;
        if (result.benchmarkId.empty()) result.benchmarkId = source->benchmarkId;
        for (const auto& score : source->scores) unique.emplace(ModelIqDedupKey(score), score);
    }
    for (auto& entry : unique) result.scores.push_back(std::move(entry.second));
    std::sort(result.scores.begin(), result.scores.end(),
        [](const ModelIqScore& left, const ModelIqScore& right) {
            return left.score != right.score ? left.score > right.score : left.label < right.label;
        });
    result.success = (gptSnapshot.success || geminiSnapshot.success) && !result.scores.empty();
    if (!result.success) {
        for (const ModelIqSnapshot* source : {&gptSnapshot, &geminiSnapshot}) {
            if (source->errorMessage.empty()) continue;
            if (!result.errorMessage.empty()) result.errorMessage += L"; ";
            result.errorMessage += source->errorMessage;
        }
    }
    return result;
}

ModelIqSnapshot CodexUsageFetcher::ParseGeminiModelIqJson(
    const std::string& scoreJsonText, const std::optional<std::string>& metricsJsonText,
    std::wstring* errorMessage) const {
    ModelIqSnapshot snapshot;
    if (errorMessage != nullptr) errorMessage->clear();
    const auto fail = [&](const std::wstring& message) {
        snapshot.errorMessage = message;
        if (errorMessage != nullptr) *errorMessage = message;
        return snapshot;
    };
    const auto isHtml = [](const std::string& text) {
        const auto first = std::find_if_not(text.begin(), text.end(),
            [](unsigned char ch) { return std::isspace(ch); });
        return first != text.end() && *first == '<';
    };
    const auto stringField = [](const jsonlite::Value& node, const char* key) {
        const auto* value = node.Find(key);
        const auto text = value != nullptr ? value->AsString() : std::nullopt;
        return text.has_value() ? std::string(*text) : std::string();
    };
    const auto numberField = [](const jsonlite::Value& node, const char* key) -> std::optional<double> {
        const auto* value = node.Find(key);
        const auto number = value != nullptr ? value->AsNumber() : std::nullopt;
        return number.has_value() && std::isfinite(*number) ? number : std::nullopt;
    };
    const auto isTask = [](const std::string& id) {
        return id == "combined" || id == "pompeii" || id == "pelican" || id == "candy";
    };
    if (isHtml(scoreJsonText)) return fail(L"GeminiRadar returned HTML instead of JSON");
    jsonlite::Parser parser(scoreJsonText);
    const auto root = parser.Parse();
    if (!root.has_value()) return fail(L"GeminiRadar JSON parse failed: " + Utf8ToWide(parser.Error()));
    const auto* round = root->Find("round");
    const auto* tasksNode = root->Find("tasks");
    const auto* tasks = tasksNode != nullptr ? tasksNode->AsArray() : nullptr;
    const auto* modelsNode = root->Find("models");
    const auto* models = modelsNode != nullptr ? modelsNode->AsArray() : nullptr;
    if (numberField(*root, "schema") != 1.0 || round == nullptr || !round->IsObject()
        || numberField(*round, "score_max") != 150.0 || tasks == nullptr || models == nullptr) {
        return fail(L"GeminiRadar scoring contract mismatch");
    }
    std::map<std::string, double> weights;
    double totalWeight = 0.0;
    for (const auto& task : *tasks) {
        const auto id = stringField(task, "id");
        const auto weight = numberField(task, "weight");
        if (!isTask(id) || !weight.has_value() || *weight < 0.0
            || !weights.emplace(id, *weight).second) {
            return fail(L"GeminiRadar task weights mismatch");
        }
        totalWeight += *weight;
    }
    if (weights.size() != 4 || !std::isfinite(totalWeight) || std::abs(totalWeight - 150.0) > 1e-9) {
        return fail(L"GeminiRadar task weights mismatch");
    }
    const auto roundId = stringField(*round, "id");
    snapshot.benchmarkId = Utf8ToWide(roundId);
    for (const auto* key : {"published_at", "completed_at", "verified_at"}) {
        snapshot.updatedAt = Utf8ToWide(stringField(*round, key));
        if (!snapshot.updatedAt.empty()) break;
    }

    using TaskMetrics = std::pair<std::optional<double>, std::optional<double>>;
    std::map<std::string, std::map<std::string, TaskMetrics>> metrics;
    if (metricsJsonText.has_value() && !isHtml(*metricsJsonText)) {
        jsonlite::Parser metricsParser(*metricsJsonText);
        const auto metricsRoot = metricsParser.Parse();
        if (metricsRoot.has_value()
            && stringField(*metricsRoot, "schema") == "gemini-iq-metrics/1"
            && stringField(*metricsRoot, "round_id") == roundId) {
            bool matches = true;
            const auto* hashNode = metricsRoot->Find("score_source_sha256");
            if (hashNode != nullptr) {
                const auto hashText = hashNode->AsString();
                matches = hashText.has_value();
                if (matches && !hashText->empty()) {
                    std::string hash(*hashText);
                    for (char& ch : hash) {
                        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                    }
                    try {
                        matches = hash == Sha256HexUtf8(scoreJsonText);
                    } catch (const std::exception&) {
                        // Metrics are optional; a hash failure must not discard valid scores.
                        matches = false;
                    }
                }
            }
            const auto* itemsNode = metricsRoot->Find("items");
            const auto* items = itemsNode != nullptr ? itemsNode->AsArray() : nullptr;
            if (matches && items != nullptr) {
                for (const auto& item : *items) {
                    const auto variant = stringField(item, "variant_id");
                    const auto task = stringField(item, "task_id");
                    if (variant.empty() || !isTask(task)) continue;
                    auto duration = numberField(item, "duration_seconds");
                    auto price = numberField(item, "api_equivalent_usd");
                    if (duration.has_value() && *duration < 0.0) duration.reset();
                    if (price.has_value() && *price < 0.0) price.reset();
                    metrics[variant].emplace(task, TaskMetrics{duration, price});
                }
            }
        }
    }
    std::map<std::wstring, ModelIqScore> unique;
    for (const auto& model : *models) {
        const auto modelId = stringField(model, "id");
        const auto* variantsNode = model.Find("variants");
        const auto* variants = variantsNode != nullptr ? variantsNode->AsArray() : nullptr;
        if (modelId.empty() || variants == nullptr) continue;
        const auto name = stringField(model, "name");
        const auto displayName = name.empty() ? FormatRadarModelLabel(modelId, "") : Utf8ToWide(name);
        const auto familyKey = ExtractRadarFamilyKey(modelId);
        for (const auto& variant : *variants) {
            const auto id = stringField(variant, "id");
            const auto effort = stringField(variant, "effort");
            const auto value = numberField(variant, "score");
            if (id.empty() || effort.empty() || !value.has_value() || *value < 0.0 || *value > 150.0) continue;
            ModelIqScore score;
            score.model = Utf8ToWide(modelId);
            score.effort = Utf8ToWide(effort);
            score.label = displayName + L" " + score.effort;
            score.familyKey = Utf8ToWide(familyKey);
            score.familyLabel = FormatRadarModelLabel(familyKey, "");
            score.score = *value;
            score.status = *value >= 100.0 ? L"green" : *value >= 85.0 ? L"yellow" : L"red";
            score.updatedAt = snapshot.updatedAt;
            score.updatedAtDay = false;
            const auto found = metrics.find(id);
            if (found != metrics.end() && found->second.size() == 4) {
                bool durationComplete = true;
                bool priceComplete = true;
                double seconds = 0.0;
                double usd = 0.0;
                for (const auto& entry : found->second) {
                    const auto& values = entry.second;
                    durationComplete = durationComplete && values.first.has_value();
                    priceComplete = priceComplete && values.second.has_value();
                    if (values.first.has_value()) seconds += *values.first;
                    if (values.second.has_value()) usd += *values.second;
                }
                score.hasDuration = durationComplete && std::isfinite(seconds);
                score.hasPrice = priceComplete && std::isfinite(usd);
                if (score.hasDuration) score.averageMinutes = seconds / 60.0;
                if (score.hasPrice) score.averagePriceUsd = usd;
            }
            unique.emplace(ModelIqDedupKey(score), std::move(score));
        }
    }
    for (auto& entry : unique) snapshot.scores.push_back(std::move(entry.second));
    if (snapshot.scores.empty()) return fail(L"GeminiRadar models have no valid scores");
    snapshot.success = true;
    return MergeModelIqSnapshots({}, snapshot, snapshot.kind);
}

ModelIqSnapshot CodexUsageFetcher::FetchModelIq(RadarMetricKind kind) const {
    std::future<ModelIqSnapshot> pending[2];
    ModelIqSnapshot results[2];
    for (int source = 0; source < 2; ++source) {
        try {
            pending[source] = std::async(std::launch::async, [this, source] {
                ModelIqSnapshot snapshot;
                std::wstring error;
                const auto scores = HttpGetCodexRadarMetricsJson(
                    source == 0 ? L"codexradar.com" : L"geminiradar.com",
                    source == 0 ? L"/data/codex-four-task-results.json" : L"/model-iq-data.json",
                    &error);
                if (!scores.has_value()) {
                    snapshot.errorMessage = error;
                    return snapshot;
                }
                if (source == 0) {
                    snapshot = ParseModelIqJson(*scores, &error);
                    if (!snapshot.success) snapshot.errorMessage = error;
                    return snapshot;
                }
                std::optional<std::string> metrics;
                try {
                    const auto js = HttpGetCodexRadarMetricsJson(
                        L"geminiradar.com", L"/assets/model-iq.js", &error);
                    if (js.has_value()) {
                        const auto path = ExtractGeminiMetricsPathFromJs(*js);
                        if (path.has_value()) {
                            const auto widePath = Utf8ToWide(*path);
                            metrics = HttpGetCodexRadarMetricsJson(L"geminiradar.com", widePath.c_str(), &error);
                        }
                    }
                } catch (const std::exception&) {
                    // Optional metrics failures leave score parsing available.
                }
                return ParseGeminiModelIqJson(*scores, metrics, &error);
            });
        } catch (const std::exception& exception) {
            results[source].errorMessage = Utf8ToWide(exception.what());
        }
    }
    // Consume each future independently so one failed source cannot skip joining the other.
    for (int source = 0; source < 2; ++source) {
        if (!pending[source].valid()) continue;
        try {
            results[source] = pending[source].get();
        } catch (const std::exception& exception) {
            results[source].errorMessage = Utf8ToWide(exception.what());
        } catch (...) {
            results[source].errorMessage = L"Radar request failed with an unknown exception";
        }
    }
    return MergeModelIqSnapshots(results[0], results[1], kind);
}


std::string AccountIdentity(const CodexUsageFetcher::AuthCredentials& credentials) {
    if (!credentials.accountId.empty()) {
        return "id:" + credentials.accountId;
    }
    if (const auto email = EmailFromIdToken(credentials.idToken); email.has_value()) {
        std::string lower = *email;
        for (char& ch : lower) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return "email:" + lower;
    }
    return {};
}

std::wstring AccountLabel(
    const CodexUsageFetcher::AuthCredentials& credentials,
    const std::wstring& fallback) {
    if (const auto email = EmailFromIdToken(credentials.idToken); email.has_value()) {
        return Utf8ToWide(*email);
    }
    return fallback;
}

std::vector<CodexUsageFetcher::AuthAccount> CodexUsageFetcher::ListAuthAccounts() const {
    std::vector<AuthAccount> accounts;
    const std::wstring accountsDir = AccountsDirectory();
    std::error_code error;
    if (!std::filesystem::is_directory(accountsDir, error) || error) {
        return accounts;
    }

    std::vector<std::filesystem::path> files;
    std::filesystem::directory_iterator cursor(
        accountsDir,
        std::filesystem::directory_options::skip_permission_denied,
        error);
    if (error) {
        return accounts;
    }
    const std::filesystem::directory_iterator end;
    for (; cursor != end; cursor.increment(error)) {
        if (error) {
            break;
        }
        std::error_code fileError;
        if (!cursor->is_regular_file(fileError) || fileError) {
            continue;
        }
        if (_wcsicmp(cursor->path().extension().c_str(), L".json") != 0) {
            continue;
        }
        files.push_back(cursor->path());
    }

    std::sort(files.begin(), files.end(), [](const std::filesystem::path& left, const std::filesystem::path& right) {
        return _wcsicmp(left.filename().c_str(), right.filename().c_str()) < 0;
    });
    for (const std::filesystem::path& file : files) {
        const std::wstring name = file.filename().wstring();
        AuthAccount account;
        account.id = L"accounts\\" + name;
        account.path = file.wstring();
        account.label = name;
        if (const auto credentials = ReadAuthCredentials(account.path, nullptr); credentials.has_value()) {
            account.label = AccountLabel(*credentials, name);
        }
        accounts.push_back(std::move(account));
    }

    for (size_t i = 0; i < accounts.size(); ++i) {
        for (size_t j = 0; j < i; ++j) {
            if (_wcsicmp(accounts[i].label.c_str(), accounts[j].label.c_str()) == 0) {
                accounts[i].label = accounts[i].id;
                accounts[j].label = accounts[j].id;
            }
        }
    }
    return accounts;
}

std::wstring CodexUsageFetcher::ResolveActiveAuthPath(const std::wstring& activeAuthId) const {
    const std::vector<AuthAccount> accounts = ListAuthAccounts();
    if (!activeAuthId.empty()) {
        for (const AuthAccount& account : accounts) {
            if (_wcsicmp(account.id.c_str(), activeAuthId.c_str()) == 0) {
                return account.path;
            }
        }
    }
    if (!accounts.empty()) {
        return accounts.front().path;
    }
    return {};
}

CodexUsageFetcher::AuthImportResult CodexUsageFetcher::ImportAuthFile(const std::wstring& sourcePath) const {
    AuthImportResult result;
    if (sourcePath.empty()) {
        result.errorMessage = L"auth file is required";
        return result;
    }

    std::wstring readError;
    const std::optional<AuthCredentials> source = ReadAuthCredentials(sourcePath, &readError);
    if (!source.has_value()) {
        result.errorMessage = readError.empty() ? L"cannot read auth file" : readError;
        return result;
    }

    for (const AuthAccount& account : ListAuthAccounts()) {
        if (SameFilePath(account.path, sourcePath)) {
            result.success = true;
            result.authId = account.id;
            return result;
        }
    }

    const std::wstring accountsDir = AccountsDirectory();
    std::error_code mkdirError;
    std::filesystem::create_directories(accountsDir, mkdirError);
    if (mkdirError) {
        result.errorMessage = L"cannot create accounts directory";
        return result;
    }

    std::wstring destPath;
    std::wstring destId;
    const std::string identity = AccountIdentity(*source);
    if (!identity.empty()) {
        for (const AuthAccount& account : ListAuthAccounts()) {
            const std::optional<AuthCredentials> existing = ReadAuthCredentials(account.path, nullptr);
            if (!existing.has_value()) {
                continue;
            }
            if (AccountIdentity(*existing) == identity) {
                destPath = account.path;
                destId = account.id;
                break;
            }
        }
    }

    if (destPath.empty()) {
        const std::wstring stem = SanitizeFileStem(
            AccountLabel(*source, std::filesystem::path(sourcePath).stem().wstring()));
        std::wstring name = stem + L".json";
        destPath = JoinPath(accountsDir, name);
        for (int suffix = 2; suffix < 1000; ++suffix) {
            std::error_code existsError;
            if (!std::filesystem::exists(destPath, existsError) || existsError) {
                break;
            }
            name = stem + L"-" + std::to_wstring(suffix) + L".json";
            destPath = JoinPath(accountsDir, name);
        }
        destId = L"accounts\\" + std::filesystem::path(destPath).filename().wstring();
    }

    if (SameFilePath(sourcePath, destPath)) {
        result.success = true;
        result.authId = destId;
        return result;
    }
    if (!CopyFileW(sourcePath.c_str(), destPath.c_str(), FALSE)) {
        result.errorMessage = L"cannot copy auth file into accounts";
        return result;
    }

    result.success = true;
    result.authId = destId;
    return result;
}

std::optional<CodexUsageFetcher::AuthCredentials> CodexUsageFetcher::ReadAuthCredentials(
    const std::wstring& authPath,
    std::wstring* errorMessage) const {
    if (authPath.empty()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"Import an account first";
        }
        return std::nullopt;
    }
    const std::wstring& path = authPath;
    std::optional<std::string> jsonText = LoadFileUtf8(path, errorMessage);
    if (!jsonText.has_value()) {
        return std::nullopt;
    }

    jsonlite::Parser parser(*jsonText);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"auth.json parse failed: " + Utf8ToWide(parser.Error());
        }
        return std::nullopt;
    }

    const jsonlite::Value* tokens = root->Find("tokens");
    if (tokens != nullptr && !tokens->IsObject()) {
        tokens = nullptr;
    }

    // Flat CPA files identify the provider. Native Codex files omit "type".
    if (tokens == nullptr) {
        if (auto type = JsonStringField(&*root, "type"); type.has_value() && *type != "codex") {
            if (errorMessage != nullptr) {
                *errorMessage = L"auth.json type is not codex";
            }
            return std::nullopt;
        }
    }

    auto token = AuthStringField(tokens, *root, "access_token");
    if (!token.has_value()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"auth.json missing access_token";
        }
        return std::nullopt;
    }

    AuthCredentials credentials;
    credentials.authPath = path;
    credentials.accessToken = std::move(*token);

    if (auto accountId = AuthStringField(tokens, *root, "account_id"); accountId.has_value()) {
        credentials.accountId = std::move(*accountId);
    }
    if (auto idToken = AuthStringField(tokens, *root, "id_token"); idToken.has_value()) {
        credentials.idToken = std::move(*idToken);
    }
    if (auto refreshToken = AuthStringField(tokens, *root, "refresh_token"); refreshToken.has_value()) {
        credentials.refreshToken = std::move(*refreshToken);
    }

    return credentials;
}

bool CodexUsageFetcher::RefreshAuthCredentials(AuthCredentials* credentials, std::wstring* errorMessage) const {
    if (credentials == nullptr || credentials->refreshToken.empty()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"missing refresh_token";
        }
        return false;
    }

    const std::string body =
        std::string("{\"client_id\":\"app_EMoamEEZ73f0CkXaXp7hrann\",")
        + "\"grant_type\":\"refresh_token\","
        + "\"refresh_token\":\"" + EscapeJsonString(credentials->refreshToken) + "\","
        + "\"scope\":\"openid profile email offline_access\"}";

    std::vector<std::wstring> headers = {
        L"Content-Type: application/json",
        L"Accept: application/json",
    };

    std::optional<std::string> response = HttpExchange(
        L"CodexUsageBar/0.1",
        L"auth.openai.com",
        L"/oauth/token",
        L"POST",
        headers,
        &body,
        errorMessage);
    if (!response.has_value()) {
        return false;
    }

    jsonlite::Parser parser(*response);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"token refresh JSON parse failed: " + Utf8ToWide(parser.Error());
        }
        return false;
    }

    const jsonlite::Value* accessToken = root->Find("access_token");
    auto access = accessToken != nullptr ? accessToken->AsString() : std::nullopt;
    if (!access.has_value() || access->empty()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"token refresh missing access_token";
        }
        return false;
    }

    credentials->accessToken = std::string(*access);

    if (const jsonlite::Value* idToken = root->Find("id_token"); idToken != nullptr) {
        if (auto id = idToken->AsString(); id.has_value() && !id->empty()) {
            credentials->idToken = std::string(*id);
        }
    }
    if (const jsonlite::Value* refreshToken = root->Find("refresh_token"); refreshToken != nullptr) {
        if (auto refresh = refreshToken->AsString(); refresh.has_value() && !refresh->empty()) {
            credentials->refreshToken = std::string(*refresh);
        }
    }

    // Best-effort persist so the next refresh and external tools see the new claims.
    PersistAuthCredentials(*credentials, errorMessage);
    return true;
}

bool CodexUsageFetcher::PersistAuthCredentials(
    const AuthCredentials& credentials,
    std::wstring* errorMessage) const {
    if (credentials.authPath.empty()) {
        return false;
    }

    std::optional<std::string> jsonText = LoadFileUtf8(credentials.authPath, errorMessage);
    if (!jsonText.has_value()) {
        return false;
    }

    std::string updated = *jsonText;
    bool changed = false;
    if (!credentials.accessToken.empty()) {
        changed = ReplaceJsonStringField(&updated, "access_token", credentials.accessToken) || changed;
    }
    if (!credentials.idToken.empty()) {
        changed = ReplaceJsonStringField(&updated, "id_token", credentials.idToken) || changed;
    }
    if (!credentials.refreshToken.empty()) {
        changed = ReplaceJsonStringField(&updated, "refresh_token", credentials.refreshToken) || changed;
    }
    // CPA export keeps access-token expiry in root "expired". Native files omit it.
    if (auto exp = JwtExpUnixSeconds(credentials.accessToken); exp.has_value()) {
        const std::string expired = UnixToUtcIso8601(*exp);
        if (!expired.empty()) {
            ReplaceJsonStringField(&updated, "expired", expired);
        }
    }
    // last_refresh may be ISO string at root.
    if (!ReplaceJsonStringField(&updated, "last_refresh", CurrentUtcIso8601())) {
        // optional field
    }

    if (!changed) {
        return false;
    }
    return WriteFileUtf8(credentials.authPath, updated, errorMessage);
}

std::optional<std::string> CodexUsageFetcher::LoadFileUtf8(const std::wstring& path, std::wstring* errorMessage) const {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (errorMessage != nullptr) {
            *errorMessage = L"cannot open " + path;
        }
        return std::nullopt;
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

bool CodexUsageFetcher::WriteFileUtf8(
    const std::wstring& path,
    const std::string& content,
    std::wstring* errorMessage) const {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        if (errorMessage != nullptr) {
            *errorMessage = L"cannot write " + path;
        }
        return false;
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!output) {
        if (errorMessage != nullptr) {
            *errorMessage = L"failed writing " + path;
        }
        return false;
    }
    return true;
}

std::optional<std::string> CodexUsageFetcher::HttpGetUsageJson(
    const AuthCredentials& credentials,
    std::wstring* errorMessage) const {
    auto headers = BuildCodexAuthHeaders(credentials.accessToken, credentials.accountId, false);
    headers.push_back(L"Cache-Control: no-cache");
    headers.push_back(L"Pragma: no-cache");
    return HttpGetJson(
        L"CodexUsageBar/0.1",
        L"chatgpt.com",
        L"/backend-api/wham/usage",
        headers,
        errorMessage);
}

std::optional<std::string> CodexUsageFetcher::HttpGetRateLimitResetCreditsJson(
    const AuthCredentials& credentials,
    std::wstring* errorMessage) const {
    auto headers = BuildCodexAuthHeaders(credentials.accessToken, credentials.accountId, true);
    headers.push_back(L"Cache-Control: no-cache");
    headers.push_back(L"Pragma: no-cache");
    return HttpGetJson(
        L"CodexUsageBar/0.1",
        L"chatgpt.com",
        L"/backend-api/wham/rate-limit-reset-credits",
        headers,
        errorMessage);
}

bool CodexUsageFetcher::HttpPostConsumeRateLimitResetCredit(
    const AuthCredentials& credentials,
    const std::wstring& redeemRequestId,
    std::wstring* errorMessage) const {
    // Body must be UTF-8 JSON. redeemRequestId is expected to be ASCII UUID text.
    std::string body = "{\"redeem_request_id\":\"";
    for (wchar_t ch : redeemRequestId) {
        if (ch >= 32 && ch < 127 && ch != L'"' && ch != L'\\') {
            body.push_back(static_cast<char>(ch));
        }
    }
    body += "\"}";

    std::vector<std::wstring> headers = BuildCodexAuthHeaders(
        credentials.accessToken, credentials.accountId, true);
    headers.push_back(L"Content-Type: application/json");
    // Write path mirrors the official CLI user agent used by Quotio Desktop.
    headers.push_back(L"User-Agent: codex_cli_rs/0.76.0 (Windows; x86_64) CodexUsageBar");

    std::optional<std::string> response = HttpExchange(
        L"CodexUsageBar/0.1",
        L"chatgpt.com",
        L"/backend-api/wham/rate-limit-reset-credits/consume",
        L"POST",
        headers,
        &body,
        errorMessage);
    return response.has_value();
}

std::optional<std::string> CodexUsageFetcher::HttpGetLatestReleaseJson(std::wstring* errorMessage) const {
    return HttpGetJson(
        L"CodexUsageBar/0.1",
        L"api.github.com",
        L"/repos/luodaoyi/codex-useage-win/releases/latest",
        {
            L"Accept: application/vnd.github+json",
            L"X-GitHub-Api-Version: 2022-11-28",
            L"User-Agent: CodexUsageBar"
        },
        errorMessage);
}

std::optional<std::string> CodexUsageFetcher::HttpGetCodexRadarMetricsJson(
    const std::wstring& host,
    const wchar_t* path,
    std::wstring* errorMessage) const {
    return HttpGetJson(
        L"CodexUsageBar/0.1", host,
        path != nullptr ? path : L"/data/codex-four-task-results.json",
        {
            L"Accept: application/json",
            L"Cache-Control: no-cache",
            L"User-Agent: CodexUsageBar"
        },
        errorMessage);
}

UsageSnapshot CodexUsageFetcher::ParseUsageJson(const std::string& jsonText, std::wstring* errorMessage) const {
    UsageSnapshot snapshot;

    jsonlite::Parser parser(jsonText);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"usage JSON parse failed: " + Utf8ToWide(parser.Error());
        }
        return snapshot;
    }

    const jsonlite::Value* email = root->Find("email");
    const jsonlite::Value* planType = root->Find("plan_type");
    const jsonlite::Value* rateLimit = root->Find("rate_limit");
    const jsonlite::Value* primaryWindow = rateLimit != nullptr ? rateLimit->Find("primary_window") : nullptr;
    const jsonlite::Value* secondaryWindow = rateLimit != nullptr ? rateLimit->Find("secondary_window") : nullptr;

    UsageWindow primary;
    UsageWindow secondary;
    ExtractWindow(primaryWindow, &primary);
    ExtractWindow(secondaryWindow, &secondary);
    AssignRateLimitWindows(primary, secondary, &snapshot);
    if (!snapshot.fiveHour.available && !snapshot.weekly.available) {
        if (errorMessage != nullptr) {
            *errorMessage = L"usage payload missing rate_limit windows";
        }
        return snapshot;
    }

    if (auto emailString = email != nullptr ? email->AsString() : std::nullopt; emailString.has_value()) {
        snapshot.email = Utf8ToWide(std::string(*emailString));
    }
    if (auto planTypeString = planType != nullptr ? planType->AsString() : std::nullopt; planTypeString.has_value()) {
        snapshot.planType = Utf8ToWide(std::string(*planTypeString));
    }

    snapshot.success = true;
    return snapshot;
}

void CodexUsageFetcher::EnrichSubscriptionFromIdToken(
    UsageSnapshot* snapshot,
    const std::string& idToken) const {
    if (snapshot == nullptr || idToken.empty()) {
        return;
    }

    // Always clear previous plan period so a failed re-parse cannot keep stale dates.
    snapshot->hasPlanStart = false;
    snapshot->hasPlanUntil = false;
    snapshot->planStartUnixSeconds = 0;
    snapshot->planUntilUnixSeconds = 0;

    std::optional<std::string> payloadJson = DecodeJwtPayloadJson(idToken);
    if (!payloadJson.has_value()) {
        return;
    }

    jsonlite::Parser parser(*payloadJson);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        return;
    }

    // Prefer nested OpenAI auth claim; also accept root-level aliases if present.
    const jsonlite::Value* auth = root->Find("https://api.openai.com/auth");
    const jsonlite::Value* claimRoot = auth != nullptr ? auth : &*root;

    if (auto plan = claimRoot->Find("chatgpt_plan_type") != nullptr
            ? claimRoot->Find("chatgpt_plan_type")->AsString()
            : std::nullopt;
        plan.has_value() && !plan->empty()) {
        // Live claim wins over usage payload for plan label when present.
        snapshot->planType = Utf8ToWide(std::string(*plan));
    }

    if (auto email = root->Find("email") != nullptr ? root->Find("email")->AsString() : std::nullopt;
        email.has_value() && !email->empty()) {
        snapshot->email = Utf8ToWide(std::string(*email));
    }

    if (auto start = claimRoot->Find("chatgpt_subscription_active_start") != nullptr
            ? claimRoot->Find("chatgpt_subscription_active_start")->AsString()
            : std::nullopt;
        start.has_value()) {
        if (auto unix = ParseIso8601UnixSeconds(std::string(*start)); unix.has_value()) {
            snapshot->planStartUnixSeconds = *unix;
            snapshot->hasPlanStart = true;
        }
    }

    if (auto until = claimRoot->Find("chatgpt_subscription_active_until") != nullptr
            ? claimRoot->Find("chatgpt_subscription_active_until")->AsString()
            : std::nullopt;
        until.has_value()) {
        if (auto unix = ParseIso8601UnixSeconds(std::string(*until)); unix.has_value()) {
            snapshot->planUntilUnixSeconds = *unix;
            snapshot->hasPlanUntil = true;
        }
    }
}

RateLimitResetCreditsInfo CodexUsageFetcher::ParseRateLimitResetCreditsJson(
    const std::string& jsonText,
    std::wstring* errorMessage) const {
    RateLimitResetCreditsInfo info;

    jsonlite::Parser parser(jsonText);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"reset credits JSON parse failed: " + Utf8ToWide(parser.Error());
        }
        return info;
    }

    const jsonlite::Value* availableCountNode = root->Find("available_count");
    auto availableCount = availableCountNode != nullptr ? availableCountNode->AsInt() : std::nullopt;
    if (!availableCount.has_value() || *availableCount < 0) {
        if (errorMessage != nullptr) {
            *errorMessage = L"reset credits payload missing available_count";
        }
        return info;
    }
    info.availableCount = *availableCount;

    const long long nowUnix = static_cast<long long>(std::time(nullptr));
    const jsonlite::Value* creditsNode = root->Find("credits");
    if (const auto* credits = creditsNode != nullptr ? creditsNode->AsArray() : nullptr; credits != nullptr) {
        for (const jsonlite::Value& creditNode : *credits) {
            const jsonlite::Value* statusNode = creditNode.Find("status");
            auto status = statusNode != nullptr ? statusNode->AsString() : std::nullopt;
            if (!status.has_value() || *status != "available") {
                continue;
            }

            RateLimitResetCredit credit;
            credit.status = L"available";

            if (auto id = creditNode.Find("id") != nullptr ? creditNode.Find("id")->AsString() : std::nullopt;
                id.has_value()) {
                credit.id = Utf8ToWide(std::string(*id));
            }
            if (auto resetType = creditNode.Find("reset_type") != nullptr
                    ? creditNode.Find("reset_type")->AsString()
                    : std::nullopt;
                resetType.has_value()) {
                credit.resetType = Utf8ToWide(std::string(*resetType));
            }
            if (auto title = creditNode.Find("title") != nullptr ? creditNode.Find("title")->AsString() : std::nullopt;
                title.has_value()) {
                credit.title = Utf8ToWide(std::string(*title));
            }
            if (auto description = creditNode.Find("description") != nullptr
                    ? creditNode.Find("description")->AsString()
                    : std::nullopt;
                description.has_value()) {
                credit.description = Utf8ToWide(std::string(*description));
            }
            if (auto grantedAt = creditNode.Find("granted_at") != nullptr
                    ? creditNode.Find("granted_at")->AsString()
                    : std::nullopt;
                grantedAt.has_value()) {
                if (auto unix = ParseIso8601UnixSeconds(std::string(*grantedAt)); unix.has_value()) {
                    credit.grantedAtUnixSeconds = *unix;
                }
            }

            const jsonlite::Value* expiresAtNode = creditNode.Find("expires_at");
            if (expiresAtNode != nullptr && !expiresAtNode->IsNull()) {
                if (auto expiresAt = expiresAtNode->AsString(); expiresAt.has_value()) {
                    if (auto unix = ParseIso8601UnixSeconds(std::string(*expiresAt)); unix.has_value()) {
                        credit.hasExpiry = true;
                        credit.expiresAtUnixSeconds = *unix;
                    }
                }
            }

            if (credit.hasExpiry && credit.expiresAtUnixSeconds <= nowUnix) {
                continue;
            }

            info.availableCredits.push_back(std::move(credit));
        }
    }

    std::sort(info.availableCredits.begin(), info.availableCredits.end(),
        [](const RateLimitResetCredit& lhs, const RateLimitResetCredit& rhs) {
            if (lhs.hasExpiry != rhs.hasExpiry) {
                return lhs.hasExpiry && !rhs.hasExpiry;
            }
            if (lhs.hasExpiry && rhs.hasExpiry && lhs.expiresAtUnixSeconds != rhs.expiresAtUnixSeconds) {
                return lhs.expiresAtUnixSeconds < rhs.expiresAtUnixSeconds;
            }
            return lhs.id < rhs.id;
        });

    // Prefer locally filtered inventory count when the list is present.
    if (!info.availableCredits.empty() || creditsNode != nullptr) {
        info.availableCount = static_cast<int>(info.availableCredits.size());
    }

    if (!info.availableCredits.empty() && info.availableCredits.front().hasExpiry) {
        info.hasNextExpiry = true;
        info.nextExpiresAtUnixSeconds = info.availableCredits.front().expiresAtUnixSeconds;
    }

    info.fetched = true;
    return info;
}

ReleaseVersionInfo CodexUsageFetcher::ParseLatestReleaseJson(const std::string& jsonText, std::wstring* errorMessage) const {
    ReleaseVersionInfo info;

    jsonlite::Parser parser(jsonText);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"latest release JSON parse failed: " + Utf8ToWide(parser.Error());
        }
        return info;
    }

    const jsonlite::Value* tagName = root->Find("tag_name");
    auto tag = tagName != nullptr ? tagName->AsString() : std::nullopt;
    if (!tag.has_value() || tag->empty()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"latest release payload missing tag_name";
        }
        return info;
    }

    info.latestTag = Utf8ToWide(std::string(*tag));
    info.success = true;
    return info;
}

ModelIqSnapshot CodexUsageFetcher::ParseModelIqJson(const std::string& jsonText, std::wstring* errorMessage) const {
    ModelIqSnapshot snapshot;

    // codexradar.com serves the SPA HTML page for unknown paths; detect it before parsing
    // so the user sees a clear error instead of a JSON "parse failed on '<'" message.
    if (const size_t firstChar = jsonText.find_first_not_of(" \t\r\n");
        firstChar != std::string::npos && jsonText[firstChar] == '<') {
        if (errorMessage != nullptr) {
            *errorMessage = L"CodexRadar returned HTML instead of JSON (endpoint likely removed)";
        }
        return snapshot;
    }

    jsonlite::Parser parser(jsonText);
    std::optional<jsonlite::Value> root = parser.Parse();
    if (!root.has_value()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"CodexRadar JSON parse failed: " + Utf8ToWide(parser.Error());
        }
        return snapshot;
    }

    const jsonlite::Value* schemaNode = root->Find("schema");
    const auto schema = schemaNode != nullptr ? schemaNode->AsString() : std::nullopt;
    const jsonlite::Value* weights = root->Find("task_weights");
    const jsonlite::Value* protocolNode = root->Find("protocol");
    const jsonlite::Value* maxNode = root->Find("score_max");
    if (schema != "codex-four-task-results/1"
        || protocolNode == nullptr || protocolNode->AsString() != "codex-four-weighted-150-v2"
        || maxNode == nullptr || maxNode->AsNumber() != 150.0 || weights == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = L"CodexRadar four-task scoring contract mismatch";
        }
        return snapshot;
    }
    if (const jsonlite::Value* at = root->Find("score_snapshot_at"); at != nullptr) {
        if (const auto text = at->AsString(); text.has_value()) {
            snapshot.updatedAt = Utf8ToWide(std::string(*text));
        }
    }
    if (const jsonlite::Value* round = root->Find("round_id"); round != nullptr) {
        if (const auto text = round->AsString(); text.has_value()) {
            snapshot.benchmarkId = Utf8ToWide(std::string(*text));
        }
    }

    const jsonlite::Value* pointsNode = root->Find("rows");
    const jsonlite::Value::Array* points = pointsNode != nullptr ? pointsNode->AsArray() : nullptr;
    if (points == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = L"CodexRadar payload missing rows";
        }
        return snapshot;
    }

    std::map<std::wstring, ModelIqScore> uniqueScores;
    for (const jsonlite::Value& point : *points) {
        if (!point.IsObject()) {
            continue;
        }
        ModelIqScore score;
        if (!FillModelIqScoreFromFourTasks(point, *weights, root->Find("score_snapshot_at"), &score)
            || score.model.find(L"gpt-") != 0) {
            continue;
        }
        const std::wstring key = ModelIqDedupKey(score);
        if (key.empty() || uniqueScores.find(key) != uniqueScores.end()) {
            continue;
        }
        uniqueScores.emplace(key, std::move(score));
    }

    snapshot.scores.reserve(uniqueScores.size());
    for (auto& entry : uniqueScores) {
        snapshot.scores.push_back(std::move(entry.second));
    }
    std::sort(snapshot.scores.begin(), snapshot.scores.end(),
        [](const ModelIqScore& lhs, const ModelIqScore& rhs) {
            if (lhs.score != rhs.score) {
                return lhs.score > rhs.score;
            }
            return lhs.label < rhs.label;
        });

    if (snapshot.scores.empty()) {
        if (errorMessage != nullptr) {
            *errorMessage = L"CodexRadar rows have no GPT scores";
        }
        return snapshot;
    }

    snapshot.success = true;
    return snapshot;
}

std::optional<std::string> NetHttps(
    const std::wstring& host,
    const std::wstring& path,
    const std::wstring& method,
    const std::vector<std::wstring>& headers,
    const std::string* body,
    std::wstring* errorMessage) {
    return HttpExchange(L"CodexUsageBar", host, path, method, headers, body, errorMessage);
}
