#include "app_updater.h"
#include "com_ptr.h"

#include <wincrypt.h>
#include <winhttp.h>
#include <algorithm>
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
            if (esc == 'u' && p + 4 <= endPos) p += 4;
            else outVal.push_back(esc);
        } else if (c == '"') {
            return true;
        } else {
            outVal.push_back(c);
        }
    }
    return false;
}

bool ParseLatestReleaseJson(const std::string& json, std::string& outTag,
                            std::string& outUrl, std::string& outSha256) {
    outTag.clear();
    outUrl.clear();
    outSha256.clear();
    ExtractJsonStringAfter(json, 0, json.size(), "tag_name", outTag);

    // Find the asset object for AnlikKlip.exe
    size_t pos = 0;
    while (pos < json.size()) {
        size_t namePos = json.find("\"AnlikKlip.exe\"", pos);
        if (namePos == std::string::npos) break;

        size_t objStart = json.rfind('{', namePos);
        if (objStart == std::string::npos) {
            pos = namePos + 15;
            continue;
        }
        // Match balanced braces so nested objects (like "uploader": {...}) don't truncate the asset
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

        std::string url;
        if (ExtractJsonStringAfter(json, objStart, objEnd, "browser_download_url", url) &&
            url.rfind("https://", 0) == 0) {
            outUrl = url;
            std::string digest;
            if (ExtractJsonStringAfter(json, objStart, objEnd, "digest", digest)) {
                const std::string prefix = "sha256:";
                if (digest.rfind(prefix, 0) == 0 && digest.size() == prefix.size() + 64) {
                    outSha256 = ToLowerAscii(digest.substr(prefix.size()));
                }
            }
            return true;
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

    HINTERNET hSession = WinHttpOpen(L"AnlikKlip-Updater/1.0",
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

bool HttpDownloadFile(const wchar_t* url, const std::wstring& dstPath,
                      const std::atomic<bool>& stopFlag,
                      HWND targetHwnd, UINT msgId, std::wstring& outErr) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) {
        outErr = L"İndirme adresi çözümlenemedi.";
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"AnlikKlip-Updater/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { outErr = L"Ağ oturumu açılamadı."; return false; }
    WinHttpSetTimeouts(hSession, 8000, 8000, 15000, 30000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); outErr = L"Sunucuya bağlanılamadı."; return false; }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path, nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        outErr = L"İstek oluşturulamadı.";
        return false;
    }

    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0;
        DWORD stLen = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &stLen, WINHTTP_NO_HEADER_INDEX);

        DWORD totalLen = 0;
        DWORD clLen = sizeof(totalLen);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &totalLen, &clLen, WINHTTP_NO_HEADER_INDEX);

        if (status == 200) {
            HANDLE hFile = CreateFileW(dstPath.c_str(), GENERIC_WRITE, 0, nullptr,
                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE) {
                outErr = L"Güncelleme dosyası yazılamadı (izin hatası olabilir).";
            } else {
                std::vector<BYTE> buf(65536);
                DWORD downloaded = 0;
                int lastPct = -1;
                bool writeOk = true;
                while (!stopFlag.load()) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(hReq, &avail)) { writeOk = false; break; }
                    if (avail == 0) break;
                    DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
                    DWORD rd = 0;
                    if (!WinHttpReadData(hReq, buf.data(), toRead, &rd) || rd == 0) break;
                    DWORD wr = 0;
                    if (!WriteFile(hFile, buf.data(), rd, &wr, nullptr) || wr != rd) {
                        writeOk = false;
                        outErr = L"Diske yazma hatası.";
                        break;
                    }
                    downloaded += wr;
                    if (totalLen > 0 && targetHwnd) {
                        int pct = static_cast<int>((static_cast<uint64_t>(downloaded) * 100ULL) / totalLen);
                        pct = std::max(0, std::min(99, pct));
                        if (pct != lastPct) {
                            lastPct = pct;
                            PostMessageW(targetHwnd, msgId, 2, static_cast<LPARAM>(pct));
                        }
                    }
                }
                CloseHandle(hFile);
                if (writeOk && !stopFlag.load() && downloaded >= 500000) {
                    ok = true;
                } else {
                    if (outErr.empty()) outErr = L"İndirme eksik kaldı.";
                    DeleteFileW(dstPath.c_str());
                }
            }
        } else {
            outErr = L"Sunucu hatası (HTTP " + std::to_wstring(status) + L").";
        }
    } else {
        outErr = L"Güncelleme indirilemedi.";
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

std::wstring Base64EncodeUtf16Le(const std::wstring& s) {
    const BYTE* data = reinterpret_cast<const BYTE*>(s.data());
    const size_t len = s.size() * sizeof(wchar_t);
    static constexpr wchar_t kTbl[] =
        L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::wstring out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t b = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) b |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) b |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(b >> 18) & 0x3F]);
        out.push_back(kTbl[(b >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(b >> 6) & 0x3F] : L'=');
        out.push_back((i + 2 < len) ? kTbl[b & 0x3F] : L'=');
    }
    return out;
}

std::wstring EscapePsSingleQuote(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s) {
        if (c == L'\'') out += L"''";
        else out.push_back(c);
    }
    return out;
}

} // namespace

AppUpdater::~AppUpdater() {
    Stop();
}

void AppUpdater::Stop() {
    stop_.store(true);
    if (checkThread_.joinable()) checkThread_.join();
    if (installThread_.joinable()) installThread_.join();
}

std::wstring AppUpdater::LatestTag() const {
    std::lock_guard<std::mutex> lk(mu_);
    return tagName_;
}

std::wstring AppUpdater::LastError() const {
    std::lock_guard<std::mutex> lk(mu_);
    return lastError_;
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
                std::string tag, url, remoteSha;
                if (ParseLatestReleaseJson(json, tag, url, remoteSha) &&
                    !remoteSha.empty() && remoteSha != localSha) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        tagName_ = Utf8ToWide(tag);
                        downloadUrl_ = Utf8ToWide(url);
                        expectedSha256_ = remoteSha;
                    }
                    available_.store(true);
                    found = true;
                    Logger::Log("AppUpdater: update available (%s)", tag.c_str());
                }
            }
        }
        checking_.store(false);
        if (!stop_.load() && targetHwnd && IsWindow(targetHwnd)) {
            PostMessageW(targetHwnd, msgId, found ? 1 : 0, 0);
        }
    });
}

void AppUpdater::StartInstallAndRestart(HWND targetHwnd, UINT msgId) {
    if (downloading_.exchange(true) || stop_.load()) return;
    if (installThread_.joinable()) installThread_.join();

    installThread_ = std::thread([this, targetHwnd, msgId]() {
        auto fail = [&](const std::wstring& err) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                lastError_ = err;
            }
            downloading_.store(false);
            if (!stop_.load() && targetHwnd && IsWindow(targetHwnd)) {
                PostMessageW(targetHwnd, msgId, 4, 0);
            }
        };

        std::wstring dlUrl;
        std::string expSha;
        {
            std::lock_guard<std::mutex> lk(mu_);
            dlUrl = downloadUrl_;
            expSha = expectedSha256_;
        }
        if (dlUrl.empty()) {
            fail(L"Güncelleme adresi bulunamadı.");
            return;
        }

        wchar_t exePath[MAX_PATH] = {};
        if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
            fail(L"Uygulama yolu alınamadı.");
            return;
        }
        std::wstring curExe(exePath);
        std::wstring updExe = curExe + L".update";
        DeleteFileW(updExe.c_str());

        std::wstring err;
        if (!HttpDownloadFile(dlUrl.c_str(), updExe, stop_, targetHwnd, msgId, err)) {
            fail(err);
            return;
        }

        // Verify MZ header and SHA-256
        {
            HANDLE h = CreateFileW(updExe.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            char mz[2] = {};
            DWORD rd = 0;
            bool isPe = (h != INVALID_HANDLE_VALUE && ReadFile(h, mz, 2, &rd, nullptr) && rd == 2 && mz[0] == 'M' && mz[1] == 'Z');
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            if (!isPe) {
                DeleteFileW(updExe.c_str());
                fail(L"İndirilen dosya geçersiz.");
                return;
            }
            std::string gotSha;
            if (!expSha.empty() && (!ComputeFileSha256Hex(updExe, gotSha) || gotSha != expSha)) {
                DeleteFileW(updExe.c_str());
                fail(L"Güncelleme doğrulama (SHA-256) başarısız.");
                return;
            }
        }

        const DWORD pid = GetCurrentProcessId();
        std::wstring exeDir = curExe;
        size_t sl = exeDir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) exeDir.resize(sl);
        std::wstring ps =
            L"Wait-Process -Id " + std::to_wstring(pid) + L" -Timeout 20 -ErrorAction SilentlyContinue; "
            L"for ($i=0; $i -lt 40; $i++) { "
            L"try { Move-Item -LiteralPath '" + EscapePsSingleQuote(updExe) +
            L"' -Destination '" + EscapePsSingleQuote(curExe) + L"' -Force -ErrorAction Stop; break } "
            L"catch { Start-Sleep -Milliseconds 200 } }; "
            L"$lnk = Join-Path ([Environment]::GetFolderPath('Desktop')) 'Anlık Klip.lnk'; "
            L"if (Test-Path $lnk) { try { $s=(New-Object -ComObject WScript.Shell).CreateShortcut($lnk); "
            L"$s.TargetPath='" + EscapePsSingleQuote(curExe) + L"'; "
            L"$s.WorkingDirectory='" + EscapePsSingleQuote(exeDir) + L"'; "
            L"$s.IconLocation='" + EscapePsSingleQuote(curExe) + L",0'; $s.Save() } catch {} }; "
            L"Start-Process -FilePath '" + EscapePsSingleQuote(curExe) +
            L"' -WorkingDirectory '" + EscapePsSingleQuote(exeDir) + L"' -ArgumentList '--restarted'";

        wchar_t sysDir[MAX_PATH] = {};
        GetSystemDirectoryW(sysDir, MAX_PATH);
        std::wstring psExe = std::wstring(sysDir) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        std::wstring cmdLine = L"\"" + psExe + L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -EncodedCommand " +
            Base64EncodeUtf16Le(ps);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
        cmdBuf.push_back(L'\0');

        if (!CreateProcessW(psExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, exeDir.c_str(), &si, &pi)) {
            DeleteFileW(updExe.c_str());
            fail(L"Yeniden başlatıcı başlatılamadı.");
            return;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        Logger::Log("AppUpdater: launching restart-to-update");
        if (!stop_.load() && targetHwnd && IsWindow(targetHwnd)) {
            PostMessageW(targetHwnd, msgId, 3, 0);
        }
    });
}
