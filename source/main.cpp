#include <curl/curl.h>
#include <switch.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdexcept>
#include <algorithm>
#include <borealis.hpp>
#include <SDL2/SDL_mixer.h>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include "app_state.hpp"
std::atomic<bool> g_appExiting{false};
#include <mutex>
#include <usbhsfs.h>
extern "C" {
#include <ipcext/es.h>
}
#include "app/catalog_service.hpp"
#include "app/download_manager.hpp"
#include "app/game_metadata_service.hpp"
#include "installer/installer_core.hpp"
#include "mtp/haze_helper.hpp"
#include "app/installed_title_service.hpp"
#include "app/homebrew_service.hpp"
#include "app/nx_versions_service.hpp"

#include "ui/catalog/catalog_view.hpp"
#include "linkuser.hpp"
#include "ui/main_menu.hpp"
#include "ui/common/ui_helpers.hpp"
#include "app/update_service.hpp"
#include "ui/theme.hpp"
#include <borealis/views/progress_spinner.hpp>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <cstring>

bool sync_time_ntp() {
    if (R_FAILED(timeInitialize())) return false;
    bool success = false;
    int sockfd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sockfd >= 0) {
        struct timeval tv;
        tv.tv_sec = 4;
        tv.tv_usec = 0;
        setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
        setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
        struct hostent *server = gethostbyname("pool.ntp.org");
        if (server != NULL) {
            struct sockaddr_in serv_addr;
            memset(&serv_addr, 0, sizeof(serv_addr));
            serv_addr.sin_family = AF_INET;
            memcpy((char *)&serv_addr.sin_addr.s_addr, (char *)server->h_addr, server->h_length);
            serv_addr.sin_port = htons(123);
            unsigned char msg[48] = {0};
            msg[0] = 0x1B;
            if (sendto(sockfd, msg, sizeof(msg), 0, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) >= 0) {
                struct sockaddr_in sender;
                socklen_t sender_len = sizeof(sender);
                if (recvfrom(sockfd, msg, sizeof(msg), 0, (struct sockaddr *)&sender, &sender_len) >= 0) {
                    uint32_t seconds = (msg[40] << 24) | (msg[41] << 16) | (msg[42] << 8) | msg[43];
                    uint64_t unix_time = seconds - 2208988800ULL;
                    timeSetCurrentTime(TimeType_UserSystemClock, unix_time);
                    success = true;
                }
            }
        }
        close(sockfd);
    }
    timeExit();
    return success;
}

using goonies::AppSettings;
using goonies::CatalogService;
using goonies::DownloadManager;
using goonies::GameMetadataService;
using goonies::InstalledTitleService;
using goonies::HomebrewService;
using namespace goonies::ui;

int main(int argc, char* argv[]) {
    std::string nroPath = "sdmc:/switch/thegoonies/TheGooniesInstaller.nro";
    if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
        std::string arg0 = argv[0];
        if (arg0.find("sdmc:/") == 0) {
            nroPath = arg0;
        } else if (!arg0.empty() && arg0.front() == '/') {
            nroPath = "sdmc:" + arg0;
        }
    }
    
    // Check if we are running as the temporary update staging file
    bool isUpdateLaunch = false;
    std::string originalPath = "";
    
    for (int i = 0; i < argc; ++i) {
        if (argv[i] == nullptr) continue;
        std::string arg = argv[i];
        if (arg.find("--finish-update") != std::string::npos) {
            isUpdateLaunch = true;
            for (int j = i + 1; j < argc; ++j) {
                if (argv[j] == nullptr) continue;
                if (!originalPath.empty()) originalPath += " ";
                originalPath += argv[j];
            }
            break;
        }
    }

    // Fallback: if launched directly as *.nro.update (even if hbloader dropped/split args),
    // derive originalPath by stripping ".update".
    const std::string updateSuffix = ".update";
    if (nroPath.size() > updateSuffix.size() &&
        nroPath.compare(nroPath.size() - updateSuffix.size(), updateSuffix.size(), updateSuffix) == 0) {
        isUpdateLaunch = true;
        if (originalPath.empty()) {
            originalPath = nroPath.substr(0, nroPath.size() - updateSuffix.size());
        }
    }
    
    // Strip quotes from originalPath if they exist
    if (!originalPath.empty() && originalPath.front() == '"' && originalPath.back() == '"') {
        originalPath = originalPath.substr(1, originalPath.length() - 2);
    }
    
    if (isUpdateLaunch && !originalPath.empty()) {
        std::string actualSrcPath = originalPath + ".update";
        std::string tmpPath = originalPath + ".tmp";
        
        unlink(tmpPath.c_str());

        // Copy to .tmp using chunked read/write to avoid huge single allocations
        bool copyOk = false;
        FILE* in = fopen(actualSrcPath.c_str(), "rb");
        if (in) {
            FILE* out = fopen(tmpPath.c_str(), "wb");
            if (out) {
                char chunk[65536];
                size_t bytes;
                copyOk = true;
                while ((bytes = fread(chunk, 1, sizeof(chunk), in)) > 0) {
                    if (fwrite(chunk, 1, bytes, out) != bytes) {
                        copyOk = false;
                        break;
                    }
                }
                fflush(out);
                fclose(out);
            }
            fclose(in);
        }

        if (copyOk) {
            unlink(originalPath.c_str());
            rename(tmpPath.c_str(), originalPath.c_str());
            fsdevCommitDevice("sdmc");
            svcSleepThread(500000000ULL); // 0.5s
        }
        
        unlink(actualSrcPath.c_str());
        unlink(tmpPath.c_str());
        
        // Exit to hbmenu cleanly. Do NOT use envSetNextLoad, as it causes system panic
        // when trying to launch a freshly overwritten NRO from an .update instance.
        return 0;
    }
    
    // If we just updated, clean up the temporary update file on normal launch
    std::string tempUpdatePath = nroPath + ".update";
    if (access(tempUpdatePath.c_str(), F_OK) == 0) {
        unlink(tempUpdatePath.c_str());
    }
    
    goonies::UpdateService updater(nroPath);
    updater.discardStaged();

    // Check if launched in Library Applet Mode (Album mode without Title Override)
    AppletType at = appletGetAppletType();
    if (at == AppletType_LibraryApplet || at == AppletType_OverlayApplet) {
        consoleInit(NULL);
        printf("\n====================================================\n");
        printf(" THE GOONIES APP REQUIERE ACCESO TOTAL A LA MEMORIA\n");
        printf(" THE GOONIES APP REQUIRES FULL MEMORY ACCESS\n");
        printf("====================================================\n\n");
        printf(" Por favor, abre cualquier juego manteniendo pulsado 'R'\n");
        printf(" para abrir el Homebrew Menu en modo Acceso Total.\n\n");
        printf(" Please launch any game while holding 'R' to open\n");
        printf(" the Homebrew Menu with full memory access.\n\n");
        printf(" Pulsa + o HOME para salir / Press + or HOME to exit.\n");
        printf("====================================================\n");
        consoleUpdate(NULL);
        
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            u64 kDown = padGetButtonsDown(&pad);
            if (kDown & HidNpadButton_Plus) break;
            svcSleepThread(50000000ULL);
        }
        consoleExit(NULL);
        return 0;
    }

    mkdir("sdmc:/switch", 0755);
    mkdir("sdmc:/switch/thegoonies", 0755);

    bool curlReady = false;
    bool ncmReady = false;
    bool nsReady = false;
    bool esReady = false;
    bool socketReady = false;
    bool setsysReady = false;
    bool nifmReady = false;
    bool psmReady = false;

    mkdir("sdmc:/switch/thegoonies/logs", 0777);
    std::ofstream logOut("sdmc:/switch/thegoonies/logs/debug_log.txt", std::ios::out | std::ios::trunc);
    std::mutex logMutex;
    auto writeLog = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lock(logMutex);
        logOut << msg << std::endl;
        logOut.flush();
        brls::Logger::info("{}", msg);
    };

    writeLog("Starting app");

    // (moved usbHsFsInitialize to after setsys)

    if (R_SUCCEEDED(romfsInit())) {
        writeLog("romfsInit OK");
    } else {
        writeLog("romfsInit FAILED");
    }

    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        writeLog("plInitialize OK");
    } else {
        writeLog("plInitialize FAILED");
    }

    bool nvReady = false;
    Result nvRc = nvInitialize();
    if (R_SUCCEEDED(nvRc)) {
        nvReady = true;
        writeLog("nvInitialize OK");
    } else {
        writeLog("nvInitialize FAILED (non-fatal)");
    }

    if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
        nifmReady = true;
        writeLog("nifmInitialize OK");
    } else {
        writeLog("nifmInitialize FAILED (non-fatal)");
    }

    if (R_SUCCEEDED(psmInitialize())) {
        psmReady = true;
        writeLog("psmInitialize OK");
    } else {
        writeLog("psmInitialize FAILED (non-fatal)");
    }

    std::FILE* borealisLogFile = std::fopen("sdmc:/switch/thegoonies/logs/borealis_log.txt", "w");
    if (borealisLogFile) {
        setvbuf(borealisLogFile, NULL, _IONBF, 0);
        brls::Logger::setLogOutput(borealisLogFile);
    }

    // Clean up old log files from root directory that were left by older versions
    unlink("sdmc:/switch/thegoonies/debug_log.txt");
    unlink("sdmc:/switch/thegoonies/borealis_log.txt");
    // Invalidate the downloaded cheats ZIP cache automatically on every session start
    unlink("sdmc:/switch/thegoonies/cheats.zip");

    try {
        brls::Logger::setLogLevel(brls::LogLevel::LOG_DEBUG);

        // 1. Initialize Settings and Language IMMEDIATELY
        const char* BundledCatalogPath = "romfs:/catalog/switch_games.json";
        AppSettings settings("sdmc:/switch/thegoonies/settings.json", BundledCatalogPath);
        std::string loadError;
        settings.load(loadError);
        writeLog("settings.load OK");
        
        if (settings.get().language == 1) {
            brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_ES;
        } else if (settings.get().language == 2) {
            brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_EN_US;
        } else if (settings.get().language == 3) {
            brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_PT_BR;
        } else {
            brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_ES; // Default to ES initially
        }
        
        // 2. Initialize Borealis Window IMMEDIATELY (Instant startup under 1 second)
        appletSetFocusHandlingMode(AppletFocusHandlingMode_NoSuspend);
        NWindow* win = nwindowGetDefault();
        if (win) {
            nwindowSetDimensions(win, 1280, 720);
        }

        if (!brls::Application::init()) {
            throw std::runtime_error("Unable to init Borealis application");
        }
        writeLog("brls::Application::init OK");

        bool mixerInit = false;
        if (Mix_OpenAudio(44100, MIX_DEFAULT_FORMAT, 2, 2048) < 0) {
            writeLog(std::string("Mix_OpenAudio failed: ") + Mix_GetError());
        } else {
            mixerInit = true;
            Mix_AllocateChannels(16);
            writeLog("Mix_OpenAudio OK (16 channels)");
        }

        if (brls::Application::getAudioPlayer()) {
            brls::Application::getAudioPlayer()->setEnabled(settings.get().enableSoundEffects);
            brls::Application::getAudioPlayer()->load(brls::SOUND_FOCUS_CHANGE);
            brls::Application::getAudioPlayer()->load(brls::SOUND_CLICK);
            brls::Application::getAudioPlayer()->load(brls::SOUND_BACK);
            writeLog("UI sound effects preloaded OK");
        }
        
        Mix_Music *bgmMusic = nullptr;
        if (mixerInit) {
            bgmMusic = Mix_LoadMUS("romfs:/bgm.mp3");
            if (bgmMusic) {
                writeLog("bgm.mp3 loaded");
                if (settings.get().enableBackgroundMusic) {
                    Mix_PlayMusic(bgmMusic, -1);
                }
            } else {
                writeLog(std::string("Failed to load bgm.mp3: ") + Mix_GetError());
            }
        }

        goonies::ui::theme::registerColors();

        brls::Application::createWindow("The Goonies APP");
        brls::Application::setGlobalQuit(true);
        brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::DARK);
        writeLog("createWindow OK");

        // 3. Initialize Sockets with expanded pool (~13 MB) and 1 MB initial RX window
        // Eliminates ENOBUFS errors and accelerates multi-connection curl transfers
#ifdef __SWITCH__
        SocketInitConfig cfg = *(socketGetDefaultInitConfig());
        cfg.num_bsd_sessions = 16;
        cfg.sb_efficiency = 8;
        cfg.tcp_tx_buf_size = 0x10000;        // 64 KB
        cfg.tcp_rx_buf_size = 0x100000;       // 1 MB initial RX window
        cfg.tcp_tx_buf_max_size = 0x40000;    // 256 KB
        cfg.tcp_rx_buf_max_size = 0x180000;   // 1.5 MB
        cfg.udp_rx_buf_size = 0x8000;         // 32 KB
        cfg.udp_tx_buf_size = 0x4000;         // 16 KB

        Result sockRc = socketInitialize(&cfg);
        if (R_FAILED(sockRc)) {
            // Smaller pool (~6.4 MB) fallback if needed
            cfg.sb_efficiency = 4;
            sockRc = socketInitialize(&cfg);
        }
        if (R_FAILED(sockRc)) {
            sockRc = socketInitializeDefault();
        }
        if (R_SUCCEEDED(sockRc)) {
            socketReady = true;
            writeLog("socketInitialize OK (13MB pool)");
        } else {
            writeLog("socketInitialize FAILED (non-fatal)");
        }
#else
        socketReady = true;
#endif

        // (usbHsFsInitialize moved down)

        CURLcode curlResult = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (curlResult == CURLE_OK) {
            curlReady = true;
        }

        Result rc = ncmInitialize();
        if (R_SUCCEEDED(rc)) {
            ncmReady = true;
            writeLog("ncmInitialize OK");
        } else {
            writeLog("ncmInitialize FAILED (non-fatal)");
        }

        rc = nsInitialize();
        if (R_SUCCEEDED(rc)) {
            nsReady = true;
            writeLog("nsInitialize OK");
        } else {
            writeLog("nsInitialize FAILED (non-fatal)");
        }

        rc = esInitialize();
        if (R_SUCCEEDED(rc)) {
            esReady = true;
            writeLog("esInitialize OK");
        } else {
            writeLog("esInitialize FAILED (non-fatal)");
        }

        rc = accountInitialize(AccountServiceType_System);
        if (R_FAILED(rc)) {
            rc = accountInitialize(AccountServiceType_Application);
        }
        bool accountReady = R_SUCCEEDED(rc);
        if (accountReady) writeLog("accountInitialize OK");

        rc = setsysInitialize();
        setsysReady = R_SUCCEEDED(rc);
        if (setsysReady) {
            writeLog("setsysInitialize OK");
            setsysSetUsb30EnableFlag(settings.get().enableUsb30);
            if (settings.get().enableUsb30) {
                writeLog("USB set to 3.0");
            } else {
                writeLog("USB forced to 2.0");
            }
        }
        
        Result usbRc = usbHsFsInitialize(0);
        if (R_SUCCEEDED(usbRc)) {
            writeLog("usbHsFsInitialize OK");
        } else {
            writeLog("usbHsFsInitialize FAILED (non-fatal)");
        }
        
        DownloadManager* download_manager = new DownloadManager("sdmc:/switch/thegoonies");
        CatalogService* catalog_service = new CatalogService("sdmc:/switch/thegoonies", BundledCatalogPath);
        GameMetadataService* metadata_service = new GameMetadataService("sdmc:/switch/thegoonies");
        InstalledTitleService* installed_service = new InstalledTitleService("sdmc:/switch/thegoonies");
        download_manager->setInstalledTitleService(installed_service);
        HomebrewService* homebrew_service = new HomebrewService();
        writeLog("Services constructed OK");

        // Load installed games in the background thread to avoid blocking boot

        // Push a loading screen to prevent black screen
        brls::Box* loadingBox = new brls::Box(brls::Axis::COLUMN);
        loadingBox->setAlignItems(brls::AlignItems::CENTER);
        loadingBox->setJustifyContent(brls::JustifyContent::CENTER);
        
        brls::Label* loadingLabel = new brls::Label();
        loadingLabel->setText(t("Iniciando The Goonies APP...\nSincronizando hora y actualizando catalogo...\n(Se paciente mientras se actualiza el catalogo)", 
                                "Starting The Goonies APP...\nSyncing time and updating catalog...\n(Please be patient while the catalog updates)", 
                                "Iniciando The Goonies APP...\nSincronizando hora e atualizando catalogo...\n(Por favor, seja paciente enquanto o catalogo e atualizado)"));
        loadingLabel->setFontSize(24);
        loadingLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        loadingLabel->setMarginBottom(40);
        
        loadingBox->addView(loadingLabel);
        
        brls::Application::pushActivity(new brls::Activity(loadingBox));
        writeLog("pushActivity LoadingScreen OK");

        std::thread initThread([&]() {
            std::string err;
            if (g_appExiting) return;

            writeLog("Iniciando sincronizacion NTP...");
            if (sync_time_ntp()) {
                writeLog("NTP Sync OK");
            } else {
                writeLog("NTP Sync FAILED");
            }
            if (g_appExiting) return;

            installed_service->refresh(err);
            if (g_appExiting) return;

            writeLog("Cargando versiones oficiales...");
            goonies::NxVersionsService::instance().init();
            if (g_appExiting) return;

            // Load shop catalog and metadata in background before pushing the Main Menu
            catalog_service->load(err);
            if (g_appExiting) return;
            metadata_service->load(err);
            if (g_appExiting) return;

            // Fetch latest from the internet so the catalog is ready to go
            writeLog("Descargando catalogo online...");
            std::vector<goonies::CatalogEntry> parsedCatalog;
            if (catalog_service->fetchLatest(parsedCatalog, err)) {
                catalog_service->adopt(std::move(parsedCatalog));
            }
            if (g_appExiting) return;

            goonies::MetadataSnapshot parsedMeta;
            if (metadata_service->fetchLatest(parsedMeta, err)) {
                metadata_service->adopt(std::move(parsedMeta));
            }

            brls::sync([&]() {
                if (g_appExiting) return;
                brls::Application::popActivity(); // Pop LoadingScreen
                
                goonies::ui::MainMenu* rootFrame = new goonies::ui::MainMenu(
                    download_manager, catalog_service, metadata_service, 
                    installed_service, &settings, homebrew_service, &updater);
                brls::Application::pushActivity(new brls::Activity(rootFrame));
                
                // Show language selection dialog on first run
                if (settings.get().language == 0) {
                    brls::Dialog* langDialog = new brls::Dialog("Selecciona tu idioma / Select your language");
                    langDialog->addButton("Español", [&]() {
                        brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_ES;
                        auto vals = settings.get();
                        vals.language = 1;
                        std::string updateErr;
                        settings.update(vals, updateErr);
                        brls::Application::notify("Idioma guardado: Español. Reinicia la app para aplicar.");
                    });
                    langDialog->addButton("English", [&]() {
                        brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_EN_US;
                        auto vals = settings.get();
                        vals.language = 2;
                        std::string updateErr;
                        settings.update(vals, updateErr);
                        brls::Application::notify("Language saved: English. Restart app to apply.");
                    });
                    langDialog->addButton("Português", [&]() {
                        brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_PT_BR;
                        auto vals = settings.get();
                        vals.language = 3;
                        std::string updateErr;
                        settings.update(vals, updateErr);
                        brls::Application::notify("Idioma guardado: Português. Reinicie o aplicativo para aplicar.");
                    });
                    langDialog->open();
                }
            });
        });

        brls::Application::getExitEvent()->subscribe([] {
            g_appExiting = true;
        });

        // Run the main loop
        int frameCount = 0;
        bool wasBgmEnabled = settings.get().enableBackgroundMusic;
        std::unordered_map<std::string, goonies::DownloadStatus> lastTaskStatus;
        uint64_t lastDownloadScanMs = 0;

        // Guard against "ghost" focus boxes: RecyclerFrame removes recycled
        // cells from its content box without clearing their parent pointer, so
        // a focused cell that got recycled keeps drawing its highlight at its
        // stale position and swallows input. If the focused view is no longer
        // reachable from its parent chain, hand focus to the top activity.
        // Also treat focus as stale when it sits in a different activity than
        // the one on top (e.g. a list view refreshing while a detail page is open).
        auto focusIsDetached = [](brls::View* v, brls::View* topRoot) {
            brls::View* root = v;
            for (brls::View* cur = v; cur && cur->hasParent(); cur = cur->getParent()) {
                auto& siblings = cur->getParent()->getChildren();
                if (std::find(siblings.begin(), siblings.end(), cur) == siblings.end())
                    return true;
                root = cur->getParent();
            }
            return topRoot && root != topRoot;
        };

        while (brls::Application::mainLoop()) {
            frameCount++;
            if (brls::View* focus = brls::Application::getCurrentFocus();
                focus && !brls::Application::isInputBlocks()) {
                auto stack = brls::Application::getActivitiesStack();
                if (!stack.empty() && stack.back() &&
                    focusIsDetached(focus, stack.back()->getContentView())) {
                    brls::View* target = stack.back()->getDefaultFocus();
                    if (target && target != focus)
                        brls::Application::giveFocus(target);
                }
            }
            if (frameCount % 60 == 1) {
                writeLog("Main: pumping UI loop, frame " + std::to_string(frameCount));
            }

            uint64_t frameNowMs = brls::getCPUTimeUsec() / 1000;
            if (frameNowMs - lastDownloadScanMs >= 1000) {
                lastDownloadScanMs = frameNowMs;
                std::unordered_set<std::string> seen;
                for (const goonies::DownloadTask& task : download_manager->snapshot()) {
                    seen.insert(task.id);
                    auto previous = lastTaskStatus.find(task.id);
                    if (previous == lastTaskStatus.end()) {
                        lastTaskStatus[task.id] = task.status;
                        continue;
                    }
                    if (previous->second == task.status)
                        continue;
                    lastTaskStatus[task.id] = task.status;
                    if (task.status == goonies::DownloadStatus::Completed)
                        brls::Application::notify("Descarga completada: " + task.name);
                    else if (task.status == goonies::DownloadStatus::Installed)
                        brls::Application::notify("Instalacion finalizada: " + task.name);
                    else if (task.status == goonies::DownloadStatus::Error)
                        brls::Application::notify("Error en la descarga: " + task.name);
                }
                for (auto it = lastTaskStatus.begin(); it != lastTaskStatus.end();) {
                    if (seen.count(it->first) == 0)
                        it = lastTaskStatus.erase(it);
                    else
                        ++it;
                }
            }
            
            if (mixerInit && bgmMusic) {
                bool isBgmEnabled = settings.get().enableBackgroundMusic;
                if (isBgmEnabled != wasBgmEnabled) {
                    if (isBgmEnabled) {
                        if (Mix_PlayingMusic() == 0) {
                            Mix_PlayMusic(bgmMusic, -1);
                        } else {
                            Mix_ResumeMusic();
                        }
                    } else {
                        Mix_PauseMusic();
                    }
                    wasBgmEnabled = isBgmEnabled;
                }
            }
        }
        g_appExiting = true;
        writeLog("Main loop EXITED. Application closing normally.");
        
        download_manager->shutdown();

        if (bgmMusic) {
            Mix_FreeMusic(bgmMusic);
            bgmMusic = nullptr;
        }
        if (mixerInit) {
            Mix_CloseAudio();
        }

        if (initThread.joinable()) {
            initThread.join();
        }

        // Gracefully shutdown background threads before local services are destroyed
        // MTP::Exit();

    } catch (const std::exception& e) {
        std::string errMsg = std::string("Fatal error: ") + e.what();
        writeLog(errMsg);
        consoleInit(NULL);
        printf("\n====================================================\n");
        printf(" ERROR AL INICIAR / FATAL ERROR\n");
        printf("====================================================\n\n");
        printf(" Details: %s\n\n", e.what());
        printf(" Log guardado en / Log file saved at:\n");
        printf(" sdmc:/switch/thegoonies/logs/debug_log.txt\n\n");
        printf(" Pulsa + o HOME para salir / Press + or HOME to exit.\n");
        printf("====================================================\n");
        consoleUpdate(NULL);
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            u64 kDown = padGetButtonsDown(&pad);
            if (kDown & HidNpadButton_Plus) break;
            svcSleepThread(50000000ULL);
        }
        consoleExit(NULL);
    } catch (...) {
        writeLog("Unknown fatal error caught");
        consoleInit(NULL);
        printf("\n====================================================\n");
        printf(" ERROR DESCONOCIDO / UNKNOWN FATAL ERROR\n");
        printf("====================================================\n\n");
        printf(" Log guardado en / Log file saved at:\n");
        printf(" sdmc:/switch/thegoonies/logs/debug_log.txt\n\n");
        printf(" Pulsa + o HOME para salir / Press + or HOME to exit.\n");
        printf("====================================================\n");
        consoleUpdate(NULL);
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            u64 kDown = padGetButtonsDown(&pad);
            if (kDown & HidNpadButton_Plus) break;
            svcSleepThread(50000000ULL);
        }
        consoleExit(NULL);
    } 

    // Cleanup
    if (nvReady) nvExit();
    if (psmReady) psmExit();
    if (nifmReady) nifmExit();
    usbHsFsExit();
    if (nsReady) nsExit();
    if (ncmReady) ncmExit();
    if (esReady) esExit();
    accountExit();
    if (setsysReady) setsysExit();
    if (curlReady) curl_global_cleanup();
    if (socketReady) socketExit();
    plExit();
    romfsExit();

    // Exit
    if (goonies::linkuser::g_shouldReboot) {
        goonies::linkuser::rebootSystem();
    }
    return EXIT_SUCCESS;
}
