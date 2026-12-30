#define UNICODE
#define _UNICODE

#include <windows.h>
#include <objidl.h>
#include <winhttp.h>
#include <gdiplus.h>
#include <commdlg.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <iomanip>
#include <locale>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comdlg32.lib")

using namespace Gdiplus;

// AUREUS — lightweight currency widget.
// No third-party libraries. Network and disk operations run outside the UI thread.

#define IDM_BASE_BYN    1001
#define IDM_BASE_USD    1002
#define IDM_BASE_EUR    1003
#define IDM_BASE_RUB    1004
#define IDM_BASE_CNY    1005
#define IDM_COLOR       1010
#define IDM_REFRESH     1011
#define IDM_LOCK        1012
#define IDM_EXIT        1013

#define WM_UPDATE_DONE  (WM_APP + 1)

namespace {

constexpr int kWidgetWidth = 286;
constexpr UINT_PTR kRefreshTimerId = 1;
constexpr UINT kRefreshIntervalMs = 10 * 60 * 1000; // 10 minutes
constexpr DWORD kHttpTimeoutMs = 4000;
constexpr size_t kMaxHttpResponseBytes = 1024 * 1024;
constexpr size_t kMaxCacheBytes = 64 * 1024;

const std::array<std::wstring, 5> kCurrencies = {
    L"USD", L"EUR", L"RUB", L"CNY", L"BYN"
};

// Official NBRB rates are normalized to BYN per ONE unit here.
// Belarusbank quotes are stored in the displayed quote units:
// USD/EUR = 1 unit, RUB = 100 units, CNY = 10 units.
struct RatePair {
    double buy = 0.0;
    double sell = 0.0;
    bool valid = false;
};

struct RatesSnapshot {
    std::map<std::wstring, double> nbrbToBYN;
    std::map<std::wstring, RatePair> bankRatesBYN;
    std::string officialDate;         // YYYY-MM-DD from NBRB
    std::wstring nbrbFetchedAt;       // Local YYYY-MM-DD HH:MM
    std::wstring bankFetchedAt;       // Local YYYY-MM-DD HH:MM
    std::wstring lastSuccessTime;     // Local HH:MM
    std::wstring status = L"Ожидание данных";
};

struct RowData {
    std::wstring leftLabel;
    std::wstring rightValue;
};

struct Config {
    std::wstring baseCurrency = L"BYN";
    COLORREF textColor = RGB(245, 245, 245);
    int posX = 100;
    int posY = 100;
    bool expanded = false;
    bool locked = false;
} g_cfg;

std::mutex g_dataMutex;
RatesSnapshot g_rates;
bool g_isLoading = true;
std::atomic<bool> g_updateInProgress{ false };
std::atomic<bool> g_appClosing{ false };
std::atomic<HWND> g_hwnd{ nullptr };
std::thread g_worker;

std::wstring g_iniPath;
std::wstring g_cachePath;
RECT g_toggleBtnRect = { 0, 0, 0, 0 };

// -----------------------------------------------------------------------------
// Small, allocation-light JSON readers. They intentionally support the JSON
// primitives used by the two APIs and by AUREUS's own cache; no JSON framework
// is required for this tiny widget.
// -----------------------------------------------------------------------------

bool IsJsonSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool ReadJsonString(const std::string& json, size_t quotePos,
                    std::string& value, size_t& afterPos) {
    value.clear();
    if (quotePos >= json.size() || json[quotePos] != '"') return false;

    for (size_t i = quotePos + 1; i < json.size(); ++i) {
        char c = json[i];
        if (c == '"') {
            afterPos = i + 1;
            return true;
        }
        if (c == '\\') {
            if (++i >= json.size()) return false;
            const char e = json[i];
            switch (e) {
            case '"': value.push_back('"'); break;
            case '\\': value.push_back('\\'); break;
            case '/': value.push_back('/'); break;
            case 'b': value.push_back('\b'); break;
            case 'f': value.push_back('\f'); break;
            case 'n': value.push_back('\n'); break;
            case 'r': value.push_back('\r'); break;
            case 't': value.push_back('\t'); break;
            case 'u':
                // API field names and values we read are ASCII. Skip a valid
                // escaped Unicode code point rather than mis-reading the string.
                if (i + 4 >= json.size()) return false;
                i += 4;
                value.push_back('?');
                break;
            default: return false;
            }
        } else {
            value.push_back(c);
        }
    }
    return false;
}

bool FindJsonValueStart(const std::string& json, const std::string& key,
                        size_t& valuePos) {
    size_t i = 0;
    while (i < json.size()) {
        if (json[i] != '"') {
            ++i;
            continue;
        }

        std::string token;
        size_t after = 0;
        if (!ReadJsonString(json, i, token, after)) return false;
        i = after;

        size_t p = i;
        while (p < json.size() && IsJsonSpace(json[p])) ++p;
        if (token == key && p < json.size() && json[p] == ':') {
            ++p;
            while (p < json.size() && IsJsonSpace(json[p])) ++p;
            valuePos = p;
            return p < json.size();
        }
    }
    return false;
}

bool FindJsonNumber(const std::string& json, const std::string& key,
                    double& value) {
    size_t p = 0;
    if (!FindJsonValueStart(json, key, p) || p >= json.size()) return false;

    // Accept both JSON numbers and APIs that serialize numeric values as strings.
    std::string quotedNumber;
    const char* begin = nullptr;
    size_t allowedEnd = json.size();
    if (json[p] == '"') {
        size_t after = 0;
        if (!ReadJsonString(json, p, quotedNumber, after)) return false;
        begin = quotedNumber.c_str();
        allowedEnd = quotedNumber.size();
    } else {
        if (json[p] == '{' || json[p] == '[' || json[p] == 'n' ||
            json[p] == 't' || json[p] == 'f') return false;
        begin = json.c_str() + p;
    }

    char* end = nullptr;
    const double parsed = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(parsed)) return false;

    if (json[p] == '"') {
        while (*end && IsJsonSpace(*end)) ++end;
        if (static_cast<size_t>(end - begin) != allowedEnd) return false;
    } else {
        const size_t endPos = static_cast<size_t>(end - json.c_str());
        if (endPos < json.size() && !(IsJsonSpace(json[endPos]) ||
            json[endPos] == ',' || json[endPos] == '}' || json[endPos] == ']'))
            return false;
    }

    value = parsed;
    return true;
}

bool FindJsonString(const std::string& json, const std::string& key,
                    std::string& value) {
    size_t p = 0;
    if (!FindJsonValueStart(json, key, p)) return false;
    size_t after = 0;
    return ReadJsonString(json, p, value, after);
}

size_t FindMatchingObjectEnd(const std::string& json, size_t start) {
    if (start >= json.size() || json[start] != '{') return std::string::npos;
    int depth = 0;
    bool inString = false;
    bool escaped = false;

    for (size_t i = start; i < json.size(); ++i) {
        const char c = json[i];
        if (inString) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') inString = false;
            continue;
        }
        if (c == '"') inString = true;
        else if (c == '{') ++depth;
        else if (c == '}') {
            --depth;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

bool ExtractNbrbRate(const std::string& json, const std::string& currency,
                     double& perUnitBYN, std::string& rateDate) {
    size_t searchPos = 0;
    while ((searchPos = json.find("\"Cur_Abbreviation\"", searchPos)) != std::string::npos) {
        const size_t objectStart = json.rfind('{', searchPos);
        if (objectStart == std::string::npos) return false;
        const size_t objectEnd = FindMatchingObjectEnd(json, objectStart);
        if (objectEnd == std::string::npos) return false;

        const std::string object = json.substr(objectStart, objectEnd - objectStart + 1);
        std::string abbreviation;
        if (FindJsonString(object, "Cur_Abbreviation", abbreviation) &&
            abbreviation == currency) {
            double officialRate = 0.0;
            double scale = 0.0;
            std::string date;
            if (!FindJsonNumber(object, "Cur_OfficialRate", officialRate) ||
                !FindJsonNumber(object, "Cur_Scale", scale) ||
                !FindJsonString(object, "Date", date) ||
                officialRate <= 0.0 || scale <= 0.0) {
                return false;
            }
            const double normalized = officialRate / scale;
            if (!std::isfinite(normalized) || normalized <= 0.0) return false;
            perUnitBYN = normalized;
            if (date.size() >= 10) rateDate = date.substr(0, 10);
            else rateDate.clear();
            return true;
        }
        searchPos = objectEnd + 1;
    }
    return false;
}

std::string JsonNumber(double value) {
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::setprecision(12) << value;
    return ss.str();
}

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) return L"";
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return L"";
    std::wstring result(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), &result[0], needed);
    return result;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) return "";
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), &result[0], needed, nullptr, nullptr);
    return result;
}

// -----------------------------------------------------------------------------
// Paths and configuration
// -----------------------------------------------------------------------------

std::wstring GetIniPath() {
    wchar_t buffer[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    std::wstring path(buffer);
    const size_t pos = path.find_last_of(L"\\/");
    return (pos != std::wstring::npos ? path.substr(0, pos + 1) : L"") + L"aureus.ini";
}

std::wstring GetCachePath() {
    wchar_t localAppData[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring folder(exe);
        const size_t pos = folder.find_last_of(L"\\/");
        if (pos != std::wstring::npos) folder.resize(pos + 1);
        return folder + L"aureus_rates.json";
    }

    std::wstring folder = localAppData;
    folder += L"\\AUREUS";
    if (!CreateDirectoryW(folder.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring fallback(exe);
        const size_t pos = fallback.find_last_of(L"\\/");
        if (pos != std::wstring::npos) fallback.resize(pos + 1);
        return fallback + L"aureus_rates.json";
    }
    return folder + L"\\aureus_rates.json";
}

void LoadConfig() {
    wchar_t baseBuf[16] = {};
    GetPrivateProfileStringW(L"Settings", L"Base", L"BYN", baseBuf, 16, g_iniPath.c_str());
    g_cfg.baseCurrency = baseBuf;
    if (g_cfg.baseCurrency != L"BYN" && g_cfg.baseCurrency != L"USD" &&
        g_cfg.baseCurrency != L"EUR" && g_cfg.baseCurrency != L"RUB" &&
        g_cfg.baseCurrency != L"CNY") {
        g_cfg.baseCurrency = L"BYN";
    }
    g_cfg.textColor = static_cast<COLORREF>(GetPrivateProfileIntW(
        L"Settings", L"Color", RGB(245, 245, 245), g_iniPath.c_str()));
    g_cfg.posX = GetPrivateProfileIntW(L"Settings", L"PosX", 100, g_iniPath.c_str());
    g_cfg.posY = GetPrivateProfileIntW(L"Settings", L"PosY", 100, g_iniPath.c_str());
    g_cfg.expanded = GetPrivateProfileIntW(L"Settings", L"Expanded", 0, g_iniPath.c_str()) != 0;
    g_cfg.locked = GetPrivateProfileIntW(L"Settings", L"Locked", 0, g_iniPath.c_str()) != 0;
}

void SaveConfig() {
    WritePrivateProfileStringW(L"Settings", L"Base", g_cfg.baseCurrency.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringW(L"Settings", L"Color", std::to_wstring(g_cfg.textColor).c_str(), g_iniPath.c_str());
    WritePrivateProfileStringW(L"Settings", L"PosX", std::to_wstring(g_cfg.posX).c_str(), g_iniPath.c_str());
    WritePrivateProfileStringW(L"Settings", L"PosY", std::to_wstring(g_cfg.posY).c_str(), g_iniPath.c_str());
    WritePrivateProfileStringW(L"Settings", L"Expanded", g_cfg.expanded ? L"1" : L"0", g_iniPath.c_str());
    WritePrivateProfileStringW(L"Settings", L"Locked", g_cfg.locked ? L"1" : L"0", g_iniPath.c_str());
}

// -----------------------------------------------------------------------------
// Persistent cache. It is written atomically, so a crash cannot leave a half-
// written JSON file in place of the last valid snapshot.
// -----------------------------------------------------------------------------

bool ReadSmallFile(const std::wstring& path, std::string& contents, size_t maxBytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        static_cast<unsigned long long>(size.QuadPart) > maxBytes) {
        CloseHandle(file);
        return false;
    }

    contents.resize(static_cast<size_t>(size.QuadPart));
    DWORD readBytes = 0;
    const BOOL ok = ReadFile(file, &contents[0], static_cast<DWORD>(contents.size()), &readBytes, nullptr);
    CloseHandle(file);
    if (!ok || readBytes != contents.size()) {
        contents.clear();
        return false;
    }
    return true;
}

bool GetObjectContent(const std::string& json, const std::string& key, std::string& object) {
    size_t p = 0;
    if (!FindJsonValueStart(json, key, p) || p >= json.size() || json[p] != '{') return false;
    const size_t end = FindMatchingObjectEnd(json, p);
    if (end == std::string::npos) return false;
    object = json.substr(p, end - p + 1);
    return true;
}

bool LoadCache(RatesSnapshot& snapshot) {
    std::string json;
    if (!ReadSmallFile(g_cachePath, json, kMaxCacheBytes)) return false;

    double version = 0.0;
    if (!FindJsonNumber(json, "version", version) || version != 1.0) return false;

    std::string officialObject;
    if (!GetObjectContent(json, "official", officialObject)) return false;

    const std::array<std::string, 4> codes = { "USD", "EUR", "RUB", "CNY" };
    for (const auto& code : codes) {
        double value = 0.0;
        if (FindJsonNumber(officialObject, code, value) && value > 0.0 && std::isfinite(value))
            snapshot.nbrbToBYN[Utf8ToWide(code)] = value;
    }
    snapshot.nbrbToBYN[L"BYN"] = 1.0;

    std::string bankObject;
    if (GetObjectContent(json, "bank", bankObject)) {
        for (const auto& code : codes) {
            std::string currencyObject;
            if (!GetObjectContent(bankObject, code, currencyObject)) continue;
            double buy = 0.0, sell = 0.0;
            if (FindJsonNumber(currencyObject, "buy", buy) &&
                FindJsonNumber(currencyObject, "sell", sell) &&
                buy > 0.0 && sell > 0.0 && std::isfinite(buy) && std::isfinite(sell)) {
                snapshot.bankRatesBYN[Utf8ToWide(code)] = { buy, sell, true };
            }
        }
    }

    FindJsonString(json, "officialDate", snapshot.officialDate);
    std::string sourceTime;
    if (FindJsonString(json, "nbrbFetchedAt", sourceTime)) snapshot.nbrbFetchedAt = Utf8ToWide(sourceTime);
    sourceTime.clear();
    if (FindJsonString(json, "bankFetchedAt", sourceTime)) snapshot.bankFetchedAt = Utf8ToWide(sourceTime);
    std::string updatedAt;
    if (FindJsonString(json, "lastSuccess", updatedAt)) {
        // Cache contains a local timestamp. Keep the compact display component.
        if (updatedAt.size() >= 16) {
            const std::string hhmm = updatedAt.substr(11, 5);
            snapshot.lastSuccessTime = Utf8ToWide(hhmm);
        }
    }

    return snapshot.nbrbToBYN.size() > 1 || !snapshot.bankRatesBYN.empty();
}

bool SaveCache(const RatesSnapshot& snapshot) {
    std::ostringstream json;
    json.imbue(std::locale::classic());
    json << "{\n  \"version\": 1,\n";

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t timeBuffer[32] = {};
    swprintf_s(timeBuffer, L"%04u-%02u-%02u %02u:%02u:%02u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    json << "  \"lastSuccess\": \"" << WideToUtf8(timeBuffer) << "\",\n";
    json << "  \"officialDate\": \"" << snapshot.officialDate << "\",\n";
    json << "  \"nbrbFetchedAt\": \"" << WideToUtf8(snapshot.nbrbFetchedAt) << "\",\n";
    json << "  \"bankFetchedAt\": \"" << WideToUtf8(snapshot.bankFetchedAt) << "\",\n";

    json << "  \"official\": {";
    const std::array<std::wstring, 4> codes = { L"USD", L"EUR", L"RUB", L"CNY" };
    bool first = true;
    for (const auto& code : codes) {
        const auto it = snapshot.nbrbToBYN.find(code);
        if (it == snapshot.nbrbToBYN.end() || it->second <= 0.0) continue;
        json << (first ? "\n" : ",\n") << "    \"" << WideToUtf8(code)
             << "\": " << JsonNumber(it->second);
        first = false;
    }
    if (!first) json << '\n';
    json << "  },\n  \"bank\": {";

    first = true;
    for (const auto& code : codes) {
        const auto it = snapshot.bankRatesBYN.find(code);
        if (it == snapshot.bankRatesBYN.end() || !it->second.valid) continue;
        json << (first ? "\n" : ",\n") << "    \"" << WideToUtf8(code) << "\": {\"buy\": "
             << JsonNumber(it->second.buy) << ", \"sell\": "
             << JsonNumber(it->second.sell) << "}";
        first = false;
    }
    if (!first) json << '\n';
    json << "  }\n}\n";

    const std::string bytes = json.str();
    const std::wstring tempPath = g_cachePath + L".tmp";
    HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    const BOOL writeOk = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    const BOOL flushOk = writeOk && written == bytes.size() && FlushFileBuffers(file);
    CloseHandle(file);

    if (!flushOk) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    if (!MoveFileExW(tempPath.c_str(), g_cachePath.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// HTTP / API
// -----------------------------------------------------------------------------

struct HttpResponse {
    DWORD statusCode = 0;
    std::string body;
    bool ok = false;
};

HttpResponse HttpGet(HINTERNET session, const std::wstring& host,
                     const std::wstring& path) {
    HttpResponse result;
    HINTERNET connect = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!connect) return result;

    HINTERNET request = WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!request) {
        WinHttpCloseHandle(connect);
        return result;
    }

    const wchar_t* headers = L"Accept: application/json\r\nCache-Control: no-cache\r\n";
    BOOL sent = WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L),
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (sent && WinHttpReceiveResponse(request, nullptr)) {
        DWORD statusSize = sizeof(result.statusCode);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &result.statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

        if (result.statusCode >= 200 && result.statusCode < 300) {
            char buffer[8192];
            for (;;) {
                DWORD downloaded = 0;
                if (!WinHttpReadData(request, buffer, sizeof(buffer), &downloaded)) break;
                if (downloaded == 0) {
                    result.ok = true;
                    break;
                }
                if (result.body.size() + downloaded > kMaxHttpResponseBytes) {
                    result.body.clear();
                    break;
                }
                result.body.append(buffer, downloaded);
            }
            if (result.ok && result.body.empty()) result.ok = false;
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    return result;
}

bool IsPlausibleBankPair(double buy, double sell, double officialPerUnit,
                         double quoteUnits) {
    if (!std::isfinite(buy) || !std::isfinite(sell) || buy <= 0.0 || sell <= 0.0 ||
        officialPerUnit <= 0.0 || quoteUnits <= 0.0) return false;

    const double expected = officialPerUnit * quoteUnits;
    if (!std::isfinite(expected) || expected <= 0.0) return false;

    // Reject malformed API values (for example 0.036 instead of a quote per 100 RUB)
    // while allowing a deliberately wide margin around the official rate.
    if (buy < expected * 0.50 || buy > expected * 1.50 ||
        sell < expected * 0.50 || sell > expected * 1.50) return false;
    if (std::fabs(buy - sell) > expected * 0.35) return false;
    return true;
}

double QuoteUnits(const std::wstring& currency) {
    if (currency == L"RUB") return 100.0;
    if (currency == L"CNY") return 10.0;
    return 1.0;
}

bool NormalizeBankPair(double rawBuy, double rawSell, double officialPerUnit,
                       double quoteUnits, double& displayBuy, double& displaySell) {
    if (IsPlausibleBankPair(rawBuy, rawSell, officialPerUnit, quoteUnits)) {
        displayBuy = rawBuy;
        displaySell = rawSell;
        return true;
    }

    // Some bank feeds publish RUB/CNY per one unit, others per 100 RUB / 10 CNY.
    // Detect the per-unit form and normalize it to the units shown by the widget.
    if (quoteUnits > 1.0 &&
        IsPlausibleBankPair(rawBuy * quoteUnits, rawSell * quoteUnits,
                            officialPerUnit, quoteUnits)) {
        displayBuy = rawBuy * quoteUnits;
        displaySell = rawSell * quoteUnits;
        return true;
    }
    return false;
}

std::wstring FormatTimeNow() {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t buffer[8] = {};
    swprintf_s(buffer, L"%02u:%02u", st.wHour, st.wMinute);
    return buffer;
}

std::wstring FormatTimestampNow() {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t buffer[24] = {};
    swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buffer;
}

std::wstring ShortTimestamp(const std::wstring& timestamp) {
    // Input format: YYYY-MM-DD HH:MM. Include the year for older cache entries.
    if (timestamp.size() >= 16) {
        SYSTEMTIME now = {};
        GetLocalTime(&now);
        const std::wstring year = std::to_wstring(now.wYear);
        const std::wstring date = timestamp.substr(8, 2) + L"." + timestamp.substr(5, 2);
        if (timestamp.substr(0, 4) != year)
            return date + L"." + timestamp.substr(0, 4) + L" " + timestamp.substr(11, 5);
        return date + L" " + timestamp.substr(11, 5);
    }
    return timestamp;
}

std::wstring FormatOfficialDate(const std::string& isoDate) {
    if (isoDate.size() < 10) return L"дата НБРБ неизвестна";
    const std::string formatted = isoDate.substr(8, 2) + "." +
        isoDate.substr(5, 2) + "." + isoDate.substr(0, 4);
    return Utf8ToWide(formatted);
}

void RenderWidget(HWND hwnd);

void FetchRatesWorker() {
    RatesSnapshot updated;
    {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        updated = g_rates; // Keep valid old values when one source is temporarily unavailable.
    }

    HINTERNET session = WinHttpOpen(L"AUREUS/3.0 (Windows currency widget)",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);

    if (session) {
        WinHttpSetTimeouts(session, kHttpTimeoutMs, kHttpTimeoutMs,
            kHttpTimeoutMs, kHttpTimeoutMs);

        int officialUpdated = 0;
        int bankUpdated = 0;

        // One lightweight request supplies all official daily rates, including their scales.
        const HttpResponse nbrb = HttpGet(session, L"api.nbrb.by", L"/exrates/rates?periodicity=0");
        if (nbrb.ok) {
            const std::array<std::string, 4> codes = { "USD", "EUR", "RUB", "CNY" };
            for (const auto& code : codes) {
                double perUnit = 0.0;
                std::string date;
                if (ExtractNbrbRate(nbrb.body, code, perUnit, date)) {
                    updated.nbrbToBYN[Utf8ToWide(code)] = perUnit;
                    if (!date.empty()) updated.officialDate = date;
                    ++officialUpdated;
                }
            }
            updated.nbrbToBYN[L"BYN"] = 1.0;
        }

        // Belarusbank card rates: USD, EUR, RUB. Values are quoted per display unit.
        const HttpResponse cards = HttpGet(session, L"belarusbank.by", L"/api/kurs_cards");
        if (cards.ok) {
            struct BankField { const char* code; const char* buyKey; const char* sellKey; double units; };
            const BankField fields[] = {
                { "USD", "USDCARD_in", "USDCARD_out", 1.0 },
                { "EUR", "EURCARD_in", "EURCARD_out", 1.0 },
                { "RUB", "RUBCARD_in", "RUBCARD_out", 100.0 }
            };
            for (const auto& field : fields) {
                double rawBuy = 0.0, rawSell = 0.0;
                double displayBuy = 0.0, displaySell = 0.0;
                const auto rateIt = updated.nbrbToBYN.find(Utf8ToWide(field.code));
                if (rateIt != updated.nbrbToBYN.end() &&
                    FindJsonNumber(cards.body, field.buyKey, rawBuy) &&
                    FindJsonNumber(cards.body, field.sellKey, rawSell) &&
                    NormalizeBankPair(rawBuy, rawSell, rateIt->second, field.units,
                                      displayBuy, displaySell)) {
                    updated.bankRatesBYN[Utf8ToWide(field.code)] = { displayBuy, displaySell, true };
                    ++bankUpdated;
                }
            }
        }

        // Belarusbank's branch feed is city-specific. Keep the source location explicit.
        const HttpResponse branches = HttpGet(session, L"belarusbank.by",
            L"/api/kursExchange?city=%D0%9C%D0%B8%D0%BD%D1%81%D0%BA");
        if (branches.ok) {
            double rawBuy = 0.0, rawSell = 0.0;
            double displayBuy = 0.0, displaySell = 0.0;
            const auto rateIt = updated.nbrbToBYN.find(L"CNY");
            if (rateIt != updated.nbrbToBYN.end() &&
                FindJsonNumber(branches.body, "CNY_in", rawBuy) &&
                FindJsonNumber(branches.body, "CNY_out", rawSell) &&
                NormalizeBankPair(rawBuy, rawSell, rateIt->second, 10.0,
                                  displayBuy, displaySell)) {
                updated.bankRatesBYN[L"CNY"] = { displayBuy, displaySell, true };
                ++bankUpdated;
            }
        }

        WinHttpCloseHandle(session);

        updated.nbrbToBYN[L"BYN"] = 1.0;
        const bool gotFreshData = officialUpdated > 0 || bankUpdated > 0;
        if (gotFreshData) {
            const std::wstring sourceTimestamp = FormatTimestampNow();
            if (officialUpdated > 0) updated.nbrbFetchedAt = sourceTimestamp;
            if (bankUpdated > 0) updated.bankFetchedAt = sourceTimestamp;
            updated.lastSuccessTime = FormatTimeNow();
            if (officialUpdated == 4 && bankUpdated == 4)
                updated.status = L"Обновлено";
            else
                updated.status = L"Частичное обновление";
            if (!SaveCache(updated))
                updated.status += L" · кэш не сохранён";
        } else {
            updated.status = L"Нет связи · сохранённые данные";
        }
    } else {
        updated.status = L"Нет связи · сохранённые данные";
    }

    updated.nbrbToBYN[L"BYN"] = 1.0;
    {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        g_rates = std::move(updated);
        g_isLoading = false;
    }

    const HWND target = g_hwnd.load();
    if (target && !g_appClosing.load()) PostMessageW(target, WM_UPDATE_DONE, 0, 0);
    g_updateInProgress.store(false);
}

void TriggerUpdate(HWND hwnd) {
    bool expected = false;
    if (!g_updateInProgress.compare_exchange_strong(expected, true)) return;

    // A previous worker may have finished but its std::thread still needs joining.
    if (g_worker.joinable()) g_worker.join();

    {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        g_isLoading = true;
        if (g_rates.nbrbToBYN.size() <= 1 && g_rates.bankRatesBYN.empty())
            g_rates.status = L"Получение курсов…";
        else
            g_rates.status = L"Обновление…";
    }
    RenderWidget(hwnd);
    g_worker = std::thread(FetchRatesWorker);
}

// -----------------------------------------------------------------------------
// Conversion / display
// -----------------------------------------------------------------------------

std::vector<std::wstring> GetDisplayList() {
    std::vector<std::wstring> list;
    for (const auto& currency : kCurrencies) {
        if (currency != g_cfg.baseCurrency) list.push_back(currency);
    }
    if (g_cfg.expanded) {
        list.push_back(g_cfg.baseCurrency);
    } else if (list.size() > 3) {
        list.resize(3);
    }
    return list;
}

bool HasUsableRates(const RatesSnapshot& rates) {
    return rates.nbrbToBYN.size() > 1 || !rates.bankRatesBYN.empty();
}

RowData FormatRateRow(const std::wstring& target, const std::wstring& base,
                      const RatesSnapshot& rates) {
    RowData row;
    const double targetUnits = QuoteUnits(target);
    row.leftLabel = std::to_wstring(static_cast<int>(targetUnits)) + L" " + target;

    // When BYN is selected, show real bank buy/sell quotes when available.
    // If the bank endpoint is unavailable, clearly identify the NBRB fallback.
    if (base == L"BYN" && target != L"BYN") {
        const auto bank = rates.bankRatesBYN.find(target);
        std::wostringstream ss;
        ss.imbue(std::locale::classic());
        ss << std::fixed << std::setprecision(2);
        if (bank != rates.bankRatesBYN.end() && bank->second.valid) {
            ss << bank->second.buy << L" / " << bank->second.sell << L" BYN";
        } else {
            const auto official = rates.nbrbToBYN.find(target);
            if (official == rates.nbrbToBYN.end()) {
                row.rightValue = L"-- BYN";
                return row;
            }
            ss << official->second * targetUnits << L" BYN · НБРБ";
        }
        row.rightValue = ss.str();
        return row;
    }

    // Cross-rates are always calculated from unrounded official NBRB values.
    // The fifth row shows the selected base currency against a reference currency.
    std::wstring actualBase = base;
    if (target == base) actualBase = (base == L"USD") ? L"BYN" : L"USD";

    const auto targetIt = rates.nbrbToBYN.find(target);
    const auto baseIt = rates.nbrbToBYN.find(actualBase);
    if (targetIt == rates.nbrbToBYN.end() || baseIt == rates.nbrbToBYN.end() ||
        targetIt->second <= 0.0 || baseIt->second <= 0.0) {
        row.rightValue = L"--";
        return row;
    }

    const double cross = (targetIt->second * targetUnits) / baseIt->second;
    if (!std::isfinite(cross)) {
        row.rightValue = L"--";
        return row;
    }

    std::wostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::fixed << std::setprecision(2) << cross << L" " << actualBase;
    row.rightValue = ss.str();
    if (target == base && base == L"BYN") row.rightValue += L" · НБРБ";
    return row;
}

// -----------------------------------------------------------------------------
// Widget rendering
// -----------------------------------------------------------------------------

void RenderWidget(HWND hwnd) {
    if (!hwnd) return;

    std::vector<RowData> rows;
    std::wstring lastUpdate;
    std::wstring status;
    std::string officialDate;
    std::wstring bankFetchedAt;
    bool loading = false;
    bool hasRates = false;
    RatesSnapshot snapshot;

    {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        snapshot = g_rates;
        lastUpdate = snapshot.lastSuccessTime;
        status = snapshot.status;
        officialDate = snapshot.officialDate;
        bankFetchedAt = snapshot.bankFetchedAt;
        loading = g_isLoading;
        hasRates = HasUsableRates(snapshot);
    }

    if (!hasRates && loading) {
        rows.push_back({ L"Загрузка курсов…", L"" });
    } else if (!hasRates) {
        rows.push_back({ L"Нет данных", L"Проверьте подключение" });
    } else {
        const auto list = GetDisplayList();
        for (const auto& currency : list)
            rows.push_back(FormatRateRow(currency, g_cfg.baseCurrency, snapshot));
    }

    const int rowHeight = 29;
    const int headerHeight = 26;
    const int statusHeight = 20;
    const int footerHeight = 25;
    const int paddingTop = 9;
    const int height = paddingTop + headerHeight +
        static_cast<int>(rows.size()) * rowHeight + statusHeight + footerHeight + 5;

    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return;
    HDC memoryDC = CreateCompatibleDC(screenDC);
    if (!memoryDC) {
        ReleaseDC(nullptr, screenDC);
        return;
    }

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kWidgetWidth;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) {
        if (bitmap) DeleteObject(bitmap);
        DeleteDC(memoryDC);
        ReleaseDC(nullptr, screenDC);
        return;
    }

    HGDIOBJ oldBitmap = SelectObject(memoryDC, bitmap);
    {
        Graphics graphics(memoryDC);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        graphics.Clear(Color(0, 0, 0, 0));

        const BYTE red = GetRValue(g_cfg.textColor);
        const BYTE green = GetGValue(g_cfg.textColor);
        const BYTE blue = GetBValue(g_cfg.textColor);

        GraphicsPath panel;
        const float radius = 14.0f;
        const float x = 1.5f, y = 1.5f;
        const float w = static_cast<float>(kWidgetWidth) - 3.0f;
        const float h = static_cast<float>(height) - 3.0f;
        panel.AddArc(x, y, radius, radius, 180, 90);
        panel.AddArc(x + w - radius, y, radius, radius, 270, 90);
        panel.AddArc(x + w - radius, y + h - radius, radius, radius, 0, 90);
        panel.AddArc(x, y + h - radius, radius, radius, 90, 90);
        panel.CloseFigure();

        SolidBrush background(Color(68, 12, 14, 18));
        graphics.FillPath(&background, &panel);
        Pen border(Color(195, red, green, blue), 1.5f);
        graphics.DrawPath(&border, &panel);

        FontFamily family(L"Segoe UI");
        Font headerFont(&family, 11, FontStyleRegular, UnitPixel);
        Font rowFont(&family, 14, FontStyleBold, UnitPixel);
        Font statusFont(&family, 9, FontStyleRegular, UnitPixel);
        SolidBrush dimBrush(Color(190, red, green, blue));
        SolidBrush textBrush(Color(255, red, green, blue));

        std::wstring leftHeader = L"AUREUS";
        if (!lastUpdate.empty()) leftHeader += L"  •  " + lastUpdate;
        graphics.DrawString(leftHeader.c_str(), -1, &headerFont,
            PointF(14.0f, 8.0f), &dimBrush);

        StringFormat rightFormat;
        rightFormat.SetAlignment(StringAlignmentFar);
        const std::wstring rightHeader = (g_cfg.baseCurrency == L"BYN")
            ? L"Покупка / продажа" : L"Справочно · НБРБ";
        graphics.DrawString(rightHeader.c_str(), -1, &headerFont,
            RectF(0, 8.0f, static_cast<float>(kWidgetWidth - 14), 18.0f),
            &rightFormat, &dimBrush);

        float currentY = static_cast<float>(paddingTop + headerHeight);
        for (const auto& row : rows) {
            graphics.DrawString(row.leftLabel.c_str(), -1, &rowFont,
                PointF(14.0f, currentY), &textBrush);
            if (!row.rightValue.empty()) {
                graphics.DrawString(row.rightValue.c_str(), -1, &rowFont,
                    RectF(0, currentY, static_cast<float>(kWidgetWidth - 14),
                        static_cast<float>(rowHeight)), &rightFormat, &textBrush);
            }
            currentY += rowHeight;
        }

        std::wstring statusLine = status;
        if (g_cfg.baseCurrency == L"BYN" && !bankFetchedAt.empty())
            statusLine += L"  ·  Банк " + ShortTimestamp(bankFetchedAt);
        if (!officialDate.empty())
            statusLine += L"  ·  НБРБ " + FormatOfficialDate(officialDate);
        StringFormat statusFormat;
        statusFormat.SetAlignment(StringAlignmentCenter);
        graphics.DrawString(statusLine.c_str(), -1, &statusFont,
            RectF(8.0f, static_cast<float>(height - footerHeight - statusHeight + 1),
                static_cast<float>(kWidgetWidth - 16), static_cast<float>(statusHeight)),
            &statusFormat, &dimBrush);

        g_toggleBtnRect = { 0, height - footerHeight, kWidgetWidth, height };
        StringFormat centerFormat;
        centerFormat.SetAlignment(StringAlignmentCenter);
        const std::wstring toggleText = g_cfg.expanded ? L"▲  Свернуть" : L"▼  Все 5 валют";
        graphics.DrawString(toggleText.c_str(), -1, &headerFont,
            RectF(0, static_cast<float>(height - footerHeight + 3),
                static_cast<float>(kWidgetWidth), static_cast<float>(footerHeight)),
            &centerFormat, &dimBrush);
    }

    POINT sourcePoint = { 0, 0 };
    SIZE windowSize = { kWidgetWidth, height };
    POINT destinationPoint = { g_cfg.posX, g_cfg.posY };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(hwnd, screenDC, &destinationPoint, &windowSize,
        memoryDC, &sourcePoint, 0, &blend, ULW_ALPHA);

    SelectObject(memoryDC, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memoryDC);
    ReleaseDC(nullptr, screenDC);
}

void PickColor(HWND hwnd) {
    static COLORREF customColors[16] = {};
    CHOOSECOLORW choice = {};
    choice.lStructSize = sizeof(choice);
    choice.hwndOwner = hwnd;
    choice.lpCustColors = customColors;
    choice.rgbResult = g_cfg.textColor;
    choice.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&choice)) {
        g_cfg.textColor = choice.rgbResult;
        SaveConfig();
        RenderWidget(hwnd);
    }
}

void ShowContextMenu(HWND hwnd, POINT point) {
    HMENU menu = CreatePopupMenu();
    HMENU baseMenu = CreatePopupMenu();
    if (!menu || !baseMenu) {
        if (menu) DestroyMenu(menu);
        if (baseMenu) DestroyMenu(baseMenu);
        return;
    }

    AppendMenuW(baseMenu, MF_STRING | (g_cfg.baseCurrency == L"BYN" ? MF_CHECKED : 0), IDM_BASE_BYN, L"BYN (Белорусский рубль)");
    AppendMenuW(baseMenu, MF_STRING | (g_cfg.baseCurrency == L"USD" ? MF_CHECKED : 0), IDM_BASE_USD, L"USD (Доллар США)");
    AppendMenuW(baseMenu, MF_STRING | (g_cfg.baseCurrency == L"EUR" ? MF_CHECKED : 0), IDM_BASE_EUR, L"EUR (Евро)");
    AppendMenuW(baseMenu, MF_STRING | (g_cfg.baseCurrency == L"RUB" ? MF_CHECKED : 0), IDM_BASE_RUB, L"RUB (Российский рубль)");
    AppendMenuW(baseMenu, MF_STRING | (g_cfg.baseCurrency == L"CNY" ? MF_CHECKED : 0), IDM_BASE_CNY, L"CNY (Китайский юань)");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(baseMenu), L"Переводить в...");
    AppendMenuW(menu, MF_STRING, IDM_COLOR, L"Цвет текста и рамки...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const bool updating = g_updateInProgress.load();
    AppendMenuW(menu, MF_STRING | (updating ? MF_GRAYED : 0), IDM_REFRESH,
        updating ? L"Обновление…" : L"Обновить сейчас");
    AppendMenuW(menu, MF_STRING | (g_cfg.locked ? MF_CHECKED : 0), IDM_LOCK, L"Зафиксировать положение");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Выход");

    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    static bool isDragging = false;
    static POINT dragOffset = { 0, 0 };

    switch (message) {
    case WM_CREATE:
        g_hwnd.store(hwnd);
        SetTimer(hwnd, kRefreshTimerId, kRefreshIntervalMs, nullptr);
        RenderWidget(hwnd); // Show cache immediately, before the network request.
        TriggerUpdate(hwnd);
        return 0;

    case WM_TIMER:
        if (wParam == kRefreshTimerId) TriggerUpdate(hwnd);
        return 0;

    case WM_UPDATE_DONE:
        RenderWidget(hwnd);
        return 0;

    case WM_LBUTTONDOWN: {
        POINT point = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
        if (PtInRect(&g_toggleBtnRect, point)) {
            g_cfg.expanded = !g_cfg.expanded;
            SaveConfig();
            RenderWidget(hwnd);
            return 0;
        }
        if (!g_cfg.locked) {
            isDragging = true;
            dragOffset = point;
            SetCapture(hwnd);
        }
        return 0;
    }

    case WM_MOUSEMOVE:
        if (isDragging) {
            POINT screenPoint = {};
            GetCursorPos(&screenPoint);
            g_cfg.posX = screenPoint.x - dragOffset.x;
            g_cfg.posY = screenPoint.y - dragOffset.y;
            SetWindowPos(hwnd, nullptr, g_cfg.posX, g_cfg.posY, 0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;

    case WM_LBUTTONUP:
        if (isDragging) {
            isDragging = false;
            ReleaseCapture();
            SaveConfig();
        }
        return 0;

    case WM_RBUTTONUP: {
        POINT point = {};
        GetCursorPos(&point);
        ShowContextMenu(hwnd, point);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_BASE_BYN: g_cfg.baseCurrency = L"BYN"; break;
        case IDM_BASE_USD: g_cfg.baseCurrency = L"USD"; break;
        case IDM_BASE_EUR: g_cfg.baseCurrency = L"EUR"; break;
        case IDM_BASE_RUB: g_cfg.baseCurrency = L"RUB"; break;
        case IDM_BASE_CNY: g_cfg.baseCurrency = L"CNY"; break;
        case IDM_COLOR:
            PickColor(hwnd);
            return 0;
        case IDM_REFRESH:
            TriggerUpdate(hwnd);
            return 0;
        case IDM_LOCK:
            g_cfg.locked = !g_cfg.locked;
            break;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            return 0;
        default:
            return 0;
        }
        SaveConfig();
        RenderWidget(hwnd);
        return 0;

    case WM_DESTROY:
        g_appClosing.store(true);
        g_hwnd.store(nullptr);
        KillTimer(hwnd, kRefreshTimerId);
        if (g_worker.joinable()) g_worker.join();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

} // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    GdiplusStartupInput gdiplusStartupInput;
    ULONG_PTR gdiplusToken = 0;
    if (GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, nullptr) != Ok)
        return 1;

    g_iniPath = GetIniPath();
    g_cachePath = GetCachePath();
    LoadConfig();

    // Load the last valid snapshot first. The widget can render immediately
    // while the fresh data request is running in the background.
    {
        RatesSnapshot cached;
        if (LoadCache(cached)) {
            cached.status = L"Сохранённые данные · проверка обновлений…";
            std::lock_guard<std::mutex> lock(g_dataMutex);
            g_rates = std::move(cached);
        }
    }

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = WndProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = L"AureusCurrencyWidget";

    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        GdiplusShutdown(gdiplusToken);
        return 1;
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW,
        windowClass.lpszClassName,
        L"AUREUS",
        WS_POPUP,
        g_cfg.posX, g_cfg.posY, kWidgetWidth, 190,
        nullptr, nullptr, instance, nullptr);

    if (!hwnd) {
        GdiplusShutdown(gdiplusToken);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);

    MSG message = {};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    if (g_worker.joinable()) g_worker.join();
    GdiplusShutdown(gdiplusToken);
    return static_cast<int>(message.wParam);
}
