#include "app_updater.h"
#include "shell_launch.h"
#include "com_ptr.h"

#include <shellapi.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <cctype>
#include <vector>

namespace {

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::wstring Utf8ToWide(const std::string& u8) {
    if (u8.empty()) return {};
    int need = MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), out.data(), need);
    return out;
}

bool ComputeFileSha256Hex(const std::wstring& path, std::string& outHex) {
    outHex.clear();
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;
    bool ok = false;
    if (CryptAcquireContextW(&hProv, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(hProv, CALG_SHA_256, 0, 0, &hHash)) {
            std::vector<BYTE> buf(65536);
            DWORD rd = 0;
            bool readOk = true;
            while (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr) && rd > 0) {
                if (!CryptHashData(hHash, buf.data(), rd, 0)) {
                    readOk = false;
                    break;
                }
            }
            if (readOk) {
                BYTE hash[32] = {};
                DWORD hLen = sizeof(hash);
                if (CryptGetHashParam(hHash, HP_HASHVAL, hash, &hLen, 0) && hLen == 32) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    outHex.reserve(64);
                    for (DWORD i = 0; i < 32; ++i) {
                        outHex.push_back(kHex[(hash[i] >> 4) & 0xF]);
                        outHex.push_back(kHex[hash[i] & 0xF]);
                    }
                    ok = true;
                }
            }
            CryptDestroyHash(hHash);
        }
        CryptReleaseContext(hProv, 0);
    }
    CloseHandle(hFile);
    return ok;
}

bool ExtractJsonStringAfter(const std::string& json, size_t startPos, size_t endPos,
                            const char* key, std::string& outVal) {
    outVal.clear();
    std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat, startPos);
    if (p == std::string::npos || p >= endPos) return false;
    p += pat.size();
    while (p < endPos && (json[p] == ' ' || json[p] == '\t' || json[p] == ':')) ++p;
    if (p >= endPos || json[p] != '"') return false;
    ++p;
    while (p < endPos) {
        char c = json[p++];
        if (c == '\\' && p < endPos) {
            char esc = json[p++];
            if (esc == 'n') outVal.push_back('\n');
            else if (esc == 'r') outVal.push_back('\r');
            else if (esc == 't') outVal.push_back('\t');
            else if (esc == 'u' && p + 4 <= endPos) p += 4;
            else outVal.push_back(esc);
        } else if (c == '"') {
            return true;
        } else {
            outVal.push_back(c);
        }
    }
    return false;
}

std::string CleanMarkdownNotes(const std::string& md) {
    std::string out;
    out.reserve(md.size());
    size_t i = 0;
    while (i < md.size()) {
        if (md[i] == '*' && i + 1 < md.size() && md[i + 1] == '*') {
            i += 2;
            continue;
        }
        if (md[i] == '#' && (i == 0 || md[i - 1] == '\n')) {
            while (i < md.size() && (md[i] == '#' || md[i] == ' ')) ++i;
            continue;
        }
        if (md[i] == '\n' && (out.empty() || out.back() != '\r')) {
            out += "\r\n";
            ++i;
            continue;
        }
        out.push_back(md[i++]);
    }
    return out;
}

bool ParseLatestReleaseJson(const std::string& json, std::string& outTag,
                            std::string& outHtmlUrl, std::string& outBody, std::string& outSha256) {
    outTag.clear();
    outHtmlUrl.clear();
    outBody.clear();
    outSha256.clear();
    ExtractJsonStringAfter(json, 0, json.size(), "tag_name", outTag);
    ExtractJsonStringAfter(json, 0, json.size(), "html_url", outHtmlUrl);
    std::string rawBody;
    if (ExtractJsonStringAfter(json, 0, json.size(), "body", rawBody)) {
        outBody = CleanMarkdownNotes(rawBody);
    }

    size_t pos = 0;
    while (pos < json.size()) {
        size_t namePos = json.find("\"AnlikKlip.exe\"", pos);
        if (namePos == std::string::npos) break;

        size_t objStart = json.rfind('{', namePos);
        if (objStart == std::string::npos) {
            pos = namePos + 15;
            continue;
        }
        size_t objEnd = std::string::npos;
        int depth = 0;
        bool inStr = false;
        for (size_t i = objStart; i < json.size(); ++i) {
            char c = json[i];
            if (inStr) {
                if (c == '\\' && i + 1 < json.size()) { ++i; continue; }
                if (c == '"') inStr = false;
            } else {
                if (c == '"') inStr = true;
                else if (c == '{') ++depth;
                else if (c == '}') {
                    --depth;
                    if (depth == 0) { objEnd = i; break; }
                }
            }
        }
        if (objEnd == std::string::npos || objEnd <= objStart) {
            pos = namePos + 15;
            continue;
        }

        std::string digest;
        if (ExtractJsonStringAfter(json, objStart, objEnd, "digest", digest)) {
            const std::string prefix = "sha256:";
            if (digest.rfind(prefix, 0) == 0 && digest.size() == prefix.size() + 64) {
                outSha256 = ToLowerAscii(digest.substr(prefix.size()));
                return true;
            }
        }
        pos = namePos + 15;
    }
    return false;
}

bool HttpGetString(const wchar_t* url, std::string& outBody) {
    outBody.clear();
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[1024] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return false;

    HINTERNET hSession = WinHttpOpen(L"AnlikKlip-UpdateCheck/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 6000, 6000, 8000, 10000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return false; }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path, nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return false; }

    WinHttpAddRequestHeaders(hReq, L"Accept: application/vnd.github+json\r\n", -1L, WINHTTP_ADDREQ_FLAG_ADD);

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0;
        DWORD stLen = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &stLen, WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                if (outBody.size() + avail > 4 * 1024 * 1024) break;
                size_t oldSz = outBody.size();
                outBody.resize(oldSz + avail);
                DWORD rd = 0;
                if (!WinHttpReadData(hReq, &outBody[oldSz], avail, &rd)) break;
                outBody.resize(oldSz + rd);
            }
            ok = !outBody.empty();
        }
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

} // namespace

AppUpdater::~AppUpdater() {
    Stop();
}

void AppUpdater::Stop() {
    stop_.store(true);
    if (checkThread_.joinable()) checkThread_.join();
}

std::wstring AppUpdater::LatestTag() const {
    std::lock_guard<std::mutex> lk(mu_);
    return tagName_;
}

std::wstring AppUpdater::ReleaseNotes() const {
    std::lock_guard<std::mutex> lk(mu_);
    return releaseNotes_;
}

void AppUpdater::OpenReleasePage() const {
    std::wstring url;
    {
        std::lock_guard<std::mutex> lk(mu_);
        url = releasePageUrl_;
    }
    // The URL comes from a server reply: only a GitHub page may be opened.
    if (url.rfind(L"https://github.com/", 0) != 0) url = L"https://github.com/Aphelioxe/anlik-klip/releases/latest";
    LaunchForUser(url);
}

void AppUpdater::CheckAsync(HWND targetHwnd, UINT msgId) {
    if (checking_.exchange(true) || stop_.load()) return;
    if (checkThread_.joinable()) checkThread_.join();

    checkThread_ = std::thread([this, targetHwnd, msgId]() {
        bool found = false;
        wchar_t exePath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
            std::string localSha;
            std::string json;
            if (ComputeFileSha256Hex(exePath, localSha) &&
                HttpGetString(L"https://api.github.com/repos/Aphelioxe/anlik-klip/releases/latest", json)) {
                std::string tag, htmlUrl, bodyText, remoteSha;
                if (ParseLatestReleaseJson(json, tag, htmlUrl, bodyText, remoteSha)) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        tagName_ = Utf8ToWide(tag);
                        releaseNotes_ = Utf8ToWide(bodyText);
                        if (htmlUrl.rfind("https://", 0) == 0) {
                            releasePageUrl_ = Utf8ToWide(htmlUrl);
                        }
                    }
                    if (!remoteSha.empty() && remoteSha != localSha) {
                        available_.store(true);
                        found = true;
                        Logger::Log("AppUpdater: update available (%s)", tag.c_str());
                    }
                }
            }
        }
        checking_.store(false);
        if (!stop_.load() && targetHwnd && IsWindow(targetHwnd)) {
            PostMessageW(targetHwnd, msgId, found ? 1 : 0, 0);
        }
    });
}
