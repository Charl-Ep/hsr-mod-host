#include "HttpClient.hpp"
#include <Windows.h>
#include <winhttp.h>
#include <fstream>
#include <vector>

namespace hksr::modhost {
namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool TryParseLocalFileUrl(const std::string& url, std::filesystem::path& out_path) {
    if (url.rfind("file:///", 0) == 0) {
        std::string raw = url.substr(8);
        for (char& c : raw)
            if (c == '/')
                c = '\\';
        out_path = std::filesystem::u8path(raw);
        return true;
    }
    return false;
}

struct ScopedWinHttp {
    HINTERNET h = nullptr;
    ScopedWinHttp() = default;
    explicit ScopedWinHttp(HINTERNET handle) : h(handle) {}
    ~ScopedWinHttp() {
        if (h)
            WinHttpCloseHandle(h);
    }
    ScopedWinHttp(const ScopedWinHttp&) = delete;
    ScopedWinHttp& operator=(const ScopedWinHttp&) = delete;
};

bool OpenRequest(const std::string& url, unsigned long timeout_ms, ScopedWinHttp& session, ScopedWinHttp& connect,
                 ScopedWinHttp& request, unsigned long& out_status, std::uint64_t& out_content_length,
                 std::string& out_error) {
    const std::wstring wurl = Utf8ToWide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        out_error = "WinHttpCrackUrl failed";
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) {
        out_error = "unsupported URL scheme";
        return false;
    }

    session.h = WinHttpOpen(L"HksrModHost/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) {
        out_error = "WinHttpOpen failed";
        return false;
    }
    WinHttpSetTimeouts(session.h, static_cast<int>(timeout_ms), static_cast<int>(timeout_ms),
                       static_cast<int>(timeout_ms), static_cast<int>(timeout_ms));

    connect.h = WinHttpConnect(session.h, host, uc.nPort, 0);
    if (!connect.h) {
        out_error = "WinHttpConnect failed";
        return false;
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0u;
    request.h = WinHttpOpenRequest(connect.h, L"GET", path[0] ? path : L"/", nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request.h) {
        out_error = "WinHttpOpenRequest failed";
        return false;
    }

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        out_error = "WinHTTP request failed (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX)) {
        out_error = "WinHttpQueryHeaders(status) failed";
        return false;
    }
    out_status = status;
    if (status < 200u || status >= 300u) {
        out_error = "HTTP status " + std::to_string(status);
        return false;
    }

    out_content_length = 0;
    wchar_t len_buf[64]{};
    DWORD len_sz = sizeof(len_buf);
    if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, len_buf, &len_sz,
                            WINHTTP_NO_HEADER_INDEX)) {
        out_content_length = _wcstoui64(len_buf, nullptr, 10);
    }
    return true;
}

} // namespace

HttpResponse HttpGetString(const std::string& url,
                           unsigned long timeout_ms,
                           std::size_t max_bytes,
                           const std::atomic<bool>* cancel_flag) noexcept {
    HttpResponse res{};
    try {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            res.error = "cancelled";
            return res;
        }
        std::filesystem::path local_path;
        if (TryParseLocalFileUrl(url, local_path)) {
            std::ifstream f(local_path, std::ios::binary | std::ios::ate);
            if (!f) {
                res.error = "local file not found";
                return res;
            }
            const auto sz = static_cast<std::size_t>(f.tellg());
            if (sz > max_bytes) {
                res.error = "local file exceeds max_bytes";
                return res;
            }
            res.body.resize(sz);
            f.seekg(0, std::ios::beg);
            if (sz > 0)
                f.read(res.body.data(), static_cast<std::streamsize>(sz));
            res.ok = f.good() || f.eof();
            res.status_code = 200;
            return res;
        }

        ScopedWinHttp session, connect, request;
        std::uint64_t content_len = 0;
        if (!OpenRequest(url, timeout_ms, session, connect, request, res.status_code, content_len, res.error))
            return res;

        std::vector<char> chunk(16384u);
        while (true) {
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                res.error = "cancelled";
                return res;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(request.h, &avail)) {
                res.error = "WinHttpQueryDataAvailable failed";
                return res;
            }
            if (avail == 0)
                break;
            if (res.body.size() + avail > max_bytes) {
                res.error = "response exceeds max_bytes";
                return res;
            }
            DWORD to_read = avail > chunk.size() ? static_cast<DWORD>(chunk.size()) : avail;
            DWORD read = 0;
            if (!WinHttpReadData(request.h, chunk.data(), to_read, &read)) {
                res.error = "WinHttpReadData failed";
                return res;
            }
            if (read == 0)
                break;
            res.body.append(chunk.data(), read);
        }
        res.ok = true;
    } catch (const std::exception& e) {
        res.error = e.what();
    } catch (...) {
        res.error = "unknown HTTP error";
    }
    return res;
}

bool HttpDownloadFile(const std::string& url,
                      const std::filesystem::path& dest_path,
                      unsigned long timeout_ms,
                      const HttpProgressFn& progress,
                      const std::atomic<bool>* cancel_flag,
                      std::string& out_error) noexcept {
    out_error.clear();
    try {
        std::error_code ec;
        std::filesystem::create_directories(dest_path.parent_path(), ec);

        std::filesystem::path local_path;
        if (TryParseLocalFileUrl(url, local_path)) {
            std::filesystem::copy_file(local_path, dest_path, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                out_error = "local copy failed: " + ec.message();
                return false;
            }
            const auto sz = std::filesystem::file_size(dest_path, ec);
            if (progress)
                progress(sz, sz);
            return true;
        }

        ScopedWinHttp session, connect, request;
        unsigned long status = 0;
        std::uint64_t total_len = 0;
        if (!OpenRequest(url, timeout_ms, session, connect, request, status, total_len, out_error))
            return false;

        std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            out_error = "cannot create download file";
            return false;
        }

        std::vector<char> buf(65536u);
        std::uint64_t downloaded = 0;
        while (true) {
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                out_error = "cancelled";
                return false;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(request.h, &avail)) {
                out_error = "WinHttpQueryDataAvailable failed";
                return false;
            }
            if (avail == 0)
                break;
            DWORD to_read = avail > buf.size() ? static_cast<DWORD>(buf.size()) : avail;
            DWORD read = 0;
            if (!WinHttpReadData(request.h, buf.data(), to_read, &read)) {
                out_error = "WinHttpReadData failed";
                return false;
            }
            if (read == 0)
                break;
            out.write(buf.data(), static_cast<std::streamsize>(read));
            if (!out.good()) {
                out_error = "disk write error during download";
                return false;
            }
            downloaded += read;
            if (progress)
                progress(downloaded, total_len);
        }
        out.flush();
        return out.good();
    } catch (const std::exception& e) {
        out_error = e.what();
        return false;
    } catch (...) {
        out_error = "unknown download error";
        return false;
    }
}

} // namespace hksr::modhost
