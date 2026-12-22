#include <switch.h>
#include <curl/curl.h>
#include <minizip/unzip.h>
#include <string>
#include <vector>
#include <atomic>
#include <cctype>
#include <chrono>
#include <functional>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <sys/stat.h>
#include <sys/socket.h>
#include <dirent.h>
#include <unistd.h>

#include "download_manager.hpp"
#include "../owo.hpp"
#include "../fs.hpp"
#include "../yati/yati.hpp"
#include "installer/installer_core.hpp"

#ifndef THEGOONIES_VERSION
#define THEGOONIES_VERSION "v3.0.5"
#endif

namespace goonies {

struct PortDownloadContext {
    std::function<void(const std::string&, uint64_t, uint64_t)> progressCb;
    std::atomic<bool>* cancelFlag;
    uint64_t totalSize = 0;
    uint64_t resumeOffset = 0;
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

static size_t write_data(void *ptr, size_t size, size_t nmemb, FILE *stream) {
    return fwrite(ptr, size, nmemb, stream);
}

static int enlarge_port_socket_buffer(void*, curl_socket_t socket, curlsocktype purpose) {
    if (purpose == CURLSOCKTYPE_IPCXN) {
        int size = 256 * 1024;
        setsockopt(socket, SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char*>(&size), sizeof(size));
    }
    return CURL_SOCKOPT_OK;
}

static int progress_callback(void *clientp, double dltotal, double dlnow, double ultotal, double ulnow) {
    (void)ultotal;
    (void)ulnow;
    auto* ctx = static_cast<PortDownloadContext*>(clientp);
    if (ctx->cancelFlag && ctx->cancelFlag->load()) {
        return 1; // Abort download
    }
    double actualTotal = dltotal > 0.0 ? (dltotal + static_cast<double>(ctx->resumeOffset)) : 0.0;
    double actualNow = dlnow + static_cast<double>(ctx->resumeOffset);
    if (actualTotal > 0.0) {
        ctx->totalSize = static_cast<uint64_t>(actualTotal);
        ctx->progressCb("Descargando...", static_cast<uint64_t>(actualNow), ctx->totalSize);
    }
    return 0;
}

static std::string trim_url(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.erase(s.begin());
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.pop_back();
    }
    return s;
}

static bool is_retryable_curl_error(CURLcode res, long http_code) {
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

static bool is_valid_zip_file(const std::string& zipPath) {
    unzFile uf = unzOpen64(zipPath.c_str());
    if (uf == NULL) return false;
    unz_global_info64 gi{};
    bool ok = (unzGetGlobalInfo64(uf, &gi) == UNZ_OK);
    unzClose(uf);
    return ok;
}

static void configure_port_curl(CURL* curl, const std::string& url, FILE* fp, PortDownloadContext* ctx, uint64_t resumeOffset) {
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 256 * 1024L);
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
    if (resumeOffset > 0) {
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(resumeOffset));
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_data);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_PROGRESSFUNCTION, progress_callback);
    curl_easy_setopt(curl, CURLOPT_PROGRESSDATA, ctx);
}

bool processPortTask(const std::string& id, const std::string& url, const std::string& dataPath, std::atomic<bool>& cancelFlag, std::function<void(const std::string&, uint64_t, uint64_t)> progressCb) {
    SleepLockGuard sleepGuard;

    std::error_code dirEc;
    std::filesystem::create_directories(dataPath, dirEc);

    std::vector<std::string> urls;
    size_t s = 0;
    size_t e = url.find(',');
    while (e != std::string::npos) {
        std::string item = trim_url(url.substr(s, e - s));
        if (!item.empty()) urls.push_back(item);
        s = e + 1;
        e = url.find(',', s);
    }
    {
        std::string last = trim_url(url.substr(s));
        if (!last.empty()) urls.push_back(last);
    }

    if (urls.empty()) {
        progressCb("Error: URL de descarga vacia", 0, 0);
        return false;
    }

    std::vector<std::string> doneMarkers;
    doneMarkers.reserve(urls.size());

    for (size_t u = 0; u < urls.size(); ++u) {
        std::string currentUrl = urls[u];
        std::string zipPath = dataPath + "/" + id;
        if (urls.size() > 1) {
            zipPath += "_part" + std::to_string(u + 1);
        }
        zipPath += ".zip";

        std::string doneMarker = zipPath + ".done";
        doneMarkers.push_back(doneMarker);

        std::string prefix = "";
        if (urls.size() > 1) {
            prefix = "[P" + std::to_string(u + 1) + "/" + std::to_string(urls.size()) + "] ";
        }

        // Skip parts that were already downloaded and extracted in a previous run
        struct stat stDone{};
        if (stat(doneMarker.c_str(), &stDone) == 0) {
            continue;
        }

        // 1. DOWNLOAD ZIP (with automatic DNS/Wi-Fi retry & byte-level resume)
        constexpr int kMaxAttempts = 6;
        CURLcode res = CURLE_OK;
        long http_code = 0;
        uint64_t lastKnownTotal = 0;
        bool downloadOk = false;

        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
            if (cancelFlag.load()) {
                // Keep partial zip on disk so Pause -> Resume continues from exact byte!
                return false;
            }

            uint64_t resumeOffset = 0;
            struct stat st{};
            if (stat(zipPath.c_str(), &st) == 0 && st.st_size > 0) {
                resumeOffset = static_cast<uint64_t>(st.st_size);
            }

            CURL* curl = curl_easy_init();
            if (!curl) {
                progressCb("Error: curl init", 0, 0);
                return false;
            }

            FILE* fp = fopen(zipPath.c_str(), resumeOffset > 0 ? "ab" : "wb");
            if (!fp) {
                curl_easy_cleanup(curl);
                progressCb("Error: fopen zip fail", 0, 0);
                return false;
            }

            std::vector<char> ioBuf(256 * 1024);
            setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

            PortDownloadContext ctx;
            ctx.progressCb = [progressCb, prefix](const std::string& stage, uint64_t dlnow, uint64_t dltotal) {
                progressCb(prefix + stage, dlnow, dltotal);
            };
            ctx.cancelFlag = &cancelFlag;
            ctx.resumeOffset = resumeOffset;
            ctx.totalSize = lastKnownTotal;

            configure_port_curl(curl, currentUrl, fp, &ctx, resumeOffset);

            res = curl_easy_perform(curl);
            http_code = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
            fflush(fp);
            fclose(fp);
            curl_easy_cleanup(curl);

            if (ctx.totalSize > 0) {
                lastKnownTotal = ctx.totalSize;
            }

            if (cancelFlag.load()) {
                // Paused or cancelled: preserve partial zip for fast resume
                return false;
            }

            // HTTP 416 Range Not Satisfiable: either the zip is already 100% complete on disk, or range is stale
            if (resumeOffset > 0 && http_code == 416) {
                if (is_valid_zip_file(zipPath)) {
                    downloadOk = true;
                    break;
                }
                remove(zipPath.c_str());
                lastKnownTotal = 0;
                continue;
            }

            if (res == CURLE_OK && http_code >= 200 && http_code < 300) {
                downloadOk = true;
                break;
            }

            // If server rejected our Range header with another HTTP error, discard partial and retry cleanly once
            if (resumeOffset > 0 && (res == CURLE_HTTP_RETURNED_ERROR || (http_code >= 400 && http_code < 500 && http_code != 408 && http_code != 429))) {
                remove(zipPath.c_str());
                lastKnownTotal = 0;
                if (attempt < kMaxAttempts) {
                    continue;
                }
            }

            if (attempt < kMaxAttempts && is_retryable_curl_error(res, http_code)) {
                uint64_t curBytes = resumeOffset;
                if (stat(zipPath.c_str(), &st) == 0 && st.st_size > 0) {
                    curBytes = static_cast<uint64_t>(st.st_size);
                }
                uint64_t dispTotal = lastKnownTotal >= curBytes ? lastKnownTotal : curBytes;
                std::string retryMsg = prefix + "Reconectando red (" + std::to_string(attempt) + "/" + std::to_string(kMaxAttempts - 1) + ")...";
                progressCb(retryMsg, curBytes, dispTotal);

                // Wait 2s, 4s, 6s... in 100ms slices so Pause/Cancel responds immediately
                int waitSlices = 20 * attempt;
                if (waitSlices > 80) waitSlices = 80;
                for (int w = 0; w < waitSlices; ++w) {
                    if (cancelFlag.load()) return false;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                continue;
            }

            break;
        }

        if (!downloadOk) {
            if (cancelFlag.load()) return false;
            std::string reason = (res != CURLE_OK)
                ? std::string(curl_easy_strerror(res))
                : ("HTTP " + std::to_string(http_code));
            progressCb(std::string("Error: descarga interrumpida (") + reason + ")", 0, 0);
            return false;
        }

        // 2. EXTRACT THIS ZIP IMMEDIATELY
        progressCb(prefix + "Preparando extraccion...", 0, 100);

        unzFile uf = unzOpen64(zipPath.c_str());
        if (uf == NULL) {
            remove(zipPath.c_str());
            progressCb("Error: zip invalido", 0, 0);
            return false;
        }

        unz_global_info64 gi;
        if (unzGetGlobalInfo64(uf, &gi) != UNZ_OK) {
            unzClose(uf);
            remove(zipPath.c_str());
            progressCb("Error: zip sin info", 0, 0);
            return false;
        }

        bool extractOk = true;
        for (u64 i = 0; i < gi.number_entry; ++i) {
            if (cancelFlag.load()) {
                unzClose(uf);
                return false;
            }

            progressCb(prefix + "Extrayendo...", i, gi.number_entry);

            char filename_inzip[512];
            unz_file_info64 file_info;
            if (unzGetCurrentFileInfo64(uf, &file_info, filename_inzip, sizeof(filename_inzip), NULL, 0, NULL, 0) != UNZ_OK) {
                extractOk = false;
                break;
            }

            std::string extractPath = std::string("sdmc:/") + filename_inzip;
            bool isAppendChunk = false;
            const std::string appendSuffix = ".__append__";
            if (extractPath.size() > appendSuffix.size() &&
                extractPath.compare(extractPath.size() - appendSuffix.size(), appendSuffix.size(), appendSuffix) == 0) {
                extractPath.resize(extractPath.size() - appendSuffix.size());
                isAppendChunk = true;
            }

            if (extractPath.back() == '/') {
                std::filesystem::create_directories(extractPath, dirEc);
            } else {
                std::filesystem::path p(extractPath);
                std::filesystem::create_directories(p.parent_path(), dirEc);

                if (unzOpenCurrentFile(uf) == UNZ_OK) {
                    FILE* out = fopen(extractPath.c_str(), isAppendChunk ? "ab" : "wb");
                    if (out) {
                        std::vector<char> outBuf(256 * 1024);
                        setvbuf(out, outBuf.data(), _IOFBF, outBuf.size());

                        std::vector<char> buffer(256 * 1024);
                        int readBytes;
                        while ((readBytes = unzReadCurrentFile(uf, buffer.data(), buffer.size())) > 0) {
                            if (fwrite(buffer.data(), 1, static_cast<size_t>(readBytes), out) != static_cast<size_t>(readBytes)) {
                                extractOk = false;
                                break;
                            }
                            if (cancelFlag.load()) break;
                        }
                        if (readBytes < 0) {
                            extractOk = false;
                        }
                        fclose(out);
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
            // Keep zip intact so resuming re-extracts cleanly without re-downloading 1.85 GB
            return false;
        }

        if (!extractOk) {
            remove(zipPath.c_str());
            progressCb("Error: fallo al extraer archivos en la microSD", 0, 0);
            return false;
        }

        remove(zipPath.c_str()); // Clean up zip immediately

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

    if (std::filesystem::exists(searchDir)) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(searchDir)) {
            std::string ext = entry.path().extension().string();
            if (ext == ".nsp") {
                nspPath = entry.path().string();
            } else if (ext == ".nro" && nroPath.empty()) {
                nroPath = entry.path().string();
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
        GooniesInstaller::OwoConfig config;
        config.nro_path = nroPath;
        if (nroPath.find("sdmc:") == 0) config.nro_path = nroPath.substr(5);

        std::string iconPath = searchDir + "/icon.jpg";
        if (std::filesystem::exists(iconPath)) {
            FILE* ficon = fopen(iconPath.c_str(), "rb");
            if (ficon) {
                fseek(ficon, 0, SEEK_END);
                size_t sz = ftell(ficon);
                rewind(ficon);
                config.icon.resize(sz);
                fread(config.icon.data(), 1, sz, ficon);
                fclose(ficon);
            }
        }

        config.name = id;
        config.author = "Port";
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
