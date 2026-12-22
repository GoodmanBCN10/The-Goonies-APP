#include <switch.h>
#include <curl/curl.h>
#include <minizip/ioapi.h>
#include <minizip/unzip.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

#include "download_manager.hpp"
#include "../owo.hpp"
#include "../nro.hpp"
#include "../fs.hpp"
#include "../yati/yati.hpp"
#include "installer/installer_core.hpp"

#ifndef THEGOONIES_VERSION
#define THEGOONIES_VERSION "v3.0.6"
#endif

namespace goonies {

namespace {

constexpr int kMaxSegmentedConnections = 6;
constexpr int kMaxWindowChunks = 10;
constexpr int kMaxChunkRetries = 4;
constexpr uint64_t kSegmentedChunkSize = 4ULL * 1024ULL * 1024ULL;      // 4 MB chunks
constexpr uint64_t kMinSegmentedFileSize = 8ULL * 1024ULL * 1024ULL;    // > 8 MB uses curl_multi
constexpr size_t kDownloadWriteBufferSize = 8U * 1024U * 1024U;         // 8 MB stdio write buffer
constexpr size_t kSocketRecvBufSize = 1U * 1024U * 1024U;               // 1 MB SO_RCVBUF
constexpr u64 kAsyncExtractThreshold = 1536ULL * 1024ULL;               // > 1.5 MB uses dual-buffer async writer
constexpr size_t kSmallExtractBufSize = 512U * 1024U;                   // 512 KB reusable page-aligned buffer
constexpr size_t kAsyncExtractBufSize = 1024U * 1024U;                  // 1 MB x 2 page-aligned buffers

constexpr uint64_t kMinFreeSpaceForPrefetch = 4ULL * 1024ULL * 1024ULL * 1024ULL; // 4 GB safety margin for background next-part download

struct AbortSignal {
    std::atomic<bool>& globalCancel;
    const std::atomic<bool>* localCancel = nullptr;

    bool aborted() const {
        return globalCancel.load() || (localCancel && localCancel->load());
    }
};

struct PortDownloadContext {
    std::function<void(const std::string&, uint64_t, uint64_t)> progressCb;
    const AbortSignal* abort = nullptr;
    const std::atomic<bool>* emitProgress = nullptr;
    uint64_t totalSize = 0;
    uint64_t resumeOffset = 0;
    std::chrono::steady_clock::time_point lastProgressEmit{};
};

struct SleepLockGuard {
    SleepLockGuard() {
        appletSetMediaPlaybackState(true);
        appletSetAutoSleepDisabled(true);
    }
    ~SleepLockGuard() {
        appletSetMediaPlaybackState(false);
        appletSetAutoSleepDisabled(false);
    }
};

struct AlignedBufferDeleter {
    void operator()(char* ptr) const noexcept {
        if (ptr) {
            ::operator delete[](ptr, std::align_val_t(4096));
        }
    }
};

using PageAlignedBuf = std::unique_ptr<char[], AlignedBufferDeleter>;

PageAlignedBuf alloc_page_aligned(size_t size) {
    return PageAlignedBuf(static_cast<char*>(::operator new[](size, std::align_val_t(4096))));
}

std::string trim_copy(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.erase(s.begin());
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.pop_back();
    }
    return s;
}

std::string to_lower_copy(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool is_retryable_curl_error(CURLcode res, long http_code) {
    if (res == CURLE_COULDNT_RESOLVE_HOST ||
        res == CURLE_COULDNT_RESOLVE_PROXY ||
        res == CURLE_COULDNT_CONNECT ||
        res == CURLE_OPERATION_TIMEDOUT ||
        res == CURLE_PARTIAL_FILE ||
        res == CURLE_RECV_ERROR ||
        res == CURLE_SEND_ERROR ||
        res == CURLE_GOT_NOTHING ||
        res == CURLE_SSL_CONNECT_ERROR) {
        return true;
    }
    if (http_code == 408 || http_code == 429 || http_code >= 500) {
        return true;
    }
    return false;
}

int enlarge_port_socket_buffer(void*, curl_socket_t socket, curlsocktype purpose) {
    if (purpose == CURLSOCKTYPE_IPCXN) {
        int size = static_cast<int>(kSocketRecvBufSize);
        setsockopt(socket, SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char*>(&size), sizeof(size));
    }
    return CURL_SOCKOPT_OK;
}

void apply_common_curl_opts(CURL* curl, const std::string& url) {
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 512 * 1024L);
    curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, enlarge_port_socket_buffer);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "TheGooniesAPP/" THEGOONIES_VERSION);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, 300L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
}

bool is_valid_zip_file(const std::string& zipPath) {
    unzFile uf = unzOpen64(zipPath.c_str());
    if (uf == NULL) return false;
    unz_global_info64 gi{};
    bool ok = (unzGetGlobalInfo64(uf, &gi) == UNZ_OK);
    unzClose(uf);
    return ok;
}

std::string read_small_text_file(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return trim_copy(std::string(buf));
}

void write_small_text_file(const std::string& path, const std::string& content) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fwrite(content.data(), 1, content.size(), f);
    fclose(f);
}

// =============================================================================
// Probe remote file capabilities (Content-Length, Accept-Ranges, ETag)
// =============================================================================

struct RemoteProbeInfo {
    bool ok = false;
    bool acceptRanges = false;
    uint64_t totalSize = 0;
    long httpCode = 0;
    CURLcode curlCode = CURLE_OK;
    std::string etag;
    const AbortSignal* abort = nullptr;
};

size_t probe_header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    const size_t totalBytes = size * nitems;
    auto* info = static_cast<RemoteProbeInfo*>(userdata);
    std::string line(buffer, totalBytes);

    // Clear headers accumulated from intermediate 301/302 redirect responses
    if (line.rfind("HTTP/", 0) == 0) {
        info->acceptRanges = false;
        info->etag.clear();
        info->totalSize = 0;
        return totalBytes;
    }

    size_t colon = line.find(':');
    if (colon == std::string::npos) {
        return totalBytes;
    }

    std::string key = to_lower_copy(trim_copy(line.substr(0, colon)));
    std::string val = trim_copy(line.substr(colon + 1));

    if (key == "accept-ranges") {
        if (to_lower_copy(val).find("bytes") != std::string::npos) {
            info->acceptRanges = true;
        }
    } else if (key == "etag") {
        info->etag = val;
    } else if (key == "content-range") {
        // e.g. "bytes 0-0/1984321536"
        size_t slash = val.find('/');
        if (slash != std::string::npos) {
            std::string totalStr = trim_copy(val.substr(slash + 1));
            if (!totalStr.empty() && totalStr != "*") {
                try {
                    info->totalSize = std::stoull(totalStr);
                    info->acceptRanges = true;
                } catch (...) {
                }
            }
        }
    } else if (key == "content-length" && info->totalSize == 0) {
        try {
            info->totalSize = std::stoull(val);
        } catch (...) {
        }
    }

    return totalBytes;
}

size_t probe_discard_cb(void*, size_t size, size_t nmemb, void*) {
    return size * nmemb;
}

int probe_progress_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* info = static_cast<RemoteProbeInfo*>(clientp);
    if (info && info->abort && info->abort->aborted()) {
        return 1;
    }
    return 0;
}

RemoteProbeInfo probe_remote_url(const std::string& url, const AbortSignal& abort) {
    RemoteProbeInfo info;
    info.abort = &abort;

    // Step 1: Try lightweight HEAD first
    CURL* curl = curl_easy_init();
    if (curl) {
        apply_common_curl_opts(curl, url);
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, probe_header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &info);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, probe_progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &info);

        info.curlCode = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &info.httpCode);
        if (info.totalSize == 0) {
            curl_off_t cl = -1;
            if (curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl) == CURLE_OK && cl > 0) {
                info.totalSize = static_cast<uint64_t>(cl);
            }
        }
        curl_easy_cleanup(curl);

        if (info.curlCode == CURLE_OK && info.httpCode == 200 && info.totalSize > 0 && info.acceptRanges) {
            info.ok = true;
            return info;
        }
    }

    if (abort.aborted()) {
        return info;
    }

    // Step 2: If HEAD was blocked/inconclusive, probe with a 1-byte Range request ("0-0")
    RemoteProbeInfo rangeInfo;
    rangeInfo.abort = &abort;
    curl = curl_easy_init();
    if (curl) {
        apply_common_curl_opts(curl, url);
        curl_easy_setopt(curl, CURLOPT_NOBODY, 0L);
        curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, probe_header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &rangeInfo);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, probe_discard_cb);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, probe_progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &rangeInfo);

        rangeInfo.curlCode = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &rangeInfo.httpCode);
        curl_easy_cleanup(curl);

        if (rangeInfo.curlCode == CURLE_OK && rangeInfo.httpCode == 206 &&
            rangeInfo.acceptRanges && rangeInfo.totalSize > 0) {
            rangeInfo.ok = true;
            return rangeInfo;
        }
    }

    return info;
}

// =============================================================================
// Segmented 6-Connection Multi Downloader (curl_multi + Sliding Ordered Flush)
// =============================================================================

struct SegChunkSlot {
    CURL* easy = nullptr;
    uint64_t chunkIndex = 0;
    uint64_t rangeStart = 0;
    uint64_t rangeEnd = 0;
    uint64_t expectedLen = 0;
    int retries = 0;
    bool inRetryDelay = false;
    std::chrono::steady_clock::time_point retryAt{};
    std::string rangeSpec;
    std::vector<char> buf;
};

size_t chunk_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t bytes = size * nmemb;
    auto* slot = static_cast<SegChunkSlot*>(userdata);
    if (!slot) return 0;
    if (slot->buf.size() + bytes > slot->expectedLen) {
        // Guard against misbehaving server ignoring Range and streaming past chunk bounds
        return 0;
    }
    const char* cptr = static_cast<const char*>(ptr);
    slot->buf.insert(slot->buf.end(), cptr, cptr + bytes);
    return bytes;
}

enum class SegmentedOutcome {
    Success,
    Cancelled,
    FallbackToSingleStream,
    RetryableError,
    FatalError
};

SegmentedOutcome download_file_segmented(
    const std::string& url,
    const std::string& zipPath,
    const RemoteProbeInfo& probe,
    uint64_t resumeOffset,
    const std::string& prefix,
    const AbortSignal& abort,
    const std::atomic<bool>& emitProgress,
    const std::function<void(const std::string&, uint64_t, uint64_t)>& progressCb,
    std::string& errorDetail) {

    const uint64_t totalSize = probe.totalSize;
    if (resumeOffset >= totalSize) {
        return SegmentedOutcome::FallbackToSingleStream;
    }

    const uint64_t remaining = totalSize - resumeOffset;
    const uint64_t totalChunks = (remaining + kSegmentedChunkSize - 1) / kSegmentedChunkSize;
    if (totalChunks < 2) {
        return SegmentedOutcome::FallbackToSingleStream;
    }

    FILE* fp = fopen(zipPath.c_str(), resumeOffset > 0 ? "ab" : "wb");
    if (!fp) {
        errorDetail = "No se pudo abrir archivo en microSD";
        return SegmentedOutcome::FatalError;
    }

    std::vector<char> stdioBuf(kDownloadWriteBufferSize);
    setvbuf(fp, stdioBuf.data(), _IOFBF, stdioBuf.size());

    CURLM* multi = curl_multi_init();
    if (!multi) {
        fclose(fp);
        return SegmentedOutcome::FallbackToSingleStream;
    }

    const long connLimit = static_cast<long>(std::min<uint64_t>(kMaxSegmentedConnections, totalChunks));
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, connLimit);
    curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, connLimit);
    curl_multi_setopt(multi, CURLMOPT_PIPELINING, 0L);

    std::vector<std::vector<char>> bufferPool;
    bufferPool.reserve(kMaxWindowChunks);

    auto acquire_buf = [&](uint64_t expectedLen) -> std::vector<char> {
        std::vector<char> b;
        if (!bufferPool.empty()) {
            b = std::move(bufferPool.back());
            bufferPool.pop_back();
            b.clear();
        }
        b.reserve(static_cast<size_t>(expectedLen));
        return b;
    };

    auto release_buf = [&](std::vector<char>& b) {
        b.clear();
        if (bufferPool.size() < static_cast<size_t>(kMaxWindowChunks)) {
            bufferPool.push_back(std::move(b));
        } else {
            std::vector<char>().swap(b);
        }
    };

    std::vector<std::unique_ptr<SegChunkSlot>> activeSlots;
    std::vector<std::unique_ptr<SegChunkSlot>> completedWindow;
    std::vector<std::unique_ptr<SegChunkSlot>> delayedRetrySlots;

    uint64_t nextChunkToDispatch = 0;
    uint64_t nextChunkToFlush = 0;
    uint64_t flushedBytes = resumeOffset;
    uint64_t completedPendingBytes = 0;
    uint64_t highWaterBytes = resumeOffset;
    auto lastEmit = std::chrono::steady_clock::now();

    bool diskWriteFailed = false;
    bool needFallback = false;
    bool fatalFailed = false;
    bool retryableFailed = false;

    auto launch_chunk = [&](uint64_t chunkIdx) -> bool {
        uint64_t start = resumeOffset + chunkIdx * kSegmentedChunkSize;
        uint64_t end = std::min<uint64_t>(start + kSegmentedChunkSize - 1, totalSize - 1);
        uint64_t expected = end - start + 1;

        auto slot = std::make_unique<SegChunkSlot>();
        slot->chunkIndex = chunkIdx;
        slot->rangeStart = start;
        slot->rangeEnd = end;
        slot->expectedLen = expected;
        slot->rangeSpec = std::to_string(start) + "-" + std::to_string(end);
        slot->buf = acquire_buf(expected);

        slot->easy = curl_easy_init();
        if (!slot->easy) {
            return false;
        }
        apply_common_curl_opts(slot->easy, url);
        curl_easy_setopt(slot->easy, CURLOPT_RANGE, slot->rangeSpec.c_str());
        curl_easy_setopt(slot->easy, CURLOPT_WRITEFUNCTION, chunk_write_cb);
        curl_easy_setopt(slot->easy, CURLOPT_WRITEDATA, slot.get());
        curl_easy_setopt(slot->easy, CURLOPT_PRIVATE, slot.get());

        if (curl_multi_add_handle(multi, slot->easy) != CURLM_OK) {
            curl_easy_cleanup(slot->easy);
            return false;
        }
        activeSlots.push_back(std::move(slot));
        return true;
    };

    auto flush_contiguous_completed = [&]() {
        while (!completedWindow.empty()) {
            auto it = std::find_if(completedWindow.begin(), completedWindow.end(),
                                   [&](const std::unique_ptr<SegChunkSlot>& s) {
                                       return s->chunkIndex == nextChunkToFlush;
                                   });
            if (it == completedWindow.end()) {
                break;
            }
            auto slot = std::move(*it);
            completedWindow.erase(it);

            if (!slot->buf.empty()) {
                size_t written = fwrite(slot->buf.data(), 1, slot->buf.size(), fp);
                if (written != slot->buf.size()) {
                    diskWriteFailed = true;
                    fatalFailed = true;
                    errorDetail = "Error escribiendo en la microSD (¿sin espacio?)";
                    completedPendingBytes -= slot->buf.size();
                    release_buf(slot->buf);
                    break;
                }
                flushedBytes += slot->buf.size();
                completedPendingBytes -= slot->buf.size();
            }
            release_buf(slot->buf);
            nextChunkToFlush++;
        }
    };

    auto fill_pipeline = [&]() {
        auto now = std::chrono::steady_clock::now();

        // Re-queue delayed retries whose timer elapsed
        for (auto it = delayedRetrySlots.begin(); it != delayedRetrySlots.end();) {
            if (activeSlots.size() >= static_cast<size_t>(connLimit)) {
                break;
            }
            if (now >= (*it)->retryAt) {
                auto slot = std::move(*it);
                it = delayedRetrySlots.erase(it);
                slot->inRetryDelay = false;
                slot->buf.clear();
                slot->buf.reserve(static_cast<size_t>(slot->expectedLen));
                slot->easy = curl_easy_init();
                if (!slot->easy) {
                    retryableFailed = true;
                    break;
                }
                apply_common_curl_opts(slot->easy, url);
                curl_easy_setopt(slot->easy, CURLOPT_RANGE, slot->rangeSpec.c_str());
                curl_easy_setopt(slot->easy, CURLOPT_WRITEFUNCTION, chunk_write_cb);
                curl_easy_setopt(slot->easy, CURLOPT_WRITEDATA, slot.get());
                curl_easy_setopt(slot->easy, CURLOPT_PRIVATE, slot.get());
                if (curl_multi_add_handle(multi, slot->easy) != CURLM_OK) {
                    curl_easy_cleanup(slot->easy);
                    slot->easy = nullptr;
                    retryableFailed = true;
                    break;
                }
                activeSlots.push_back(std::move(slot));
            } else {
                ++it;
            }
        }

        // Dispatch fresh chunks within sliding RAM window
        while (nextChunkToDispatch < totalChunks &&
               activeSlots.size() + delayedRetrySlots.size() < static_cast<size_t>(connLimit) &&
               (nextChunkToDispatch - nextChunkToFlush) < static_cast<uint64_t>(kMaxWindowChunks)) {
            if (!launch_chunk(nextChunkToDispatch)) {
                retryableFailed = true;
                break;
            }
            nextChunkToDispatch++;
        }
    };

    auto make_stage = [&](const char* label) -> std::string {
        return (emitProgress.load() ? prefix : (std::string("__BGDL__") + prefix)) + label;
    };

    fill_pipeline();
    progressCb(make_stage("Descargando (x6)..."), highWaterBytes, totalSize);

    while (nextChunkToFlush < totalChunks &&
           !abort.aborted() && !diskWriteFailed && !needFallback && !fatalFailed && !retryableFailed) {

        fill_pipeline();
        if (diskWriteFailed || needFallback || fatalFailed || retryableFailed) {
            break;
        }

        int stillRunning = 0;
        CURLMcode mc = curl_multi_perform(multi, &stillRunning);
        if (mc != CURLM_OK) {
            retryableFailed = true;
            errorDetail = curl_multi_strerror(mc);
            break;
        }

        // Drain completed transfer messages
        CURLMsg* msg = nullptr;
        int msgsLeft = 0;
        while ((msg = curl_multi_info_read(multi, &msgsLeft)) != nullptr) {
            if (msg->msg != CURLMSG_DONE) continue;

            CURL* easy = msg->easy_handle;
            CURLcode res = msg->data.result;
            long httpCode = 0;
            curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &httpCode);

            SegChunkSlot* rawSlot = nullptr;
            curl_easy_getinfo(easy, CURLINFO_PRIVATE, &rawSlot);

            curl_multi_remove_handle(multi, easy);
            curl_easy_cleanup(easy);

            std::unique_ptr<SegChunkSlot> slot;
            for (auto it = activeSlots.begin(); it != activeSlots.end(); ++it) {
                if (it->get() == rawSlot) {
                    slot = std::move(*it);
                    activeSlots.erase(it);
                    break;
                }
            }
            if (!slot) continue;
            slot->easy = nullptr;

            // Server ignored Range header and sent HTTP 200 full body -> fall back safely
            if (httpCode == 200) {
                needFallback = true;
                break;
            }

            bool chunkOk = (res == CURLE_OK && httpCode == 206 && slot->buf.size() == slot->expectedLen);
            if (chunkOk) {
                completedPendingBytes += slot->buf.size();
                completedWindow.push_back(std::move(slot));
                flush_contiguous_completed();
            } else {
                bool canRetry = is_retryable_curl_error(res, httpCode) ||
                                (res == CURLE_OK && httpCode == 206 && slot->buf.size() != slot->expectedLen);
                if (canRetry && slot->retries < kMaxChunkRetries) {
                    slot->retries++;
                    slot->inRetryDelay = true;
                    slot->retryAt = std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(500 * slot->retries);
                    release_buf(slot->buf);
                    delayedRetrySlots.push_back(std::move(slot));
                } else {
                    if (canRetry) {
                        retryableFailed = true;
                    } else {
                        fatalFailed = true;
                    }
                    errorDetail = (res != CURLE_OK)
                        ? std::string(curl_easy_strerror(res))
                        : ("HTTP " + std::to_string(httpCode));
                    release_buf(slot->buf);
                    break;
                }
            }
        }

        // Report smooth aggregate progress (monotonic across all 6 streams)
        auto now = std::chrono::steady_clock::now();
        if (now - lastEmit >= std::chrono::milliseconds(120) || nextChunkToFlush >= totalChunks) {
            uint64_t activeBytes = 0;
            for (const auto& s : activeSlots) {
                activeBytes += s->buf.size();
            }
            uint64_t aggregate = std::min(totalSize, flushedBytes + completedPendingBytes + activeBytes);
            if (aggregate > highWaterBytes) {
                highWaterBytes = aggregate;
            }
            progressCb(make_stage("Descargando (x6)..."), highWaterBytes, totalSize);
            lastEmit = now;
        }

        if (nextChunkToFlush < totalChunks &&
            !abort.aborted() && !diskWriteFailed && !needFallback && !fatalFailed && !retryableFailed) {
            curl_multi_poll(multi, nullptr, 0, 50, nullptr);
        }
    }

    // Flush any remaining contiguous completed prefix before teardown (preserves resume checkpoint!)
    if (!diskWriteFailed && !needFallback) {
        flush_contiguous_completed();
    }

    for (auto& slot : activeSlots) {
        if (slot->easy) {
            curl_multi_remove_handle(multi, slot->easy);
            curl_easy_cleanup(slot->easy);
            slot->easy = nullptr;
        }
    }
    activeSlots.clear();
    delayedRetrySlots.clear();
    completedWindow.clear();
    curl_multi_cleanup(multi);

    fflush(fp);
    fclose(fp);

    if (abort.aborted()) {
        return SegmentedOutcome::Cancelled;
    }
    if (diskWriteFailed || fatalFailed) {
        return SegmentedOutcome::FatalError;
    }
    if (needFallback) {
        return SegmentedOutcome::FallbackToSingleStream;
    }
    if (retryableFailed || nextChunkToFlush < totalChunks) {
        return SegmentedOutcome::RetryableError;
    }

    progressCb(make_stage("Descargando (x6)..."), totalSize, totalSize);
    return SegmentedOutcome::Success;
}

// =============================================================================
// Single-Stream Fallback Downloader (1 MB SO_RCVBUF + 8 MB write buffer)
// =============================================================================

size_t write_data(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    return fwrite(ptr, size, nmemb, stream);
}

int single_progress_callback(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<PortDownloadContext*>(clientp);
    if (ctx->abort && ctx->abort->aborted()) {
        return 1;
    }
    auto now = std::chrono::steady_clock::now();
    if (now - ctx->lastProgressEmit < std::chrono::milliseconds(120) && dltotal > 0 && dlnow < dltotal) {
        return 0;
    }
    ctx->lastProgressEmit = now;

    uint64_t actualTotal = dltotal > 0 ? (static_cast<uint64_t>(dltotal) + ctx->resumeOffset) : ctx->totalSize;
    uint64_t actualNow = static_cast<uint64_t>(std::max<curl_off_t>(0, dlnow)) + ctx->resumeOffset;
    if (actualTotal > 0) {
        ctx->totalSize = actualTotal;
        ctx->progressCb("Descargando...", actualNow, ctx->totalSize);
    }
    return 0;
}

void configure_single_port_curl(CURL* curl, const std::string& url, FILE* fp, PortDownloadContext* ctx, uint64_t resumeOffset) {
    apply_common_curl_opts(curl, url);
    if (resumeOffset > 0) {
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(resumeOffset));
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_data);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, single_progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, ctx);
}

// =============================================================================
// Fast Async Double-Buffered ZIP Extractor + Cached FAT32 Directory Creator
// =============================================================================

void normalize_zip_relpath(char* s) {
    if (!s) return;
    for (char* p = s; *p; ++p) {
        if (*p == '\\') *p = '/';
    }
}

bool ensure_dir_cached(const std::string& rawDir, std::unordered_set<std::string>& cache) {
    std::string dir = rawDir;
    while (!dir.empty() && dir.back() == '/') {
        dir.pop_back();
    }
    if (dir.empty() || dir == "sdmc:") {
        return true;
    }
    if (cache.find(dir) != cache.end()) {
        return true;
    }

    size_t slash = dir.find_last_of('/');
    if (slash != std::string::npos) {
        std::string parent = dir.substr(0, slash);
        if (!parent.empty() && parent != "sdmc:") {
            ensure_dir_cached(parent, cache);
        }
    }

    if (mkdir(dir.c_str(), 0777) == 0 || errno == EEXIST) {
        cache.insert(dir);
        return true;
    }

    struct stat st{};
    if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        cache.insert(dir);
        return true;
    }
    return false;
}

std::string parent_dir_of(const std::string& path) {
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return "";
    return path.substr(0, slash);
}

bool write_all_posix(int fd, const char* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        ssize_t w = write(fd, data + offset, len - offset);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) {
            return false;
        }
        offset += static_cast<size_t>(w);
    }
    return true;
}

bool extract_small_file(unzFile uf, int fd, char* smallBuf, size_t bufSize, std::atomic<bool>& cancelFlag) {
    int readBytes = 0;
    while ((readBytes = unzReadCurrentFile(uf, smallBuf, static_cast<unsigned int>(bufSize))) > 0) {
        if (!write_all_posix(fd, smallBuf, static_cast<size_t>(readBytes))) {
            return false;
        }
        if (cancelFlag.load()) {
            return false;
        }
    }
    return readBytes == 0;
}

bool extract_large_file_async(
    unzFile uf,
    int fd,
    char* asyncBuf0,
    char* asyncBuf1,
    size_t asyncBufSize,
    std::atomic<bool>& cancelFlag) {

    char* bufs[2] = { asyncBuf0, asyncBuf1 };
    size_t slotLen[2] = { 0, 0 };
    bool slotFull[2] = { false, false };
    bool eof = false;
    bool writeFailed = false;
    bool readError = false;

    std::mutex mtx;
    std::condition_variable cv;

    std::thread writer([&]() {
        int consIdx = 0;
        while (true) {
            size_t toWrite = 0;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&]() { return slotFull[consIdx] || eof || writeFailed; });
                if (!slotFull[consIdx]) {
                    break;
                }
                toWrite = slotLen[consIdx];
            }

            bool ok = write_all_posix(fd, bufs[consIdx], toWrite);

            {
                std::lock_guard<std::mutex> lk(mtx);
                slotFull[consIdx] = false;
                slotLen[consIdx] = 0;
                if (!ok) {
                    writeFailed = true;
                }
            }
            cv.notify_one();
            if (!ok) {
                break;
            }
            consIdx ^= 1;
        }
    });

    int prodIdx = 0;
    while (!cancelFlag.load()) {
        {
            std::unique_lock<std::mutex> lk(mtx);
            cv.wait(lk, [&]() { return !slotFull[prodIdx] || writeFailed; });
            if (writeFailed) {
                break;
            }
        }

        size_t filled = 0;
        bool doneReading = false;
        while (filled < asyncBufSize && !cancelFlag.load()) {
            int r = unzReadCurrentFile(uf, bufs[prodIdx] + filled,
                                       static_cast<unsigned int>(asyncBufSize - filled));
            if (r < 0) {
                readError = true;
                break;
            }
            if (r == 0) {
                doneReading = true;
                break;
            }
            filled += static_cast<size_t>(r);
        }

        if (filled > 0) {
            std::lock_guard<std::mutex> lk(mtx);
            if (writeFailed) {
                break;
            }
            slotLen[prodIdx] = filled;
            slotFull[prodIdx] = true;
            cv.notify_one();
            prodIdx ^= 1;
        }

        if (readError || doneReading || cancelFlag.load()) {
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lk(mtx);
        eof = true;
    }
    cv.notify_one();

    if (writer.joinable()) {
        writer.join();
    }

    return !readError && !writeFailed && !cancelFlag.load();
}

static open64_file_func s_orig_zopen64 = nullptr;

voidpf ZCALLBACK buffered_zopen64(voidpf opaque, const void* filename, int mode) {
    FILE* f = s_orig_zopen64
        ? static_cast<FILE*>(s_orig_zopen64(nullptr, filename, mode))
        : nullptr;
    if (f && opaque) {
        auto* buf = static_cast<std::vector<char>*>(opaque);
        if (!buf->empty()) {
            setvbuf(f, buf->data(), _IOFBF, buf->size());
        }
    }
    return f;
}

unzFile open_buffered_zip64(const std::string& zipPath, std::vector<char>& readBuf) {
    zlib_filefunc64_def ff{};
    fill_fopen64_filefunc(&ff);
    if (!s_orig_zopen64) {
        s_orig_zopen64 = ff.zopen64_file;
    }
    ff.zopen64_file = buffered_zopen64;
    ff.opaque = &readBuf;
    return unzOpen2_64(zipPath.c_str(), &ff);
}

bool download_zip_part(
    const std::string& currentUrl,
    const std::string& zipPath,
    const std::string& etagPath,
    const std::string& prefix,
    const AbortSignal& abort,
    const std::atomic<bool>& emitProgress,
    const std::function<void(const std::string&, uint64_t, uint64_t)>& progressCb,
    std::string& outErrorReason) {

    constexpr int kMaxAttempts = 6;
    CURLcode res = CURLE_OK;
    long http_code = 0;
    uint64_t lastKnownTotal = 0;
    bool downloadOk = false;
    std::string lastSegError;

    auto make_stage = [&](const std::string& label) -> std::string {
        return (emitProgress.load() ? prefix : (std::string("__BGDL__") + prefix)) + label;
    };

    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        if (abort.aborted()) {
            return false;
        }

        uint64_t resumeOffset = 0;
        struct stat st{};
        if (stat(zipPath.c_str(), &st) == 0 && st.st_size > 0) {
            resumeOffset = static_cast<uint64_t>(st.st_size);
        }

        progressCb(make_stage("Conectando..."), resumeOffset, lastKnownTotal);

        RemoteProbeInfo probe = probe_remote_url(currentUrl, abort);
        if (abort.aborted()) {
            return false;
        }

        if (probe.ok) {
            lastKnownTotal = probe.totalSize;

            // Verify ETag if resuming an existing partial file
            if (resumeOffset > 0 && !probe.etag.empty()) {
                std::string savedEtag = read_small_text_file(etagPath);
                if (!savedEtag.empty() && savedEtag != probe.etag) {
                    remove(zipPath.c_str());
                    remove(etagPath.c_str());
                    resumeOffset = 0;
                }
            }
            if (!probe.etag.empty()) {
                write_small_text_file(etagPath, probe.etag);
            }

            // Check if existing file already matches remote total size
            if (resumeOffset == probe.totalSize) {
                if (is_valid_zip_file(zipPath)) {
                    downloadOk = true;
                    break;
                }
                remove(zipPath.c_str());
                remove(etagPath.c_str());
                resumeOffset = 0;
            } else if (resumeOffset > probe.totalSize) {
                remove(zipPath.c_str());
                remove(etagPath.c_str());
                resumeOffset = 0;
            }

            // Fast path: 6 concurrent HTTP connections with 4 MB Range chunks (> 8 MB files)
            if (probe.acceptRanges && probe.totalSize > kMinSegmentedFileSize) {
                lastSegError.clear();
                SegmentedOutcome segRes = download_file_segmented(
                    currentUrl, zipPath, probe, resumeOffset, prefix,
                    abort, emitProgress, progressCb, lastSegError);

                if (segRes == SegmentedOutcome::Success) {
                    downloadOk = true;
                    break;
                }
                if (segRes == SegmentedOutcome::Cancelled) {
                    return false;
                }
                if (segRes == SegmentedOutcome::FatalError) {
                    outErrorReason = lastSegError;
                    return false;
                }
                if (segRes == SegmentedOutcome::RetryableError) {
                    if (attempt < kMaxAttempts) {
                        uint64_t curBytes = 0;
                        if (stat(zipPath.c_str(), &st) == 0 && st.st_size > 0) {
                            curBytes = static_cast<uint64_t>(st.st_size);
                        }
                        uint64_t dispTotal = lastKnownTotal >= curBytes ? lastKnownTotal : curBytes;
                        std::string retryMsg = make_stage("Reconectando red (" + std::to_string(attempt) + "/" + std::to_string(kMaxAttempts - 1) + ")...");
                        progressCb(retryMsg, curBytes, dispTotal);
                        int waitSlices = std::min(80, 20 * attempt);
                        for (int w = 0; w < waitSlices; ++w) {
                            if (abort.aborted()) return false;
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        }
                        continue;
                    }
                    break;
                }
                // FallbackToSingleStream falls through cleanly below with updated resumeOffset!
                resumeOffset = 0;
                if (stat(zipPath.c_str(), &st) == 0 && st.st_size > 0) {
                    resumeOffset = static_cast<uint64_t>(st.st_size);
                }
            }
        }

        // Fallback / small-file path: single-stream with 1 MB SO_RCVBUF & 8 MB write buffer
        CURL* curl = curl_easy_init();
        if (!curl) {
            outErrorReason = "curl init";
            return false;
        }

        FILE* fp = fopen(zipPath.c_str(), resumeOffset > 0 ? "ab" : "wb");
        if (!fp) {
            curl_easy_cleanup(curl);
            outErrorReason = "fopen zip fail";
            return false;
        }

        std::vector<char> ioBuf(kDownloadWriteBufferSize);
        setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

        PortDownloadContext ctx;
        ctx.progressCb = [&progressCb, &prefix, &emitProgress](const std::string& stage, uint64_t dlnow, uint64_t dltotal) {
            std::string pfx = emitProgress.load() ? prefix : (std::string("__BGDL__") + prefix);
            progressCb(pfx + stage, dlnow, dltotal);
        };
        ctx.abort = &abort;
        ctx.emitProgress = &emitProgress;
        ctx.resumeOffset = resumeOffset;
        ctx.totalSize = lastKnownTotal;

        configure_single_port_curl(curl, currentUrl, fp, &ctx, resumeOffset);

        res = curl_easy_perform(curl);
        http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        fflush(fp);
        fclose(fp);
        curl_easy_cleanup(curl);

        if (ctx.totalSize > 0) {
            lastKnownTotal = ctx.totalSize;
        }

        if (abort.aborted()) {
            return false;
        }

        if (resumeOffset > 0 && http_code == 416) {
            if (is_valid_zip_file(zipPath)) {
                downloadOk = true;
                break;
            }
            remove(zipPath.c_str());
            remove(etagPath.c_str());
            lastKnownTotal = 0;
            continue;
        }

        if (res == CURLE_OK && http_code >= 200 && http_code < 300) {
            downloadOk = true;
            break;
        }

        if (resumeOffset > 0 && (res == CURLE_HTTP_RETURNED_ERROR || (http_code >= 400 && http_code < 500 && http_code != 408 && http_code != 429))) {
            remove(zipPath.c_str());
            remove(etagPath.c_str());
            lastKnownTotal = 0;
            if (attempt < kMaxAttempts) {
                continue;
            }
        }

        if (attempt < kMaxAttempts && (is_retryable_curl_error(res, http_code) || (!probe.ok && is_retryable_curl_error(probe.curlCode, probe.httpCode)))) {
            uint64_t curBytes = resumeOffset;
            if (stat(zipPath.c_str(), &st) == 0 && st.st_size > 0) {
                curBytes = static_cast<uint64_t>(st.st_size);
            }
            uint64_t dispTotal = lastKnownTotal >= curBytes ? lastKnownTotal : curBytes;
            std::string retryMsg = make_stage("Reconectando red (" + std::to_string(attempt) + "/" + std::to_string(kMaxAttempts - 1) + ")...");
            progressCb(retryMsg, curBytes, dispTotal);

            int waitSlices = std::min(80, 20 * attempt);
            for (int w = 0; w < waitSlices; ++w) {
                if (abort.aborted()) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        break;
    }

    if (downloadOk) {
        if (!emitProgress.load() && lastKnownTotal > 0) {
            progressCb(make_stage("Descarga lista"), lastKnownTotal, lastKnownTotal);
        }
        return true;
    }
    if (abort.aborted()) {
        return false;
    }
    outErrorReason = !lastSegError.empty()
        ? lastSegError
        : ((res != CURLE_OK) ? std::string(curl_easy_strerror(res)) : ("HTTP " + std::to_string(http_code)));
    return false;
}

struct PrefetchState {
    size_t partIndex = 0;
    std::string url;
    std::string zipPath;
    std::string etagPath;
    std::string prefix;
    std::atomic<bool> emitProgress{false};
    std::atomic<bool> localCancel{false};
    std::atomic<bool> finished{false};
    bool ok = false;
    std::string errorReason;
    std::thread worker;
};

struct PrefetchGuard {
    std::unique_ptr<PrefetchState>& pf;
    ~PrefetchGuard() {
        if (pf) {
            pf->localCancel.store(true);
            if (pf->worker.joinable()) {
                pf->worker.join();
            }
            pf.reset();
        }
    }
};

} // namespace

bool processPortTask(const std::string& id, const std::string& url, const std::string& dataPath, std::atomic<bool>& cancelFlag, std::function<void(const std::string&, uint64_t, uint64_t)> progressCb) {
    SleepLockGuard sleepGuard;

    std::error_code dirEc;
    std::filesystem::create_directories(dataPath, dirEc);

    std::vector<std::string> urls;
    size_t s = 0;
    size_t e = url.find(',');
    while (e != std::string::npos) {
        std::string item = trim_copy(url.substr(s, e - s));
        if (!item.empty()) urls.push_back(item);
        s = e + 1;
        e = url.find(',', s);
    }
    {
        std::string last = trim_copy(url.substr(s));
        if (!last.empty()) urls.push_back(last);
    }

    if (urls.empty()) {
        progressCb("Error: URL de descarga vacia", 0, 0);
        return false;
    }

    std::vector<std::string> doneMarkers;
    doneMarkers.reserve(urls.size());

    // Reusable page-aligned extraction buffers across all parts
    PageAlignedBuf smallExtractBuf;
    PageAlignedBuf asyncExtractBuf0;
    PageAlignedBuf asyncExtractBuf1;
    std::unordered_set<std::string> dirCache;
    dirCache.reserve(512);

    std::unique_ptr<PrefetchState> activePrefetch;
    PrefetchGuard prefetchGuard{activePrefetch};

    auto make_part_paths = [&](size_t idx, std::string& outZip, std::string& outEtag, std::string& outDone, std::string& outPrefix) {
        outZip = dataPath + "/" + id;
        if (urls.size() > 1) {
            outZip += "_part" + std::to_string(idx + 1);
            outPrefix = "[P" + std::to_string(idx + 1) + "/" + std::to_string(urls.size()) + "] ";
        } else {
            outPrefix.clear();
        }
        outZip += ".zip";
        outEtag = outZip + ".etag";
        outDone = outZip + ".done";
    };

    auto stop_prefetch = [&]() {
        if (activePrefetch) {
            activePrefetch->localCancel.store(true);
            if (activePrefetch->worker.joinable()) {
                activePrefetch->worker.join();
            }
            activePrefetch.reset();
        }
    };

    for (size_t u = 0; u < urls.size(); ++u) {
        std::string currentUrl = urls[u];
        std::string zipPath;
        std::string etagPath;
        std::string doneMarker;
        std::string prefix;
        make_part_paths(u, zipPath, etagPath, doneMarker, prefix);
        doneMarkers.push_back(doneMarker);

        // Skip parts that were already downloaded and extracted in a previous run
        struct stat stDone{};
        if (stat(doneMarker.c_str(), &stDone) == 0) {
            if (activePrefetch && activePrefetch->partIndex == u) {
                stop_prefetch();
            }
            continue;
        }

        // 1. ENSURE CURRENT ZIP IS DOWNLOADED (consume background prefetch if started during previous extraction)
        bool downloadOk = false;
        std::string errorReason;

        if (activePrefetch && activePrefetch->partIndex == u) {
            // Unmute live UI progress now that previous extraction finished
            activePrefetch->emitProgress.store(true);
            if (activePrefetch->worker.joinable()) {
                activePrefetch->worker.join();
            }
            downloadOk = activePrefetch->ok;
            errorReason = activePrefetch->errorReason;
            activePrefetch.reset();

            if (cancelFlag.load()) {
                return false;
            }
        }

        if (!downloadOk) {
            AbortSignal fgAbort{cancelFlag, nullptr};
            std::atomic<bool> fgEmit{true};
            downloadOk = download_zip_part(
                currentUrl, zipPath, etagPath, prefix, fgAbort, fgEmit, progressCb, errorReason);
        }

        if (!downloadOk) {
            if (cancelFlag.load()) return false;
            progressCb(std::string("Error: descarga interrumpida (") + errorReason + ")", 0, 0);
            return false;
        }

        // 2. PREFETCH NEXT PART IN BACKGROUND WHILE EXTRACTING CURRENT PART (if >= 4 GB free on SD)
        progressCb(prefix + "Preparando extraccion...", 0, 100);

        size_t nextPartIdx = u + 1;
        while (nextPartIdx < urls.size()) {
            std::string nZip, nEtag, nDone, nPrefix;
            make_part_paths(nextPartIdx, nZip, nEtag, nDone, nPrefix);
            struct stat stNextDone{};
            if (stat(nDone.c_str(), &stNextDone) != 0) {
                break;
            }
            nextPartIdx++;
        }

        bool prefetchActiveForThisExtract = false;
        if (urls.size() > 1 && nextPartIdx < urls.size()) {
            std::error_code spaceEc;
            auto spaceInfo = std::filesystem::space("sdmc:/", spaceEc);
            if (!spaceEc && spaceInfo.available >= kMinFreeSpaceForPrefetch) {
                auto pf = std::make_unique<PrefetchState>();
                pf->partIndex = nextPartIdx;
                pf->url = urls[nextPartIdx];
                std::string unusedDone;
                make_part_paths(nextPartIdx, pf->zipPath, pf->etagPath, unusedDone, pf->prefix);

                PrefetchState* rawPf = pf.get();
                pf->worker = std::thread([rawPf, &cancelFlag, &progressCb]() {
                    AbortSignal bgAbort{cancelFlag, &rawPf->localCancel};
                    rawPf->ok = download_zip_part(
                        rawPf->url,
                        rawPf->zipPath,
                        rawPf->etagPath,
                        rawPf->prefix,
                        bgAbort,
                        rawPf->emitProgress,
                        progressCb,
                        rawPf->errorReason);
                    rawPf->finished.store(true);
                });
                activePrefetch = std::move(pf);
                prefetchActiveForThisExtract = true;
            }
        }

        // 3. EXTRACT THIS ZIP USING 512 KB READ BUFFER + ASYNC DOUBLE-BUFFERED POSIX WRITER + DIR CACHE
        std::string extractLabel = prefix + (prefetchActiveForThisExtract
            ? ("Extrayendo (+ P" + std::to_string(nextPartIdx + 1) + ")...")
            : std::string("Extrayendo..."));

        std::vector<char> zipReadBuf(512 * 1024);
        unzFile uf = open_buffered_zip64(zipPath, zipReadBuf);
        if (uf == NULL) {
            stop_prefetch();
            remove(zipPath.c_str());
            remove(etagPath.c_str());
            progressCb("Error: zip invalido", 0, 0);
            return false;
        }

        unz_global_info64 gi{};
        if (unzGetGlobalInfo64(uf, &gi) != UNZ_OK) {
            unzClose(uf);
            stop_prefetch();
            remove(zipPath.c_str());
            remove(etagPath.c_str());
            progressCb("Error: zip sin info", 0, 0);
            return false;
        }

        if (!smallExtractBuf) {
            smallExtractBuf = alloc_page_aligned(kSmallExtractBufSize);
        }

        bool extractOk = true;
        auto lastExtractProgress = std::chrono::steady_clock::now() - std::chrono::milliseconds(200);

        for (u64 i = 0; i < gi.number_entry; ++i) {
            if (cancelFlag.load()) {
                unzClose(uf);
                return false;
            }

            auto now = std::chrono::steady_clock::now();
            if (i == 0 || i + 1 == gi.number_entry || (now - lastExtractProgress) >= std::chrono::milliseconds(100)) {
                if (prefetchActiveForThisExtract && activePrefetch && activePrefetch->finished.load()) {
                    extractLabel = prefix + "Extrayendo...";
                    prefetchActiveForThisExtract = false;
                }
                progressCb(extractLabel, i, gi.number_entry);
                lastExtractProgress = now;
            }

            char filename_inzip[512];
            unz_file_info64 file_info{};
            if (unzGetCurrentFileInfo64(uf, &file_info, filename_inzip, sizeof(filename_inzip), NULL, 0, NULL, 0) != UNZ_OK) {
                extractOk = false;
                break;
            }

            normalize_zip_relpath(filename_inzip);
            if (filename_inzip[0] == '\0') {
                if (i < gi.number_entry - 1 && unzGoToNextFile(uf) != UNZ_OK) {
                    extractOk = false;
                    break;
                }
                continue;
            }

            std::string extractPath = std::string("sdmc:/") + filename_inzip;
            bool isAppendChunk = false;
            static constexpr char kAppendSuffix[] = ".__append__";
            constexpr size_t kAppendSuffixLen = sizeof(kAppendSuffix) - 1;
            if (extractPath.size() > kAppendSuffixLen &&
                extractPath.compare(extractPath.size() - kAppendSuffixLen, kAppendSuffixLen, kAppendSuffix) == 0) {
                extractPath.resize(extractPath.size() - kAppendSuffixLen);
                isAppendChunk = true;
            }

            if (extractPath.back() == '/') {
                ensure_dir_cached(extractPath, dirCache);
            } else {
                ensure_dir_cached(parent_dir_of(extractPath), dirCache);

                if (unzOpenCurrentFile(uf) == UNZ_OK) {
                    int flags = O_WRONLY | O_CREAT | (isAppendChunk ? O_APPEND : O_TRUNC);
                    int fd = open(extractPath.c_str(), flags, 0666);
                    if (fd >= 0) {
                        if (file_info.uncompressed_size == 0) {
                            // Fast path for empty files (still verify zip stream closes cleanly)
                        } else if (file_info.uncompressed_size > kAsyncExtractThreshold) {
                            if (!asyncExtractBuf0) {
                                asyncExtractBuf0 = alloc_page_aligned(kAsyncExtractBufSize);
                                asyncExtractBuf1 = alloc_page_aligned(kAsyncExtractBufSize);
                            }
                            if (!extract_large_file_async(uf, fd,
                                    asyncExtractBuf0.get(), asyncExtractBuf1.get(),
                                    kAsyncExtractBufSize, cancelFlag)) {
                                extractOk = false;
                            }
                        } else {
                            if (!extract_small_file(uf, fd, smallExtractBuf.get(),
                                    kSmallExtractBufSize, cancelFlag)) {
                                extractOk = false;
                            }
                        }
                        if (close(fd) != 0) {
                            extractOk = false;
                        }
                    } else {
                        extractOk = false;
                    }
                    unzCloseCurrentFile(uf);
                } else {
                    extractOk = false;
                }
            }

            if (!extractOk || cancelFlag.load()) {
                break;
            }

            if (i < gi.number_entry - 1) {
                if (unzGoToNextFile(uf) != UNZ_OK) {
                    extractOk = false;
                    break;
                }
            }
        }

        unzClose(uf);

        if (cancelFlag.load()) {
            // Keep zip intact so resuming re-extracts cleanly without re-downloading
            return false;
        }

        if (!extractOk) {
            remove(zipPath.c_str());
            remove(etagPath.c_str());
            progressCb("Error: fallo al extraer archivos en la microSD", 0, 0);
            return false;
        }

        remove(zipPath.c_str());
        remove(etagPath.c_str());

        // Record checkpoint so resuming later skips this already-extracted part
        FILE* df = fopen(doneMarker.c_str(), "wb");
        if (df) {
            fclose(df);
        }
    }

    // 3. SCAN FOR NSP or NRO in switch/id/
    // NOTE: do NOT call progressCb("Finalizando...") here - download_manager treats that
    // as "task done" and kills the thread before install_forwarder can run.
    // We call it AFTER the forwarder/NSP install is complete.

    std::string searchDir = "sdmc:/switch/" + id;
    std::string nroPath = "";
    std::string nspPath = "";
    std::string anyJpgPath = "";
    int bestNroDepth = 999999;

    auto read_binary_file = [](const std::string& path, std::vector<u8>& out) -> bool {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        if (sz <= 0) {
            fclose(f);
            return false;
        }
        rewind(f);
        out.resize(static_cast<size_t>(sz));
        size_t readN = fread(out.data(), 1, static_cast<size_t>(sz), f);
        fclose(f);
        out.resize(readN);
        return !out.empty();
    };

    if (std::filesystem::exists(searchDir)) {
        std::error_code recEc;
        for (auto it = std::filesystem::recursive_directory_iterator(searchDir, recEc);
             it != std::filesystem::recursive_directory_iterator(); it.increment(recEc)) {
            if (recEc) {
                recEc.clear();
                continue;
            }
            if (!it->is_regular_file(recEc)) {
                continue;
            }
            std::string ext = to_lower_copy(it->path().extension().string());
            if (ext == ".nsp") {
                nspPath = it->path().string();
            } else if (ext == ".nro") {
                int depth = it.depth();
                std::string stem = to_lower_copy(it->path().stem().string());
                bool exactId = (stem == to_lower_copy(id));
                if (nroPath.empty() || (exactId && depth == 0) || depth < bestNroDepth) {
                    nroPath = it->path().string();
                    bestNroDepth = exactId && depth == 0 ? -1 : depth;
                }
            } else if ((ext == ".jpg" || ext == ".jpeg") && anyJpgPath.empty()) {
                anyJpgPath = it->path().string();
            }
        }
    }

    if (!nspPath.empty()) {
        progressCb("Instalando acceso directo NSP...", 1, 1);
        Installer::Core installer;
        if (installer.StartInstallation(nspPath)) {
            FILE* fp = fopen(nspPath.c_str(), "rb");
            if (fp) {
                std::vector<char> ioBuf(1024 * 1024);
                setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

                std::vector<char> buffer(1024 * 1024);
                while (true) {
                    size_t bytes = fread(buffer.data(), 1, buffer.size(), fp);
                    if (bytes == 0) break;
                    if (!installer.WriteData(buffer.data(), bytes)) break;
                    if (cancelFlag.load()) {
                        installer.AbortInstallation();
                        break;
                    }
                }
                fclose(fp);
                if (!cancelFlag.load() && !installer.HasError()) {
                    installer.FinishInstallation();
                } else {
                    installer.AbortInstallation();
                    remove(nspPath.c_str());
                    progressCb("Error: NSP abort 1", 0, 0);
                    return false;
                }
            } else {
                installer.AbortInstallation();
                remove(nspPath.c_str());
                progressCb("Error: NSP abort 2", 0, 0);
                return false;
            }
        } else {
            remove(nspPath.c_str());
            progressCb("Error: NSP abort 3", 0, 0);
            return false;
        }

        remove(nspPath.c_str());
        rmdir(searchDir.c_str()); // Clean up wrapper folder if empty (e.g. shared ounce2nx ports)
    } else if (!nroPath.empty()) {
        progressCb("Instalando acceso directo (Forwarder)...", 1, 1);

        GooniesInstaller::OwoConfig config;
        config.nro_path = nroPath;
        if (nroPath.find("sdmc:") == 0) config.nro_path = nroPath.substr(5);

        std::vector<u8> nroIcon;
        std::string nroName;
        std::string nroAuthor;
        GooniesInstaller::ReadNroAsset(nroPath, nroIcon, nroName, nroAuthor, config.nacp);

        // Icon lookup priority: external icon beside NRO / in searchDir -> embedded ASET icon -> any JPG in folder -> bundled default
        std::string nroDir = std::filesystem::path(nroPath).parent_path().string();
        std::vector<std::string> iconCandidates = {
            nroDir + "/icon.jpg",
            nroDir + "/icon.jpeg",
            searchDir + "/icon.jpg",
            searchDir + "/icon.jpeg",
            anyJpgPath
        };
        for (const auto& candidate : iconCandidates) {
            if (!candidate.empty() && std::filesystem::exists(candidate, dirEc)) {
                if (read_binary_file(candidate, config.icon)) {
                    break;
                }
            }
        }
        if (config.icon.empty() && !nroIcon.empty()) {
            config.icon = std::move(nroIcon);
        }
        if (config.icon.empty()) {
            read_binary_file("romfs:/default_icon.jpg", config.icon);
        }

        config.name = !nroName.empty() ? nroName : id;
        config.author = !nroAuthor.empty() ? nroAuthor : "Port";
        Result fwd_res = GooniesInstaller::install_forwarder(config, NcmStorageId_SdCard);
        if (R_FAILED(fwd_res)) {
            char ebuf[64];
            snprintf(ebuf, sizeof(ebuf), "Error: Forwarder fallo 0x%08X", fwd_res);
            progressCb(ebuf, 0, 0);
            return false;
        }
    }

    // Clean up part checkpoints and temporary port download folder
    for (const auto& marker : doneMarkers) {
        remove(marker.c_str());
    }
    rmdir(dataPath.c_str());

    progressCb("Finalizando instalacion...", 100, 100);
    return true;
}

} // namespace goonies
