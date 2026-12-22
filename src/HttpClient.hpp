#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace hksr::modhost {

struct HttpResponse {
    bool ok = false;
    unsigned long status_code = 0;
    std::string body;
    std::string error;
};

using HttpProgressFn = std::function<void(std::uint64_t downloaded_bytes, std::uint64_t total_bytes)>;

// Windows native WinHTTP GET (inherits system proxy via WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY).
// Also supports file:// URLs for local offline/staging tests.
HttpResponse HttpGetString(const std::string& url,
                           unsigned long timeout_ms = 5000u,
                           std::size_t max_bytes = 2u * 1024u * 1024u,
                           const std::atomic<bool>* cancel_flag = nullptr) noexcept;

bool HttpDownloadFile(const std::string& url,
                      const std::filesystem::path& dest_path,
                      unsigned long timeout_ms,
                      const HttpProgressFn& progress,
                      const std::atomic<bool>* cancel_flag,
                      std::string& out_error) noexcept;

} // namespace hksr::modhost
