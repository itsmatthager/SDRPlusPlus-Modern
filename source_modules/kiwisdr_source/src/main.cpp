#include "kiwisdr_client.h"
#include <imgui.h>
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/smgui.h>
#include <gui/remote_interface.h>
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
    /* Name:            */ "kiwisdr_source",
    /* Description:     */ "KiwiSDR remote HF receiver source module for SDR++",
    /* Author:          */ "SDR++ Modern",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

ConfigManager config;

class KiwiSDRSourceModule : public ModuleManager::Instance {
public:
    KiwiSDRSourceModule(std::string name) {
        this->name = name;

        config.acquire();
        std::string host = config.conf.value("hostname", std::string("kiwisdr.example.com"));
        port = config.conf.value("port", 8073);
        std::string pwd = config.conf.value("password", std::string(""));
        config.release();

        snprintf(hostname, sizeof(hostname), "%s", host.c_str());
        snprintf(password, sizeof(password), "%s", pwd.c_str());

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;

        sigpath::sourceManager.registerSource("KiwiSDR", &handler);
        core::modComManager.registerInterface("kiwisdr_source", name, moduleInterfaceHandler, this);
    }

    ~KiwiSDRSourceModule() {
        stop(this);
        joinConnectThread();
        if (client) {
            client->close();
            client.reset();
        }
        core::modComManager.unregisterInterface(name);
        sigpath::sourceManager.unregisterSource("KiwiSDR");
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { enabled = false; }
    bool isEnabled() { return enabled; }

private:
    void joinConnectThread() {
        if (connectThread.joinable()) {
            connectThread.join();
        }
    }

    static void menuSelected(void* ctx) {
        KiwiSDRSourceModule* _this = (KiwiSDRSourceModule*)ctx;
        core::setInputSampleRate(_this->sampleRate);
        gui::mainWindow.playButtonLocked = !(_this->client && _this->client->isOpen());
    }

    static void menuDeselected(void* ctx) {
        KiwiSDRSourceModule* _this = (KiwiSDRSourceModule*)ctx;
        (void)_this;
        gui::mainWindow.playButtonLocked = false;
    }

    static void start(void* ctx) {
        KiwiSDRSourceModule* _this = (KiwiSDRSourceModule*)ctx;
        if (_this->running) { return; }
        if (!_this->client || !_this->client->isOpen()) {
            return;
        }
        _this->client->setFrequency(_this->freq);
        _this->client->setStreaming(true);
        _this->running = true;
    }

    static void stop(void* ctx) {
        KiwiSDRSourceModule* _this = (KiwiSDRSourceModule*)ctx;
        if (!_this->running) { return; }
        if (_this->client) {
            _this->client->setStreaming(false);
        }
        _this->running = false;
    }

    static void tune(double freq, void* ctx) {
        KiwiSDRSourceModule* _this = (KiwiSDRSourceModule*)ctx;
        _this->freq = std::clamp(freq, 0.0, 32000000.0);
        if (_this->client && _this->client->isOpen()) {
            _this->client->setFrequency(_this->freq);
        }
    }

    void beginAsyncConnect(bool autoStartAfter) {
        uint64_t myEpoch = ++connectEpoch;

        if (running) {
            stop(this);
        }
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
        std::string pwdStr = password;
        double targetFreq = freq;
        pendingAutoStart.store(autoStartAfter);
        pendingSampleRateSync.store(false);
        connecting.store(true);

        std::thread([this, hostStr, portVal, pwdStr, targetFreq, myEpoch]() {
            auto newClient = std::make_shared<KiwiSDRClient>(hostStr, portVal, pwdStr, &stream);
            newClient->setFrequency(targetFreq);
            newClient->onSampleRateChanged = [this](double sr) {
                sampleRate = sr;
                pendingSampleRateSync.store(true);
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
            sampleRate = newClient->getSampleRate();
            pendingSampleRateSync.store(true);
            connecting.store(false);
        }).detach();
    }

    void processPendingMainThreadEvents() {
        bool connected = (client && client->isOpen());
        if (pendingSampleRateSync.exchange(false) && connected) {
            core::setInputSampleRate(sampleRate);
            gui::mainWindow.playButtonLocked = false;
            if (pendingAutoStart.exchange(false)) {
                gui::mainWindow.setPlayState(true);
            }
        }
    }

    static void menuHandler(void* ctx) {
        KiwiSDRSourceModule* _this = (KiwiSDRSourceModule*)ctx;
        _this->processPendingMainThreadEvents();

        bool isConnecting = _this->connecting.load();
        bool connected = (_this->client && _this->client->isOpen());
        gui::mainWindow.playButtonLocked = !connected;

        if (connected || isConnecting) { SmGui::BeginDisabled(); }
        SmGui::LeftLabel("Host");
        SmGui::FillWidth();
        if (SmGui::InputText(CONCAT("##_kiwi_host_", _this->name), _this->hostname, sizeof(_this->hostname) - 1)) {
            config.acquire();
            config.conf["hostname"] = std::string(_this->hostname);
            config.release(true);
        }

        SmGui::LeftLabel("Port");
        SmGui::FillWidth();
        if (SmGui::InputInt(CONCAT("##_kiwi_port_", _this->name), &_this->port, 0, 0)) {
            config.acquire();
            config.conf["port"] = _this->port;
            config.release(true);
        }

        SmGui::LeftLabel("Password");
        SmGui::FillWidth();
        if (SmGui::InputText(CONCAT("##_kiwi_pwd_", _this->name), _this->password, sizeof(_this->password) - 1)) {
            config.acquire();
            config.conf["password"] = std::string(_this->password);
            config.release(true);
        }
        if (connected || isConnecting) { SmGui::EndDisabled(); }

        if (_this->running || isConnecting) { SmGui::BeginDisabled(); }
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (isConnecting) {
            SmGui::Button("Connecting...##kiwisdr_source");
        }
        else if (!connected && SmGui::Button("Connect##kiwisdr_source")) {
            _this->beginAsyncConnect(true);
        }
        else if (connected && SmGui::Button("Disconnect##kiwisdr_source")) {
            _this->client->close();
        }
        if (_this->running || isConnecting) { SmGui::EndDisabled(); }

        if (connected) {
            ImGui::TextUnformatted("Status:");
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.20f, 0.85f, 0.55f, 1.0f), "Connected (HF 0-30 MHz · %.0f Hz)", _this->sampleRate);
            ImGui::Text("S-Meter: %.1f dBm", _this->client->getSmeterDbm());
        }
        else if (isConnecting) {
            ImGui::TextUnformatted("Status:");
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.22f, 0.74f, 0.97f, 1.0f), "Connecting...");
        }
        else {
            ImGui::TextUnformatted("Status:");
            ImGui::SameLine();
            ImGui::TextUnformatted("Not connected");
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
        KiwiSDRSourceModule* _this = (KiwiSDRSourceModule*)ctx;
        _this->processPendingMainThreadEvents();

        if (code == REMOTE_IFACE_CMD_CONNECT && in != nullptr) {
            RemoteConnectRequest* req = (RemoteConnectRequest*)in;
            snprintf(_this->hostname, sizeof(_this->hostname), "%s", req->host.c_str());
            _this->port = req->port > 0 ? req->port : 8073;
            if (req->initialFreq > 0.0) {
                _this->freq = std::clamp(req->initialFreq, 0.0, 32000000.0);
            }
            config.acquire();
            config.conf["hostname"] = std::string(_this->hostname);
            config.conf["port"] = _this->port;
            config.release(true);
            _this->beginAsyncConnect(req->autoStart);
        }
        else if (code == REMOTE_IFACE_CMD_GET_STATUS && out != nullptr) {
            RemoteStatusInfo* info = (RemoteStatusInfo*)out;
            bool conn = (_this->client && _this->client->isOpen());
            info->connected = conn;
            info->connecting = _this->connecting.load();
            info->label = conn ? (std::string("KiwiSDR · ") + _this->hostname) : "KiwiSDR";
            info->minFreq = 0.0;
            info->maxFreq = 30000000.0;
            std::lock_guard<std::mutex> lck(_this->errMtx);
            info->error = _this->lastError;
        }
    }

    std::string name;
    bool enabled = true;
    bool running = false;
    double sampleRate = 12000.0;
    double freq = 7100000.0;

    char hostname[1024] = "kiwisdr.example.com";
    int port = 8073;
    char password[256] = "";

    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler;

    std::shared_ptr<KiwiSDRClient> client;
    std::mutex clientMtx;
    std::mutex errMtx;
    std::string lastError;

    std::thread connectThread;
    std::atomic<uint64_t> connectEpoch{0};
    std::atomic<bool> connecting{false};
    std::atomic<bool> pendingSampleRateSync{false};
    std::atomic<bool> pendingAutoStart{false};
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["hostname"] = "kiwisdr.example.com";
    def["port"] = 8073;
    def["password"] = "";
    config.setPath(core::args["root"].s() + "/kiwisdr_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new KiwiSDRSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (KiwiSDRSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
