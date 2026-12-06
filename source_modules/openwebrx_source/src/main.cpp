#include "openwebrx_client.h"
#include <imgui.h>
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/smgui.h>
#include <gui/remote_interface.h>
#include <gui/tuner.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <config.h>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "openwebrx_source",
    /* Description:     */ "OpenWebRX remote receiver source module for SDR++",
    /* Author:          */ "SDR++ Modern",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

ConfigManager config;

namespace {
    const char* OWRX_MODES[] = { "wfm", "nfm", "am", "usb", "lsb", "cw" };
    const char* OWRX_MODE_LABELS[] = { "WFM (HD)", "NFM", "AM", "USB", "LSB", "CW" };
    const int OWRX_LOW_CUTS[] = { -75000, -4000, -4500, 300, -2800, 300 };
    const int OWRX_HIGH_CUTS[] = { 75000, 4000, 4500, 2800, -300, 800 };

    enum {
        RAD_CMD_SET_MODE = 1,
        RAD_MODE_RAW = 7
    };
}

class OpenWebRXSourceModule : public ModuleManager::Instance {
public:
    OpenWebRXSourceModule(std::string name) {
        this->name = name;

        config.acquire();
        std::string host = config.conf.value("hostname", std::string("thomas0177.ddns.net"));
        port = config.conf.value("port", 8077);
        config.release();

        snprintf(hostname, sizeof(hostname), "%s", host.c_str());

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;

        sigpath::sourceManager.registerSource("OpenWebRX", &handler);
        core::modComManager.registerInterface("openwebrx_source", name, moduleInterfaceHandler, this);
    }

    ~OpenWebRXSourceModule() {
        stop(this);
        {
            std::lock_guard<std::mutex> lck(clientMtx);
            if (client) {
                client->close();
                client.reset();
            }
        }
        core::modComManager.unregisterInterface(name);
        sigpath::sourceManager.unregisterSource("OpenWebRX");
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { enabled = false; }
    bool isEnabled() { return enabled; }

private:
    static void menuSelected(void* ctx) {
        OpenWebRXSourceModule* _this = (OpenWebRXSourceModule*)ctx;
        core::setInputSampleRate(_this->sampleRate);
        gui::mainWindow.playButtonLocked = !(_this->client && _this->client->isOpen());
    }

    static void menuDeselected(void* ctx) {
        (void)ctx;
        gui::mainWindow.playButtonLocked = false;
    }

    static void start(void* ctx) {
        OpenWebRXSourceModule* _this = (OpenWebRXSourceModule*)ctx;
        if (_this->running) return;
        std::lock_guard<std::mutex> lck(_this->clientMtx);
        if (!_this->client || !_this->client->isOpen()) return;

        // OpenWebRX sends demodulated audio; ensure Radio stays in RAW passthrough
        if (core::modComManager.interfaceExists("Radio")) {
            int rawMode = RAD_MODE_RAW;
            core::modComManager.callInterface("Radio", RAD_CMD_SET_MODE, &rawMode, nullptr);
        }

        _this->client->setStreaming(true);
        _this->running = true;
    }

    static void stop(void* ctx) {
        OpenWebRXSourceModule* _this = (OpenWebRXSourceModule*)ctx;
        if (!_this->running) return;
        std::lock_guard<std::mutex> lck(_this->clientMtx);
        if (_this->client) {
            _this->client->setStreaming(false);
        }
        _this->running = false;
    }

    static void tune(double freq, void* ctx) {
        OpenWebRXSourceModule* _this = (OpenWebRXSourceModule*)ctx;
        _this->freq = freq;
        std::lock_guard<std::mutex> lck(_this->clientMtx);
        if (_this->client && _this->client->isOpen()) {
            _this->client->setFrequency(freq);
        }
    }

    void beginAsyncConnect(bool autoStartAfter) {
        uint64_t myEpoch = ++connectEpoch;
        if (running) stop(this);
        {
            std::lock_guard<std::mutex> lck(clientMtx);
            if (client) {
                client->close();
                client.reset();
            }
        }
        {
            std::lock_guard<std::mutex> lck(errMtx);
            lastError.clear();
        }

        std::string hostStr = hostname;
        int portVal = port;
        pendingAutoStart.store(autoStartAfter);
        pendingRateSync.store(false);
        pendingCenterFreqSync.store(false);
        connecting.store(true);

        std::thread([this, hostStr, portVal, myEpoch]() {
            auto newClient = std::make_shared<OpenWebRXClient>(hostStr, portVal, &stream);
            newClient->onAudioRateChanged = [this](double sr) {
                sampleRate = sr;
                pendingRateSync.store(true);
            };
            newClient->onCenterFreqChanged = [this](double cf) {
                pendingFreqVal.store(cf);
                pendingCenterFreqSync.store(true);
            };
            newClient->onError = [this](const std::string& err) {
                std::lock_guard<std::mutex> lck(errMtx);
                lastError = err;
            };

            std::string err;
            if (!newClient->connect(err)) {
                if (connectEpoch.load() == myEpoch) {
                    std::lock_guard<std::mutex> lck(errMtx);
                    lastError = err;
                    pendingAutoStart.store(false);
                    connecting.store(false);
                }
                return;
            }

            if (connectEpoch.load() != myEpoch) {
                newClient->close();
                return;
            }

            {
                std::lock_guard<std::mutex> lck(clientMtx);
                client = newClient;
            }
            sampleRate = newClient->getAudioRate();
            pendingRateSync.store(true);
            connecting.store(false);
        }).detach();
    }

    void processPendingMainThreadEvents() {
        std::shared_ptr<OpenWebRXClient> cli;
        {
            std::lock_guard<std::mutex> lck(clientMtx);
            cli = client;
        }
        bool connected = (cli && cli->isOpen());
        if (pendingCenterFreqSync.exchange(false) && connected) {
            double cf = pendingFreqVal.load();
            if (cf > 0.0) {
                freq = cf;
                gui::freqSelect.setFrequency(cf);
                gui::freqSelect.frequencyChanged = false;
                tuner::tune(tuner::TUNER_MODE_CENTER, gui::waterfall.selectedVFO, cf);
            }
        }
        if (pendingRateSync.exchange(false) && connected) {
            core::setInputSampleRate(sampleRate);
            gui::mainWindow.playButtonLocked = false;
            if (pendingAutoStart.exchange(false)) {
                gui::mainWindow.setPlayState(true);
            }
        }
    }

    static void menuHandler(void* ctx) {
        OpenWebRXSourceModule* _this = (OpenWebRXSourceModule*)ctx;
        _this->processPendingMainThreadEvents();

        bool isConnecting = _this->connecting.load();
        std::shared_ptr<OpenWebRXClient> cli;
        {
            std::lock_guard<std::mutex> lck(_this->clientMtx);
            cli = _this->client;
        }
        bool connected = (cli && cli->isOpen());
        gui::mainWindow.playButtonLocked = !connected;

        if (connected || isConnecting) SmGui::BeginDisabled();
        SmGui::LeftLabel("Host");
        SmGui::FillWidth();
        if (SmGui::InputText(CONCAT("##_owrx_host_", _this->name), _this->hostname, sizeof(_this->hostname) - 1)) {
            config.acquire();
            config.conf["hostname"] = std::string(_this->hostname);
            config.release(true);
        }

        SmGui::LeftLabel("Port");
        SmGui::FillWidth();
        if (SmGui::InputInt(CONCAT("##_owrx_port_", _this->name), &_this->port, 0, 0)) {
            config.acquire();
            config.conf["port"] = _this->port;
            config.release(true);
        }
        if (connected || isConnecting) SmGui::EndDisabled();

        if (_this->running || isConnecting) SmGui::BeginDisabled();
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (isConnecting) {
            SmGui::Button("Connecting...##owrx_source");
        }
        else if (!connected && SmGui::Button("Connect##owrx_source")) {
            _this->beginAsyncConnect(true);
        }
        else if (connected && SmGui::Button("Disconnect##owrx_source")) {
            cli->close();
        }
        if (_this->running || isConnecting) SmGui::EndDisabled();

        if (connected) {
            auto profs = cli->getProfiles();
            if (!profs.empty()) {
                if (_this->profileIdx >= (int)profs.size()) _this->profileIdx = 0;
                std::string profTxt;
                for (auto& p : profs) {
                    profTxt += p.name;
                    profTxt += '\0';
                }
                SmGui::LeftLabel("Band Profile");
                SmGui::FillWidth();
                if (SmGui::Combo("##_owrx_profile", &_this->profileIdx, profTxt.c_str())) {
                    cli->selectProfile(profs[_this->profileIdx].id);
                }
            }

            SmGui::LeftLabel("Remote Mode");
            SmGui::FillWidth();
            if (ImGui::Combo("##_owrx_mode", &_this->modeIdx, OWRX_MODE_LABELS, 6)) {
                cli->setMode(OWRX_MODES[_this->modeIdx], OWRX_LOW_CUTS[_this->modeIdx], OWRX_HIGH_CUTS[_this->modeIdx]);
            }

            std::string rName = cli->getReceiverName();
            if (!rName.empty()) {
                ImGui::TextWrapped("%s", rName.c_str());
            }
            ImGui::TextColored(ImVec4(0.20f, 0.85f, 0.55f, 1.0f),
                               "Connected (%.0f Hz audio stream)", _this->sampleRate);
        }
        else if (isConnecting) {
            ImGui::TextColored(ImVec4(0.22f, 0.74f, 0.97f, 1.0f), "Connecting...");
        }
        else {
            ImGui::TextDisabled("Not connected");
        }

        std::string errCopy;
        {
            std::lock_guard<std::mutex> lck(_this->errMtx);
            errCopy = _this->lastError;
        }
        if (!errCopy.empty()) {
            ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "%s", errCopy.c_str());
        }
    }

    static void moduleInterfaceHandler(int code, void* in, void* out, void* ctx) {
        OpenWebRXSourceModule* _this = (OpenWebRXSourceModule*)ctx;
        _this->processPendingMainThreadEvents();

        if (code == REMOTE_IFACE_CMD_CONNECT && in != nullptr) {
            RemoteConnectRequest* req = (RemoteConnectRequest*)in;
            snprintf(_this->hostname, sizeof(_this->hostname), "%s", req->host.c_str());
            _this->port = req->port > 0 ? req->port : 8073;
            if (req->initialFreq > 0.0) {
                _this->freq = req->initialFreq;
            }
            config.acquire();
            config.conf["hostname"] = std::string(_this->hostname);
            config.conf["port"] = _this->port;
            config.release(true);
            _this->beginAsyncConnect(req->autoStart);
        }
        else if (code == REMOTE_IFACE_CMD_GET_STATUS && out != nullptr) {
            RemoteStatusInfo* info = (RemoteStatusInfo*)out;
            std::shared_ptr<OpenWebRXClient> cli;
            {
                std::lock_guard<std::mutex> lck(_this->clientMtx);
                cli = _this->client;
            }
            bool conn = (cli && cli->isOpen());
            info->connected = conn;
            info->connecting = _this->connecting.load();
            info->label = conn ? (std::string("OpenWebRX · ") + _this->hostname) : "OpenWebRX";
            if (conn) {
                double cf = cli->getCenterFreq();
                double sr = cli->getSampleRate();
                info->minFreq = std::max(0.0, cf - sr * 0.5);
                info->maxFreq = cf + sr * 0.5;
            }
            std::lock_guard<std::mutex> lck(_this->errMtx);
            info->error = _this->lastError;
        }
    }

    std::string name;
    bool enabled = true;
    bool running = false;
    double sampleRate = 12000.0;
    double freq = 14200000.0;
    int profileIdx = 0;
    int modeIdx = 3; // USB

    char hostname[1024] = "thomas0177.ddns.net";
    int port = 8077;

    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler;

    std::shared_ptr<OpenWebRXClient> client;
    std::mutex clientMtx;
    std::mutex errMtx;
    std::string lastError;

    std::atomic<uint64_t> connectEpoch{0};
    std::atomic<bool> connecting{false};
    std::atomic<bool> pendingRateSync{false};
    std::atomic<bool> pendingCenterFreqSync{false};
    std::atomic<double> pendingFreqVal{0.0};
    std::atomic<bool> pendingAutoStart{false};
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["hostname"] = "thomas0177.ddns.net";
    def["port"] = 8077;
    config.setPath(core::args["root"].s() + "/openwebrx_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new OpenWebRXSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (OpenWebRXSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
