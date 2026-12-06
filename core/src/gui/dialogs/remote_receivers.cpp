#include <gui/dialogs/remote_receivers.h>
#include <gui/remote_interface.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/menus/source.h>
#include <gui/tuner.h>
#include <core.h>
#include <imgui.h>
#include <json.hpp>
#include <utils/flog.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <mutex>
#include <regex>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <errno.h>
#endif

#ifdef __APPLE__
#include <curl/curl.h>
#endif

// Radio module interface constants (matches decoder_modules/radio/src/radio_interface.h)
namespace {
    enum {
        RAD_CMD_SET_MODE = 1,
        RAD_CMD_SET_BANDWIDTH = 3
    };
    enum {
        RAD_MODE_NFM = 0,
        RAD_MODE_WFM = 1,
        RAD_MODE_AM = 2,
        RAD_MODE_DSB = 3,
        RAD_MODE_USB = 4,
        RAD_MODE_CW = 5,
        RAD_MODE_LSB = 6
    };
}

namespace remote_receivers {
    struct ReceiverEntry {
        ReceiverType type = RECEIVER_SPYSERVER;
        std::string name;
        std::string location;
        std::string hardware;
        std::string host;
        int port = 5555;
        double minFreq = 0.0;
        double maxFreq = 0.0;
        double defaultFreq = 0.0;
        double bandwidth = 0.0;
        int users = 0;
        int maxUsers = 1;
        bool online = true;
        bool probed = false;
        bool reachable = false;
        int snr = 0;
    };

    std::mutex listMtx;
    std::vector<ReceiverEntry> spyServers;
    std::vector<ReceiverEntry> kiwiServers;
    std::vector<ReceiverEntry> openwebrxServers;
    std::vector<ReceiverEntry> recentServers;

    std::atomic<bool> fetching{false};
    std::atomic<bool> hasFetchedOnce{false};
    std::atomic<bool> stopFetch{false};
    std::thread fetchThread;

    std::string fetchStatus = "Ready";
    bool modalOpen = false;
    int activeTab = 0; // 0: All, 1: SpyServer, 2: KiwiSDR, 3: OpenWebRX, 4: Direct Connect
    char searchBuf[256] = "";
    bool availableOnly = true;
    bool hideUnreachable = true;

    // Direct connect fields
    int directProto = 0; // 0: SpyServer, 1: KiwiSDR, 2: OpenWebRX, 3: SDR++ Server, 4: RTL-TCP
    char directHost[512] = "localhost";
    int directPort = 5555;

    std::string activeLabel;
    bool pendingRadioSetup = false;
    int pendingRadioMode = RAD_MODE_WFM;
    float pendingRadioBw = 180000.0f;

    std::string toLowerStr(const std::string& s) {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return out;
    }

    std::string formatFreqRange(double minF, double maxF) {
        auto fmt = [](double f) -> std::string {
            char buf[32];
            if (f >= 1e9) snprintf(buf, sizeof(buf), "%.2f GHz", f / 1e9);
            else if (f >= 1e6) snprintf(buf, sizeof(buf), "%.1f MHz", f / 1e6);
            else if (f >= 1e3) snprintf(buf, sizeof(buf), "%.0f kHz", f / 1e3);
            else snprintf(buf, sizeof(buf), "%.0f Hz", f);
            return buf;
        };
        return fmt(minF) + " - " + fmt(maxF);
    }

#ifdef __APPLE__
    size_t curlWriteCb(void* contents, size_t size, size_t nmemb, void* userp) {
        size_t total = size * nmemb;
        std::string* str = (std::string*)userp;
        str->append((const char*)contents, total);
        return total;
    }

    bool httpGet(const std::string& url, std::string& outBody, long timeoutSec = 10) {
        CURL* curl = curl_easy_init();
        if (!curl) return false;
        outBody.clear();
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "SDRPlusPlus/1.3");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);
        CURLcode res = curl_easy_perform(curl);
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_easy_cleanup(curl);
        return res == CURLE_OK && httpCode >= 200 && httpCode < 400 && !outBody.empty();
    }
#else
    bool httpGet(const std::string& url, std::string& outBody, long timeoutSec = 10) {
        (void)url; (void)outBody; (void)timeoutSec;
        return false;
    }
#endif

    void parseUrlHostPort(const std::string& url, std::string& hostOut, int& portOut) {
        std::string s = url;
        if (s.rfind("http://", 0) == 0) s = s.substr(7);
        else if (s.rfind("https://", 0) == 0) s = s.substr(8);
        auto slash = s.find('/');
        if (slash != std::string::npos) s = s.substr(0, slash);
        auto colon = s.rfind(':');
        if (colon != std::string::npos) {
            hostOut = s.substr(0, colon);
            try { portOut = std::stoi(s.substr(colon + 1)); }
            catch (...) { portOut = 8073; }
        }
        else {
            hostOut = s;
            portOut = 80;
        }
    }

    void probeTcpReachability(std::vector<ReceiverEntry>& entries, int maxToProbe) {
#ifndef _WIN32
        std::vector<int> indices;
        for (int i = 0; i < (int)entries.size() && (int)indices.size() < maxToProbe; i++) {
            if (entries[i].users < entries[i].maxUsers) {
                indices.push_back(i);
            }
        }
        if (indices.empty()) return;

        // Probe in parallel using worker threads (fast 1.5s timeout per server)
        const int batchSize = 32;
        for (size_t start = 0; start < indices.size() && !stopFetch.load(); start += batchSize) {
            size_t end = std::min(indices.size(), start + batchSize);
            std::vector<std::thread> threads;
            threads.reserve(end - start);
            for (size_t k = start; k < end; k++) {
                int idx = indices[k];
                threads.emplace_back([&entries, idx]() {
                    std::string host = entries[idx].host;
                    std::string portStr = std::to_string(entries[idx].port);
                    bool ok = false;

                    struct addrinfo hints{};
                    hints.ai_family = AF_UNSPEC;
                    hints.ai_socktype = SOCK_STREAM;
                    struct addrinfo* res = nullptr;
                    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) == 0 && res) {
                        for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
                            int s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
                            if (s < 0) continue;
                            int flags = fcntl(s, F_GETFL, 0);
                            fcntl(s, F_SETFL, flags | O_NONBLOCK);
                            int rc = ::connect(s, rp->ai_addr, rp->ai_addrlen);
                            if (rc == 0) {
                                ok = true;
                            }
                            else if (errno == EINPROGRESS) {
                                struct pollfd pfd{};
                                pfd.fd = s;
                                pfd.events = POLLOUT;
                                int pr = poll(&pfd, 1, 1500);
                                int soErr = 0;
                                socklen_t len = sizeof(soErr);
                                if (pr > 0 && getsockopt(s, SOL_SOCKET, SO_ERROR, &soErr, &len) == 0 && soErr == 0) {
                                    ok = true;
                                }
                            }
                            ::close(s);
                            if (ok) break;
                        }
                        freeaddrinfo(res);
                    }

                    entries[idx].probed = true;
                    entries[idx].reachable = ok;
                });
            }
            for (auto& t : threads) {
                if (t.joinable()) t.join();
            }
        }
#else
        (void)entries; (void)maxToProbe;
#endif
    }

    void fetchDirectoryAsync() {
        if (fetching.load()) return;
        if (fetchThread.joinable()) fetchThread.join();

        fetching.store(true);
        {
            std::lock_guard<std::mutex> lck(listMtx);
            fetchStatus = "Fetching & testing live public receivers...";
        }

        fetchThread = std::thread([]() {
            std::vector<ReceiverEntry> newSpy;
            std::vector<ReceiverEntry> newKiwi;
            std::vector<ReceiverEntry> newOwrx;

            // 1. Fetch SpyServer directory
            std::string spyJson;
            if (!stopFetch.load() && httpGet("https://airspy.com/directory/status.json", spyJson, 10)) {
                try {
                    auto j = nlohmann::json::parse(spyJson);
                    if (j.contains("servers") && j["servers"].is_array()) {
                        for (auto& s : j["servers"]) {
                            if (!s.value("online", false)) continue;
                            std::string host = s.value("streamingHost", "");
                            int port = s.value("streamingPort", 5555);
                            if (host.empty()) continue;

                            ReceiverEntry e;
                            e.type = RECEIVER_SPYSERVER;
                            e.host = host;
                            e.port = port;
                            e.hardware = s.value("deviceType", "SDR");
                            std::string desc = s.value("generalDescription", "");
                            std::string owner = s.value("ownerName", "");
                            std::string ant = s.value("antennaType", "");
                            if (!desc.empty() && desc != "no description") {
                                e.name = desc;
                            }
                            else if (!owner.empty() && owner != "anonymous") {
                                e.name = owner + "'s " + e.hardware;
                            }
                            else {
                                e.name = e.hardware + " (" + host + ")";
                            }
                            e.location = !ant.empty() ? ant : (owner != "anonymous" ? owner : "Public SpyServer");
                            e.minFreq = s.value("minimumFrequency", 0.0);
                            e.maxFreq = s.value("maximumFrequency", 1700000000.0);
                            e.defaultFreq = s.value("currentCenterFrequency", 100000000.0);
                            e.bandwidth = s.value("maximumStreamedBandwidth", 1000000.0);
                            e.users = s.value("currentClientCount", 0);
                            e.maxUsers = s.value("maxClients", 1);
                            e.online = true;
                            newSpy.push_back(std::move(e));
                        }
                    }
                }
                catch (const std::exception& ex) {
                    flog::warn("Failed parsing SpyServer directory: {}", ex.what());
                }
            }

            // 2. Fetch KiwiSDR public directory
            std::string kiwiJs;
            if (!stopFetch.load() && httpGet("http://rx.linkfanel.net/kiwisdr_com.js", kiwiJs, 12)) {
                try {
                    auto start = kiwiJs.find('[');
                    auto end = kiwiJs.rfind(']');
                    if (start != std::string::npos && end != std::string::npos && end > start) {
                        std::string arrStr = kiwiJs.substr(start, end - start + 1);
                        // Strip trailing comma before closing bracket if present
                        arrStr = std::regex_replace(arrStr, std::regex(",\\s*\\]$"), "]");
                        auto arr = nlohmann::json::parse(arrStr);
                        for (auto& k : arr) {
                            if (k.value("offline", "yes") != "no") continue;
                            std::string url = k.value("url", "");
                            if (url.rfind("http://", 0) != 0) continue;

                            ReceiverEntry e;
                            e.type = RECEIVER_KIWISDR;
                            parseUrlHostPort(url, e.host, e.port);
                            if (e.host.empty()) continue;

                            e.name = k.value("name", e.host);
                            e.location = k.value("loc", "");
                            std::string ant = k.value("antenna", "");
                            e.hardware = ant.empty() ? "KiwiSDR (0-30 MHz)" : ant;
                            e.minFreq = 0.0;
                            e.maxFreq = 30000000.0;
                            e.defaultFreq = 7100000.0;
                            e.bandwidth = 12000.0;
                            try { e.users = std::stoi(k.value("users", "0")); } catch (...) { e.users = 0; }
                            try { e.maxUsers = std::stoi(k.value("users_max", "4")); } catch (...) { e.maxUsers = 4; }
                            std::string snrStr = k.value("snr", "0");
                            try { e.snr = std::stoi(snrStr); } catch (...) { e.snr = 0; }
                            e.online = true;
                            newKiwi.push_back(std::move(e));
                        }
                    }
                }
                catch (const std::exception& ex) {
                    flog::warn("Failed parsing KiwiSDR directory: {}", ex.what());
                }
            }

            // 3. Fetch OpenWebRX public directory from Receiverbook
            std::string rbHtml;
            if (!stopFetch.load() && httpGet("https://www.receiverbook.de/?types=openwebrx", rbHtml, 10)) {
                try {
                    std::regex linkRe("<a href=\"(http://[^\"]+)\"[^>]*><i[^>]*></i>\\s*([^<]+)</a>");
                    std::sregex_iterator it(rbHtml.begin(), rbHtml.end(), linkRe);
                    std::sregex_iterator endIt;
                    for (; it != endIt; ++it) {
                        std::string url = (*it)[1].str();
                        std::string title = (*it)[2].str();
                        std::string lowerTitle = toLowerStr(title);
                        if (lowerTitle.find("websdr") != std::string::npos ||
                            lowerTitle.find("kiwisdr") != std::string::npos) {
                            continue;
                        }
                        if (url.find("openwebrx.de") != std::string::npos ||
                            url.find("websdr.org") != std::string::npos ||
                            url.find("kiwisdr.com") != std::string::npos) {
                            continue;
                        }

                        ReceiverEntry e;
                        e.type = RECEIVER_OPENWEBRX;
                        parseUrlHostPort(url, e.host, e.port);
                        if (e.host.empty()) continue;

                        e.name = title;
                        e.location = e.host + ":" + std::to_string(e.port);
                        e.hardware = "OpenWebRX Stream";
                        e.minFreq = 0.0;
                        e.maxFreq = 1700000000.0;
                        e.defaultFreq = 0.0;
                        e.users = 0;
                        e.maxUsers = 1;
                        e.online = true;
                        newOwrx.push_back(std::move(e));
                    }
                }
                catch (const std::exception& ex) {
                    flog::warn("Failed parsing Receiverbook OpenWebRX directory: {}", ex.what());
                }
            }

            // Initial sort before probing
            std::sort(newSpy.begin(), newSpy.end(), [](const ReceiverEntry& a, const ReceiverEntry& b) {
                bool aFree = a.users < a.maxUsers;
                bool bFree = b.users < b.maxUsers;
                if (aFree != bFree) return aFree > bFree;
                bool aDesc = a.location != "Public SpyServer" || a.name.find("SpyServer") == std::string::npos;
                bool bDesc = b.location != "Public SpyServer" || b.name.find("SpyServer") == std::string::npos;
                if (aDesc != bDesc) return aDesc > bDesc;
                return a.bandwidth > b.bandwidth;
            });
            std::sort(newKiwi.begin(), newKiwi.end(), [](const ReceiverEntry& a, const ReceiverEntry& b) {
                bool aFree = a.users < a.maxUsers;
                bool bFree = b.users < b.maxUsers;
                if (aFree != bFree) return aFree > bFree;
                return a.snr > b.snr;
            });

            // Publish initial list immediately so UI is responsive
            {
                std::lock_guard<std::mutex> lck(listMtx);
                if (!newSpy.empty()) spyServers = newSpy;
                if (!newKiwi.empty()) kiwiServers = newKiwi;
                if (!newOwrx.empty()) openwebrxServers = newOwrx;
                fetchStatus = "Verifying reachable receivers...";
            }

            // Probe top candidates in parallel so verified reachable receivers appear first
            probeTcpReachability(newSpy, 96);
            probeTcpReachability(newKiwi, 64);
            probeTcpReachability(newOwrx, 64);

            std::sort(newSpy.begin(), newSpy.end(), [](const ReceiverEntry& a, const ReceiverEntry& b) {
                if (a.reachable != b.reachable) return a.reachable > b.reachable;
                if (a.probed != b.probed) return a.probed < b.probed; // keep unprobed above confirmed dead
                bool aFree = a.users < a.maxUsers;
                bool bFree = b.users < b.maxUsers;
                if (aFree != bFree) return aFree > bFree;
                return a.bandwidth > b.bandwidth;
            });
            std::sort(newKiwi.begin(), newKiwi.end(), [](const ReceiverEntry& a, const ReceiverEntry& b) {
                if (a.reachable != b.reachable) return a.reachable > b.reachable;
                if (a.probed != b.probed) return a.probed < b.probed;
                bool aFree = a.users < a.maxUsers;
                bool bFree = b.users < b.maxUsers;
                if (aFree != bFree) return aFree > bFree;
                return a.snr > b.snr;
            });
            std::sort(newOwrx.begin(), newOwrx.end(), [](const ReceiverEntry& a, const ReceiverEntry& b) {
                if (a.reachable != b.reachable) return a.reachable > b.reachable;
                return a.probed < b.probed;
            });

            int spyOk = 0, kiwiOk = 0, owrxOk = 0;
            for (const auto& s : newSpy) if (s.reachable) spyOk++;
            for (const auto& k : newKiwi) if (k.reachable) kiwiOk++;
            for (const auto& o : newOwrx) if (o.reachable) owrxOk++;

            {
                std::lock_guard<std::mutex> lck(listMtx);
                if (!newSpy.empty()) spyServers = std::move(newSpy);
                if (!newKiwi.empty()) kiwiServers = std::move(newKiwi);
                if (!newOwrx.empty()) openwebrxServers = std::move(newOwrx);
                char buf[160];
                snprintf(buf, sizeof(buf), "%d SpyServers · %d KiwiSDRs · %d OpenWebRX verified", spyOk, kiwiOk, owrxOk);
                fetchStatus = buf;
            }
            hasFetchedOnce.store(true);
            fetching.store(false);
        });
    }

    void applyRecommendedDemodForFreq(double freq) {
        int mode = RAD_MODE_NFM;
        float bw = 12500.0f;
        if (freq >= 87500000.0 && freq <= 108500000.0) {
            mode = RAD_MODE_WFM;
            bw = 180000.0f;
        }
        else if (freq >= 118000000.0 && freq <= 137000000.0) {
            mode = RAD_MODE_AM;
            bw = 10000.0f;
        }
        else if (freq < 30000000.0) {
            if (freq >= 7000000.0 && freq < 7300000.0) {
                mode = RAD_MODE_LSB;
                bw = 2700.0f;
            }
            else if (freq >= 14000000.0 && freq < 14350000.0) {
                mode = RAD_MODE_USB;
                bw = 2700.0f;
            }
            else if (freq < 4000000.0) {
                mode = RAD_MODE_LSB;
                bw = 2700.0f;
            }
            else {
                mode = RAD_MODE_AM;
                bw = 9000.0f;
            }
        }
        if (core::modComManager.interfaceExists("Radio")) {
            core::modComManager.callInterface("Radio", RAD_CMD_SET_MODE, &mode, nullptr);
            core::modComManager.callInterface("Radio", RAD_CMD_SET_BANDWIDTH, &bw, nullptr);
        }
    }

    std::string sourceDisplayName(ReceiverType t) {
        switch (t) {
        case RECEIVER_SPYSERVER: return "SpyServer";
        case RECEIVER_KIWISDR: return "KiwiSDR";
        case RECEIVER_OPENWEBRX: return "OpenWebRX";
        case RECEIVER_SDRPP: return "SDR++ Server";
        case RECEIVER_RTLTCP: return "RTL-TCP";
        }
        return "SpyServer";
    }

    std::string sourceIfaceName(ReceiverType t) {
        switch (t) {
        case RECEIVER_SPYSERVER: return "SpyServer Source";
        case RECEIVER_KIWISDR: return "KiwiSDR Source";
        case RECEIVER_OPENWEBRX: return "OpenWebRX Source";
        case RECEIVER_SDRPP: return "SDR++ Server Source";
        case RECEIVER_RTLTCP: return "RTL-TCP Source";
        }
        return "SpyServer Source";
    }

    void connectToReceiver(const ReceiverEntry& entry) {
        if (gui::mainWindow.isPlaying()) {
            gui::mainWindow.setPlayState(false);
        }

        std::string srcName = sourceDisplayName(entry.type);
        std::string ifaceName = sourceIfaceName(entry.type);

        sourcemenu::selectSource(srcName);
        core::configManager.acquire();
        core::configManager.conf["source"] = srcName;
        core::configManager.release(true);

        // Pick sensible starting frequency inside receiver range
        double targetFreq = entry.defaultFreq;
        if (entry.type == RECEIVER_SPYSERVER) {
            if (entry.minFreq <= 100000000.0 && entry.maxFreq >= 100000000.0 && (targetFreq <= 0.0 || targetFreq > entry.maxFreq || targetFreq < entry.minFreq)) {
                targetFreq = 100000000.0;
            }
            else if (targetFreq <= 0.0) {
                targetFreq = (entry.minFreq + std::min(entry.maxFreq, entry.minFreq + 100000000.0)) * 0.5;
            }
        }
        else if (entry.type == RECEIVER_KIWISDR) {
            if (targetFreq <= 0.0 || targetFreq > 30000000.0) {
                targetFreq = 7100000.0;
            }
        }

        if (entry.type == RECEIVER_OPENWEBRX) {
            if (core::modComManager.interfaceExists("Radio")) {
                int rawMode = 7; // RADIO_IFACE_MODE_RAW
                core::modComManager.callInterface("Radio", RAD_CMD_SET_MODE, &rawMode, nullptr);
            }
        }
        else if (targetFreq > 0.0) {
            gui::freqSelect.setFrequency(targetFreq);
            gui::freqSelect.frequencyChanged = false;
            tuner::tune(tuner::TUNER_MODE_CENTER, gui::waterfall.selectedVFO, targetFreq);
            applyRecommendedDemodForFreq(targetFreq);
            core::configManager.acquire();
            core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
            core::configManager.release(true);
        }

        RemoteConnectRequest req;
        req.host = entry.host;
        req.port = entry.port;
        req.initialFreq = targetFreq;
        req.autoStart = true;

        if (core::modComManager.interfaceExists(ifaceName)) {
            core::modComManager.callInterface(ifaceName, REMOTE_IFACE_CMD_CONNECT, &req, nullptr);
        }

        activeLabel = entry.name;

        // Save in recent list
        {
            std::lock_guard<std::mutex> lck(listMtx);
            recentServers.erase(std::remove_if(recentServers.begin(), recentServers.end(), [&](const ReceiverEntry& r) {
                return r.host == entry.host && r.port == entry.port && r.type == entry.type;
            }), recentServers.end());
            recentServers.insert(recentServers.begin(), entry);
            if (recentServers.size() > 5) recentServers.resize(5);
        }

        modalOpen = false;
    }

    void init() {
        // Fetch live directories automatically on startup in the background
        fetchDirectoryAsync();
    }

    void shutdown() {
        stopFetch.store(true);
        if (fetchThread.joinable()) {
            fetchThread.join();
        }
    }

    void update() {
        // Pump pending main-thread async connect completions on remote modules
        const char* ifaces[] = { "KiwiSDR Source", "SpyServer Source", "OpenWebRX Source", "SDR++ Server Source", "RTL-TCP Source" };
        for (const char* iface : ifaces) {
            if (core::modComManager.interfaceExists(iface)) {
                RemoteStatusInfo dummy;
                core::modComManager.callInterface(iface, REMOTE_IFACE_CMD_GET_STATUS, nullptr, &dummy);
            }
        }
    }

    void openModal() {
        modalOpen = true;
        if (!hasFetchedOnce.load() && !fetching.load()) {
            fetchDirectoryAsync();
        }
    }

    bool isModalOpen() {
        return modalOpen;
    }

    bool getActiveRemoteStatus(std::string& outLabel, bool& outConnected, bool& outConnecting, std::string& outError, double& outMinFreq, double& outMaxFreq) {
        std::string cur = sourcemenu::getSelectedSource();
        std::string iface;
        if (cur == "KiwiSDR") iface = "KiwiSDR Source";
        else if (cur == "SpyServer") iface = "SpyServer Source";
        else if (cur == "OpenWebRX") iface = "OpenWebRX Source";
        else if (cur == "SDR++ Server") iface = "SDR++ Server Source";
        else if (cur == "RTL-TCP") iface = "RTL-TCP Source";
        else return false;

        if (!core::modComManager.interfaceExists(iface)) return false;

        RemoteStatusInfo info;
        core::modComManager.callInterface(iface, REMOTE_IFACE_CMD_GET_STATUS, nullptr, &info);
        outConnected = info.connected;
        outConnecting = info.connecting;
        outLabel = info.label;
        outError = info.error;
        outMinFreq = info.minFreq;
        outMaxFreq = info.maxFreq;
        return true;
    }

    void quickConnectBest(ReceiverType type) {
        ReceiverEntry chosen;
        bool found = false;
        {
            std::lock_guard<std::mutex> lck(listMtx);
            const auto& vec = (type == RECEIVER_KIWISDR) ? kiwiServers
                            : (type == RECEIVER_OPENWEBRX) ? openwebrxServers : spyServers;
            for (const auto& e : vec) {
                if (e.reachable && e.users < e.maxUsers) {
                    chosen = e;
                    found = true;
                    break;
                }
            }
            if (!found) {
                for (const auto& e : vec) {
                    if ((!e.probed || e.reachable) && e.users < e.maxUsers) {
                        chosen = e;
                        found = true;
                        break;
                    }
                }
            }
        }
        if (found) {
            connectToReceiver(chosen);
        }
        else {
            openModal();
        }
    }

    void drawModal() {
        if (!modalOpen) return;

        ImVec2 dispSize = ImGui::GetIO().DisplaySize;
        ImVec2 modalSize(std::min(920.0f * style::uiScale, dispSize.x * 0.90f),
                         std::min(620.0f * style::uiScale, dispSize.y * 0.86f));
        ImGui::SetNextWindowSize(modalSize, ImGuiCond_Always);
        ImGui::SetNextWindowPos(ImVec2(dispSize.x * 0.5f, dispSize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));

        ImGui::OpenPopup("Remote Receivers##sdrpp_remote_modal");
        bool keepOpen = true;
        if (ImGui::BeginPopupModal("Remote Receivers##sdrpp_remote_modal", &keepOpen, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) {
            gui::mainWindow.lockWaterfallControls = true;

            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "Listen to Live Public Receivers Worldwide (No Hardware Needed)");
            ImGui::SameLine();
            std::string statusCopy;
            {
                std::lock_guard<std::mutex> lck(listMtx);
                statusCopy = fetchStatus;
            }
            float statusW = ImGui::CalcTextSize(statusCopy.c_str()).x;
            ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - statusW);
            ImGui::TextDisabled("%s", statusCopy.c_str());

            ImGui::Spacing();

            // Filter tabs
            auto drawTabBtn = [&](const char* label, int tabId) {
                bool sel = (activeTab == tabId);
                if (sel) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                }
                if (ImGui::Button(label)) {
                    activeTab = tabId;
                }
                if (sel) {
                    ImGui::PopStyleColor();
                }
            };

            drawTabBtn("All Live", 0);
            ImGui::SameLine();
            drawTabBtn("SpyServer (VHF/UHF)", 1);
            ImGui::SameLine();
            drawTabBtn("KiwiSDR (0-30M HF)", 2);
            ImGui::SameLine();
            drawTabBtn("OpenWebRX (Multi-Band)", 3);
            ImGui::SameLine();
            drawTabBtn("Direct Connect", 4);

            ImGui::SameLine();
            if (fetching.load()) { style::beginDisabled(); }
            float refreshW = 90.0f * style::uiScale;
            ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - refreshW);
            if (ImGui::Button(fetching.load() ? "Refreshing..." : "Refresh", ImVec2(refreshW, 0))) {
                fetchDirectoryAsync();
            }
            if (fetching.load()) { style::endDisabled(); }

            ImGui::Separator();
            ImGui::Spacing();

            if (activeTab == 4) {
                ImGui::TextWrapped("Connect directly to any SpyServer, KiwiSDR, OpenWebRX, SDR++ Server, or RTL-TCP endpoint by hostname or IP address.");
                ImGui::Spacing();

                const char* protos[] = { "SpyServer (5555)", "KiwiSDR (8073)", "OpenWebRX (8073)", "SDR++ Server (5259)", "RTL-TCP (1234)" };
                ImGui::LeftLabel("Protocol");
                ImGui::SetNextItemWidth(260.0f * style::uiScale);
                if (ImGui::Combo("##direct_proto", &directProto, protos, 5)) {
                    if (directProto == 0) directPort = 5555;
                    else if (directProto == 1) directPort = 8073;
                    else if (directProto == 2) directPort = 8073;
                    else if (directProto == 3) directPort = 5259;
                    else directPort = 1234;
                }

                ImGui::LeftLabel("Host / IP");
                ImGui::SetNextItemWidth(260.0f * style::uiScale);
                ImGui::InputText("##direct_host", directHost, sizeof(directHost));

                ImGui::LeftLabel("Port");
                ImGui::SetNextItemWidth(140.0f * style::uiScale);
                ImGui::InputInt("##direct_port", &directPort, 0, 0);

                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                if (ImGui::Button("Connect & Listen##direct_go", ImVec2(180.0f * style::uiScale, 32.0f * style::uiScale))) {
                    ReceiverEntry custom;
                    custom.type = (directProto == 0) ? RECEIVER_SPYSERVER
                                : (directProto == 1) ? RECEIVER_KIWISDR
                                : (directProto == 2) ? RECEIVER_OPENWEBRX
                                : (directProto == 3) ? RECEIVER_SDRPP : RECEIVER_RTLTCP;
                    custom.host = directHost;
                    custom.port = directPort;
                    custom.name = custom.host;
                    custom.minFreq = 0.0;
                    custom.maxFreq = (custom.type == RECEIVER_KIWISDR) ? 30000000.0 : 1700000000.0;
                    custom.defaultFreq = (custom.type == RECEIVER_KIWISDR) ? 7100000.0
                                       : (custom.type == RECEIVER_OPENWEBRX) ? 0.0 : 100000000.0;
                    connectToReceiver(custom);
                }
                ImGui::PopStyleColor();
            }
            else {
                // Search and availability filter
                ImGui::SetNextItemWidth(300.0f * style::uiScale);
                ImGui::InputTextWithHint("##remote_search", "Search by location, band, antenna, or host...", searchBuf, sizeof(searchBuf));
                ImGui::SameLine();
                ImGui::Checkbox("Available slots", &availableOnly);
                ImGui::SameLine();
                ImGui::Checkbox("Hide unreachable", &hideUnreachable);

                ImGui::Spacing();

                std::vector<ReceiverEntry> filtered;
                std::string q = toLowerStr(searchBuf);
                {
                    std::lock_guard<std::mutex> lck(listMtx);
                    auto appendFiltered = [&](const std::vector<ReceiverEntry>& src) {
                        for (const auto& e : src) {
                            if (availableOnly && e.users >= e.maxUsers) continue;
                            if (hideUnreachable && e.probed && !e.reachable) continue;
                            if (!q.empty()) {
                                std::string hay = toLowerStr(e.name + " " + e.location + " " + e.hardware + " " + e.host);
                                if (hay.find(q) == std::string::npos) continue;
                            }
                            filtered.push_back(e);
                        }
                    };
                    if (activeTab == 0 || activeTab == 1) appendFiltered(spyServers);
                    if (activeTab == 0 || activeTab == 2) appendFiltered(kiwiServers);
                    if (activeTab == 0 || activeTab == 3) appendFiltered(openwebrxServers);
                }

                float tableHeight = ImGui::GetContentRegionAvail().y - (38.0f * style::uiScale);
                if (ImGui::BeginTable("##remote_table", 5, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp, ImVec2(0, tableHeight))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 92.0f * style::uiScale);
                    ImGui::TableSetupColumn("Receiver & Location", ImGuiTableColumnFlags_WidthStretch, 2.2f);
                    ImGui::TableSetupColumn("Range", ImGuiTableColumnFlags_WidthFixed, 145.0f * style::uiScale);
                    ImGui::TableSetupColumn("Users", ImGuiTableColumnFlags_WidthFixed, 58.0f * style::uiScale);
                    ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 96.0f * style::uiScale);
                    ImGui::TableHeadersRow();

                    if (filtered.empty()) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(1);
                        if (fetching.load()) {
                            ImGui::TextDisabled("Loading live receivers...");
                        }
                        else {
                            ImGui::TextDisabled("No receivers match your filter. Try Refresh or Direct Connect.");
                        }
                    }
                    else {
                        ImGuiListClipper clipper;
                        clipper.Begin((int)filtered.size());
                        while (clipper.Step()) {
                            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; row++) {
                                const auto& e = filtered[row];
                                ImGui::TableNextRow();
                                ImGui::PushID(row);

                                ImGui::TableSetColumnIndex(0);
                                if (e.type == RECEIVER_SPYSERVER) {
                                    ImGui::TextColored(ImVec4(0.22f, 0.74f, 0.97f, 1.0f), "SpyServer");
                                }
                                else if (e.type == RECEIVER_OPENWEBRX) {
                                    ImGui::TextColored(ImVec4(0.68f, 0.55f, 0.98f, 1.0f), "OpenWebRX");
                                }
                                else {
                                    ImGui::TextColored(ImVec4(0.20f, 0.85f, 0.55f, 1.0f), "KiwiSDR");
                                }
                                if (e.probed && e.reachable) {
                                    ImGui::TextColored(ImVec4(0.20f, 0.85f, 0.55f, 1.0f), "Verified");
                                }
                                else if (e.probed && !e.reachable) {
                                    ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1.0f), "Offline");
                                }

                                ImGui::TableSetColumnIndex(1);
                                ImGui::TextUnformatted(e.name.c_str());
                                if (!e.location.empty() || !e.hardware.empty()) {
                                    ImGui::TextDisabled("%s · %s", e.location.c_str(), e.hardware.c_str());
                                }

                                ImGui::TableSetColumnIndex(2);
                                ImGui::TextUnformatted(formatFreqRange(e.minFreq, e.maxFreq).c_str());

                                ImGui::TableSetColumnIndex(3);
                                bool freeSlot = e.users < e.maxUsers;
                                ImGui::TextColored(freeSlot ? ImVec4(0.20f, 0.85f, 0.55f, 1.0f) : ImVec4(0.95f, 0.45f, 0.35f, 1.0f),
                                                   "%d / %d", e.users, e.maxUsers);

                                ImGui::TableSetColumnIndex(4);
                                if (ImGui::Button("Listen", ImVec2(82.0f * style::uiScale, 0))) {
                                    connectToReceiver(e);
                                }

                                ImGui::PopID();
                            }
                        }
                    }

                    ImGui::EndTable();
                }
            }

            ImGui::Spacing();
            if (ImGui::Button("Close", ImVec2(100.0f * style::uiScale, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                modalOpen = false;
            }
            ImGui::EndPopup();
        }
        if (!keepOpen) {
            modalOpen = false;
        }
    }

    void drawSidebar(void* ctx) {
        (void)ctx;
        float w = ImGui::GetContentRegionAvail().x;

        std::string statusLabel, statusErr;
        bool conn = false;
        bool connectingNow = false;
        double minF = 0.0, maxF = 0.0;
        if (getActiveRemoteStatus(statusLabel, conn, connectingNow, statusErr, minF, maxF)) {
            if (connectingNow) {
                ImGui::TextColored(ImVec4(0.22f, 0.74f, 0.97f, 1.0f), "Connecting to remote...");
            }
            else if (conn) {
                ImGui::TextColored(ImVec4(0.20f, 0.85f, 0.55f, 1.0f), "Live: %s", statusLabel.c_str());
            }
            else if (!statusErr.empty()) {
                ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.40f, 1.0f), "%s", statusErr.c_str());
            }
            else {
                ImGui::TextDisabled("Ready to connect (no hardware needed)");
            }
        }
        else {
            ImGui::TextDisabled("No hardware needed - listen worldwide");
        }

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::Button("Browse Live Receivers...", ImVec2(w, 0))) {
            openModal();
        }
        ImGui::PopStyleColor();

        float halfW = (w - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        if (ImGui::Button("Quick VHF/FM", ImVec2(halfW, 0))) {
            quickConnectBest(RECEIVER_SPYSERVER);
        }
        ImGui::SameLine();
        if (ImGui::Button("Quick HF 0-30M", ImVec2(halfW, 0))) {
            quickConnectBest(RECEIVER_KIWISDR);
        }
        if (ImGui::Button("Quick OpenWebRX Stream", ImVec2(w, 0))) {
            quickConnectBest(RECEIVER_OPENWEBRX);
        }

        std::vector<ReceiverEntry> recCopy;
        {
            std::lock_guard<std::mutex> lck(listMtx);
            recCopy = recentServers;
        }
        if (!recCopy.empty()) {
            ImGui::Spacing();
            ImGui::TextDisabled("Recent Receivers:");
            for (int i = 0; i < (int)recCopy.size(); i++) {
                ImGui::PushID(i);
                if (ImGui::Button((recCopy[i].name + "##recent").c_str(), ImVec2(w, 0))) {
                    connectToReceiver(recCopy[i]);
                }
                ImGui::PopID();
            }
        }
    }
}
