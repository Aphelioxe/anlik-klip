#include "clip_uploader.h"
#include "clip_trimmer.h"
#include "clip_library.h"
#include "com_ptr.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwchar>
#include <vector>

namespace {

// Catbox frequently truncates or rejects uploads larger than ~15-25 MB while still returning HTTP 200.
// Keep Catbox for smaller clips (<= 25 MB, verified byte-for-byte after upload) and route larger clips directly to Gofile EU.
constexpr ULONGLONG kCatboxMaxBytes = 25ULL * 1024ULL * 1024ULL;

std::string WideToUtf8(const std::wstring& ws) {
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(n > 0 ? static_cast<size_t>(n) : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), &utf8[0], n, nullptr, nullptr);
    return utf8;
}

std::wstring Utf8ToWide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring ws(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &ws[0], n);
    return ws;
}

std::string TrimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\r' || s[a] == '\n' || s[a] == '\t')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\r' || s[b - 1] == '\n' || s[b - 1] == '\t')) --b;
    return s.substr(a, b - a);
}

std::string ExtractJsonStringField(const std::string& json, const char* key, size_t startAt = 0) {
    std::string pat = std::string("\"") + key + "\"";
    size_t kpos = json.find(pat, startAt);
    if (kpos == std::string::npos) return {};
    size_t colon = json.find(':', kpos + pat.size());
    if (colon == std::string::npos) return {};
    size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos) return {};

    std::string out;
    for (size_t i = q1 + 1; i < json.size(); ++i) {
        char c = json[i];
        if (c == '\\' && i + 1 < json.size()) {
            char nxt = json[++i];
            if (nxt == '/' || nxt == '\\' || nxt == '"') out.push_back(nxt);
            else if (nxt == 'n') out.push_back('\n');
            else if (nxt == 'r') out.push_back('\r');
            else if (nxt == 't') out.push_back('\t');
            else out.push_back(nxt);
        } else if (c == '"') {
            return out;
        } else {
            out.push_back(c);
        }
    }
    return {};
}

bool ExtractJsonUInt64Field(const std::string& json, const char* key, ULONGLONG& outVal) {
    std::string pat = std::string("\"") + key + "\"";
    size_t kpos = json.find(pat);
    if (kpos == std::string::npos) return false;
    size_t colon = json.find(':', kpos + pat.size());
    if (colon == std::string::npos) return false;
    size_t p = colon + 1;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) ++p;
    if (p >= json.size() || !std::isdigit(static_cast<unsigned char>(json[p]))) return false;
    char* end = nullptr;
    outVal = _strtoui64(json.c_str() + p, &end, 10);
    return end != (json.c_str() + p);
}

bool VerifyRemoteUrlExactSize(const std::wstring& url, ULONGLONG expectedSize, ULONGLONG& outGotSize) {
    outGotSize = 0;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[1024] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"AnlikKlip/1.4",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 5000, 6000, 6000, 10000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    HINTERNET hReq = hConnect ? WinHttpOpenRequest(hConnect, L"GET", path,
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;

    bool ok = false;
    if (hReq) {
        WinHttpAddRequestHeaders(hReq, L"Range: bytes=0-0\r\n", -1L, WINHTTP_ADDREQ_FLAG_ADD);
        if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0;
            DWORD scSz = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &status, &scSz, WINHTTP_NO_HEADER_INDEX);

            if (status == 206) {
                wchar_t cr[128] = {};
                DWORD crSz = sizeof(cr);
                if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE,
                        WINHTTP_HEADER_NAME_BY_INDEX, cr, &crSz, WINHTTP_NO_HEADER_INDEX)) {
                    const wchar_t* slash = wcsrchr(cr, L'/');
                    if (slash && std::iswdigit(slash[1])) {
                        outGotSize = _wcstoui64(slash + 1, nullptr, 10);
                        ok = (outGotSize == expectedSize);
                    }
                }
            } else if (status == 200) {
                wchar_t cl[64] = {};
                DWORD clSz = sizeof(cl);
                if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH,
                        WINHTTP_HEADER_NAME_BY_INDEX, cl, &clSz, WINHTTP_NO_HEADER_INDEX) &&
                    std::iswdigit(cl[0])) {
                    outGotSize = _wcstoui64(cl, nullptr, 10);
                    ok = (outGotSize == expectedSize);
                }
            }
        }
    }

    if (hReq) WinHttpCloseHandle(hReq);
    if (hConnect) WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

bool IsSafeGofileSubdomain(const std::string& name) {
    if (name.empty() || name.size() > 64) return false;
    for (unsigned char c : name) {
        if (!std::isalnum(c) && c != '-') return false;
    }
    return true;
}

bool FetchGofileUploadEndpoint(std::wstring& outHost, std::wstring& outPath) {
    outHost = L"upload.gofile.io";
    outPath = L"/uploadfile";

    HINTERNET hSession = WinHttpOpen(L"AnlikKlip/1.4",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 5000, 6000, 6000, 8000);

    HINTERNET hConnect = WinHttpConnect(hSession, L"api.gofile.io", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET hReq = hConnect ? WinHttpOpenRequest(hConnect, L"GET", L"/servers",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;

    std::string body;
    DWORD status = 0;
    if (hReq &&
        WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD scSz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &scSz, WINHTTP_NO_HEADER_INDEX);
        DWORD avail = 0;
        while (status == 200 && WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            if (body.size() + avail > 256 * 1024) break;
            std::string part(avail, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(hReq, &part[0], avail, &got) || got == 0) break;
            part.resize(got);
            body += part;
            avail = 0;
        }
    }

    if (hReq) WinHttpCloseHandle(hReq);
    if (hConnect) WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (status != 200 || body.empty()) return false;

    std::string firstAny;
    std::string firstEu;
    size_t pos = 0;
    while (pos < body.size()) {
        size_t npos = body.find("\"name\"", pos);
        if (npos == std::string::npos) break;
        std::string srvName = ExtractJsonStringField(body, "name", npos);
        size_t objEnd = body.find('}', npos);
        std::string zone = (objEnd != std::string::npos && objEnd > npos)
            ? ExtractJsonStringField(body.substr(npos, objEnd - npos), "zone")
            : std::string{};
        if (IsSafeGofileSubdomain(srvName)) {
            if (firstAny.empty()) firstAny = srvName;
            if (zone == "eu" && firstEu.empty()) {
                firstEu = srvName;
                break;
            }
        }
        pos = npos + 6;
    }

    const std::string chosen = !firstEu.empty() ? firstEu : firstAny;
    if (chosen.empty()) return false;
    outHost = Utf8ToWide(chosen + ".gofile.io");
    outPath = L"/contents/uploadfile";
    return true;
}

bool WriteAllWinHttp(HINTERNET hReq, const void* data, DWORD len, DWORD& outErr) {
    const BYTE* p = static_cast<const BYTE*>(data);
    DWORD rem = len;
    while (rem > 0) {
        DWORD written = 0;
        if (!WinHttpWriteData(hReq, p, rem, &written)) {
            outErr = GetLastError();
            return false;
        }
        p += written;
        rem -= written;
    }
    return true;
}

bool MultipartUploadFile(
    const wchar_t* host,
    const wchar_t* path,
    const std::string& extraFieldsPrefix,
    const char* fileFieldName,
    const std::wstring& filePath,
    const std::wstring& publicPath, // only its file name is sent: the temp copy has a private name
    const std::function<void(int pct)>& onProgress,
    std::atomic<bool>& cancelFlag,
    DWORD& outStatus,
    std::string& outBody,
    std::wstring& outErr,
    ULONGLONG* outSentFileBytes = nullptr) {
    outStatus = 0;
    outBody.clear();
    if (outSentFileBytes) *outSentFileBytes = 0;

    size_t slash = publicPath.find_last_of(L"\\/");
    std::wstring wfname = (slash != std::wstring::npos) ? publicPath.substr(slash + 1) : L"klip.mp4";
    std::string fnameUtf8 = WideToUtf8(wfname);
    for (char& ch : fnameUtf8) {
        if (ch == '"' || ch == '\r' || ch == '\n') ch = '_';
    }

    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        outErr = L"Klip dosyası açılamadı.";
        return false;
    }

    LARGE_INTEGER liSize{};
    if (!GetFileSizeEx(hFile, &liSize) || liSize.QuadPart <= 0) {
        CloseHandle(hFile);
        outErr = L"Klip dosyası boş veya okunamadı.";
        return false;
    }
    const ULONGLONG fileSize = static_cast<ULONGLONG>(liSize.QuadPart);
    if (outSentFileBytes) *outSentFileBytes = fileSize;

    static const char kBoundary[] = "----AnlikKlipBoundary7F9A2C";
    std::string prefix = extraFieldsPrefix;
    prefix += "--";
    prefix += kBoundary;
    prefix += "\r\nContent-Disposition: form-data; name=\"";
    prefix += fileFieldName;
    prefix += "\"; filename=\"";
    prefix += fnameUtf8;
    prefix += "\"\r\nContent-Type: video/mp4\r\n\r\n";

    std::string suffix = "\r\n--";
    suffix += kBoundary;
    suffix += "--\r\n";

    ULONGLONG totalLen = prefix.size() + fileSize + suffix.size();
    if (totalLen > 0xFFFFFFFFULL) {
        CloseHandle(hFile);
        outErr = L"Dosya boyutu WinHTTP tek istek sınırını aşıyor.";
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"AnlikKlip/1.4",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        CloseHandle(hFile);
        outErr = L"WinHTTP oturumu başlatılamadı.";
        return false;
    }
    // 5-minute receive timeout so large uploads do not fail while the server commits the file.
    WinHttpSetTimeouts(hSession, 15000, 20000, 120000, 300000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        CloseHandle(hFile);
        outErr = L"Sunucuya bağlanılamadı.";
        return false;
    }

    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"POST", path,
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        CloseHandle(hFile);
        outErr = L"Yükleme isteği oluşturulamadı.";
        return false;
    }

    std::wstring hdr = L"Content-Type: multipart/form-data; boundary=----AnlikKlipBoundary7F9A2C\r\n";
    DWORD lastErr = 0;
    BOOL ok = WinHttpSendRequest(hReq, hdr.c_str(), static_cast<DWORD>(hdr.size()),
        WINHTTP_NO_REQUEST_DATA, 0, static_cast<DWORD>(totalLen), 0);
    if (!ok) lastErr = GetLastError();

    if (ok) {
        ok = WriteAllWinHttp(hReq, prefix.data(), static_cast<DWORD>(prefix.size()), lastErr);
    }

    if (ok) {
        if (onProgress) onProgress(0);
        std::vector<BYTE> chunk(65536);
        ULONGLONG sent = 0;
        int lastPct = 0;
        while (!cancelFlag.load()) {
            DWORD bytesRead = 0;
            if (!ReadFile(hFile, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead, nullptr)) {
                lastErr = GetLastError();
                ok = FALSE;
                break;
            }
            if (bytesRead == 0) break;
            if (!WriteAllWinHttp(hReq, chunk.data(), bytesRead, lastErr)) {
                ok = FALSE;
                break;
            }
            sent += bytesRead;
            // Reserve 96..100 for server verification so the bar never shows 100% before a working link is confirmed.
            int pct = static_cast<int>((sent * 95ULL) / std::max<ULONGLONG>(1, fileSize));
            pct = std::max(0, std::min(95, pct));
            if (pct != lastPct && onProgress) {
                lastPct = pct;
                onProgress(pct);
            }
        }
        if (cancelFlag.load()) {
            ok = FALSE;
            outErr = L"Yükleme iptal edildi.";
        } else if (ok && sent != fileSize) {
            ok = FALSE;
            outErr = L"Dosya okuma tamamlanamadı.";
        }
    }

    if (ok) {
        ok = WriteAllWinHttp(hReq, suffix.data(), static_cast<DWORD>(suffix.size()), lastErr);
    }

    CloseHandle(hFile);

    if (ok) {
        if (onProgress) onProgress(96);
        ok = WinHttpReceiveResponse(hReq, nullptr);
        if (!ok) lastErr = GetLastError();
    }

    if (ok) {
        DWORD scSize = sizeof(outStatus);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &outStatus, &scSize, WINHTTP_NO_HEADER_INDEX);

        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            if (outBody.size() + avail > 1024 * 1024) break;
            std::string part(avail, '\0');
            DWORD got = 0;
            if (WinHttpReadData(hReq, &part[0], avail, &got) && got > 0) {
                part.resize(got);
                outBody += part;
            } else {
                break;
            }
            avail = 0;
        }
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (!ok) {
        Logger::Log("ClipUploader: %ls%ls WinHTTP failed (err=%lu)", host, path, lastErr);
        if (outErr.empty()) {
            wchar_t eb[96] = {};
            swprintf(eb, 96, L"Yükleme başarısız (hata %lu).", lastErr);
            outErr = eb;
        }
        return false;
    }
    if (outStatus != 200) {
        Logger::Log("ClipUploader: %ls%ls HTTP %lu (%zu bytes)", host, path, outStatus, outBody.size());
    }
    return true;
}

} // namespace

ClipUploadResult UploadClipToShareLink(
    const std::wstring& filePath,
    const std::function<void(int pct, int stage)>& onProgress,
    std::atomic<bool>& cancelFlag) {
    ClipUploadResult res;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(filePath.c_str(), GetFileExInfoStandard, &fad)) {
        res.error = L"Klip dosyası bulunamadı.";
        return res;
    }
    ULONGLONG fileSize = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (fileSize == 0) {
        res.error = L"Klip dosyası boş.";
        return res;
    }

    std::wstring uploadPath = filePath;
    std::wstring tempFixed;
    {
        bool hasMulti = false;
        if (ProbeClipAudioTracks(filePath, hasMulti, nullptr) && hasMulti) {
            // Unpredictable name, and never follow or overwrite something that already exists.
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            wchar_t suffix[64] = {};
            swprintf(suffix, 64, L".%lx-%llx.upload.tmp.mp4", GetCurrentProcessId(),
                static_cast<unsigned long long>(qpc.QuadPart));
            tempFixed = filePath + suffix;
            if (CopyFileW(filePath.c_str(), tempFixed.c_str(), TRUE)) {
                FixMp4AudioTrackFlags(tempFixed, 0);
                uploadPath = tempFixed;
            } else {
                tempFixed.clear();
            }
        }
    }
    struct TempGuard {
        std::wstring& p;
        ~TempGuard() { if (!p.empty()) DeleteFileW(p.c_str()); }
    } tempGuard{ tempFixed };

    std::wstring catErr;
    // 1) Catbox.moe for small clips (<= 25 MB, verified byte-exact after upload so truncated links are rejected)
    if (fileSize <= kCatboxMaxBytes) {
        std::string catPrefix = "------AnlikKlipBoundary7F9A2C\r\n"
                                "Content-Disposition: form-data; name=\"reqtype\"\r\n\r\n"
                                "fileupload\r\n";
        DWORD status = 0;
        std::string body;
        std::wstring err;
        ULONGLONG actualBytes = fileSize;
        auto cbCat = [&](int pct) { if (onProgress) onProgress(pct, 0); };
        if (MultipartUploadFile(L"catbox.moe", L"/user/api.php", catPrefix, "fileToUpload",
                uploadPath, filePath, cbCat, cancelFlag, status, body, err, &actualBytes)) {
            std::wstring wurl = Utf8ToWide(TrimAscii(body));
            if (status == 200 && IsSafeShareUrl(wurl)) {
                ULONGLONG remoteSize = 0;
                if (VerifyRemoteUrlExactSize(wurl, actualBytes, remoteSize)) {
                    if (onProgress) onProgress(100, 0);
                    res.ok = true;
                    res.url = wurl;
                    Logger::Log("ClipUploader: catbox ok (%llu bytes verified)", actualBytes);
                    return res;
                }
                wchar_t cb[96] = {};
                swprintf(cb, 96, L"Catbox eksik dosya sakladı (%llu / %llu)", remoteSize, actualBytes);
                catErr = cb;
                Logger::Log("ClipUploader: catbox truncated upload! got=%llu expected=%llu (%ls)",
                    remoteSize, actualBytes, wurl.c_str());
            } else {
                wchar_t cb[64] = {};
                swprintf(cb, 64, L"Catbox HTTP %lu", status);
                catErr = cb;
                Logger::Log("ClipUploader: catbox rejected status=%lu", status);
            }
        } else {
            catErr = err;
        }
        if (cancelFlag.load()) {
            res.error = L"Yükleme iptal edildi.";
            return res;
        }
    }

    // 2) Gofile.io regional EU server (used directly for > 25 MB clips, or if Catbox failed/truncated)
    std::wstring goHost, goPath;
    FetchGofileUploadEndpoint(goHost, goPath);
    Logger::Log("ClipUploader: uploading via %ls%ls (%llu bytes)", goHost.c_str(), goPath.c_str(), fileSize);

    DWORD status = 0;
    std::string body;
    std::wstring err;
    ULONGLONG actualBytes = fileSize;
    auto cbGo = [&](int pct) { if (onProgress) onProgress(pct, 1); };
    if (MultipartUploadFile(goHost.c_str(), goPath.c_str(), "", "file",
            uploadPath, filePath, cbGo, cancelFlag, status, body, err, &actualBytes)) {
        std::string dlPage = ExtractJsonStringField(body, "downloadPage");
        std::wstring wdl = Utf8ToWide(dlPage);
        ULONGLONG reportedSize = 0;
        const bool hasSize = ExtractJsonUInt64Field(body, "size", reportedSize);
        if (status == 200 && IsSafeShareUrl(wdl) && (!hasSize || reportedSize == actualBytes)) {
            if (onProgress) onProgress(100, 1);
            res.ok = true;
            res.url = wdl;
            Logger::Log("ClipUploader: gofile ok (%llu bytes verified)", actualBytes);
            return res;
        }
        wchar_t eb[128] = {};
        if (hasSize && reportedSize != actualBytes) {
            swprintf(eb, 128, L"Gofile eksik dosya sakladı (%llu / %llu).", reportedSize, actualBytes);
            Logger::Log("ClipUploader: gofile size mismatch! got=%llu expected=%llu", reportedSize, actualBytes);
        } else if (!catErr.empty()) {
            swprintf(eb, 128, L"%ls; Gofile HTTP %lu.", catErr.c_str(), status);
        } else {
            swprintf(eb, 128, L"Gofile yanıtı geçersiz (HTTP %lu).", status);
        }
        res.error = eb;
        return res;
    }

    if (!catErr.empty() && !err.empty()) {
        res.error = catErr + L"; Gofile: " + err;
    } else {
        res.error = err.empty() ? L"Yükleme başarısız." : err;
    }
    return res;
}
