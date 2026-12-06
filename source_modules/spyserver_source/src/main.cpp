#include <spyserver_client.h>
#include <imgui.h>
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/style.h>
#include <config.h>
#include <gui/widgets/stepped_slider.h>
#include <gui/smgui.h>
#include <gui/remote_interface.h>
#include <atomic>
#include <mutex>
#include <thread>


#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "spyserver_source",
    /* Description:     */ "SpyServer source module for SDR++",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

const char* deviceTypesStr[] = {
    "Unknown",
    "Airspy One",
    "Airspy HF+",
    "RTL-SDR"
};

const char* streamFormatStr = "UInt8\0"
                              "Int16\0"
                              "Float32\0";

const SpyServerStreamFormat streamFormats[] = {
    SPYSERVER_STREAM_FORMAT_UINT8,
    SPYSERVER_STREAM_FORMAT_INT16,
    SPYSERVER_STREAM_FORMAT_FLOAT
};

const int streamFormatsBitCount[] = {
    8,
    16,
    32
};

ConfigManager config;

class SpyServerSourceModule : public ModuleManager::Instance {
public:
    SpyServerSourceModule(std::string name) {
        this->name = name;

        config.acquire();
        std::string host = config.conf["hostname"];
        port = config.conf["port"];
        config.release();

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;

        strcpy(hostname, host.c_str());

        sigpath::sourceManager.registerSource("SpyServer", &handler);
        core::modComManager.registerInterface("spyserver_source", name, moduleInterfaceHandler, this);
    }

    ~SpyServerSourceModule() {
        stop(this);
        joinConnectThread();
        core::modComManager.unregisterInterface(name);
        sigpath::sourceManager.unregisterSource("SpyServer");
    }

    void postInit() {}

    void enable() {
        enabled = true;
    }

    void disable() {
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    std::string getBandwdithScaled(double bw) {
        char buf[1024];
        if (bw >= 1000000.0) {
            sprintf(buf, "%.1lfMHz", bw / 1000000.0);
        }
        else if (bw >= 1000.0) {
            sprintf(buf, "%.1lfKHz", bw / 1000.0);
        }
        else {
            sprintf(buf, "%.1lfHz", bw);
        }
        return std::string(buf);
    }

    static void menuSelected(void* ctx) {
        SpyServerSourceModule* _this = (SpyServerSourceModule*)ctx;
        core::setInputSampleRate(_this->sampleRate);
        gui::mainWindow.playButtonLocked = !(_this->client && _this->client->isOpen());
        flog::info("SpyServerSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        SpyServerSourceModule* _this = (SpyServerSourceModule*)ctx;
        gui::mainWindow.playButtonLocked = false;
        flog::info("SpyServerSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        SpyServerSourceModule* _this = (SpyServerSourceModule*)ctx;
        if (_this->running) { return; }
        
        // Try to connect if not already connected
        if (!_this->client || !_this->client->isOpen()) {
            _this->tryConnect();
            if (!_this->client || !_this->client->isOpen()) { return; }
        }
        if (_this->sampleRates.empty()) { return; }

        int srvBits = streamFormatsBitCount[_this->iqType];
        _this->client->setSetting(SPYSERVER_SETTING_IQ_FORMAT, streamFormats[_this->iqType]);
        _this->client->setSetting(SPYSERVER_SETTING_IQ_DECIMATION, _this->srId + _this->client->devInfo.MinimumIQDecimation);
        _this->client->setSetting(SPYSERVER_SETTING_IQ_FREQUENCY, _this->freq);
        _this->client->setSetting(SPYSERVER_SETTING_STREAMING_MODE, SPYSERVER_STREAM_MODE_IQ_ONLY);
        _this->client->setSetting(SPYSERVER_SETTING_GAIN, _this->gain);
        _this->client->setSetting(SPYSERVER_SETTING_IQ_DIGITAL_GAIN, _this->client->computeDigitalGain(srvBits, _this->gain, _this->srId + _this->client->devInfo.MinimumIQDecimation));
        _this->client->startStream();

        _this->running = true;
        flog::info("SpyServerSourceModule '{0}': Start!", _this->name);
    }

    static void stop(void* ctx) {
        SpyServerSourceModule* _this = (SpyServerSourceModule*)ctx;
        if (!_this->running) { return; }

        _this->client->stopStream();

        _this->running = false;
        flog::info("SpyServerSourceModule '{0}': Stop!", _this->name);
    }

    static void tune(double freq, void* ctx) {
        SpyServerSourceModule* _this = (SpyServerSourceModule*)ctx;
        if (_this->running) {
            _this->client->setSetting(SPYSERVER_SETTING_IQ_FREQUENCY, freq);
        }
        _this->freq = freq;
        flog::info("SpyServerSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    static void menuHandler(void* ctx) {
        SpyServerSourceModule* _this = (SpyServerSourceModule*)ctx;
        _this->processPendingMainThreadEvents();

        bool isConnecting = _this->connecting.load();
        bool connected = (_this->client && _this->client->isOpen() && !_this->sampleRates.empty());
        gui::mainWindow.playButtonLocked = !connected;

        if (connected || isConnecting) { SmGui::BeginDisabled(); }
        if (SmGui::InputText(CONCAT("##_spyserver_srv_host_", _this->name), _this->hostname, 1023)) {
            config.acquire();
            config.conf["hostname"] = _this->hostname;
            config.release(true);
        }
        SmGui::SameLine();
        SmGui::FillWidth();
        if (SmGui::InputInt(CONCAT("##_spyserver_srv_port_", _this->name), &_this->port, 0, 0)) {
            config.acquire();
            config.conf["port"] = _this->port;
            config.release(true);
        }
        if (connected || isConnecting) { SmGui::EndDisabled(); }

        if (_this->running || isConnecting) { SmGui::BeginDisabled(); }
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (isConnecting) {
            SmGui::Button("Connecting...##spyserver_source");
        }
        else if (!connected && SmGui::Button("Connect##spyserver_source")) {
            _this->beginAsyncConnect(true);
        }
        else if (connected && SmGui::Button("Disconnect##spyserver_source")) {
            _this->client->close();
        }
        if (_this->running || isConnecting) { SmGui::EndDisabled(); }


        if (connected) {
            if (_this->running) { style::beginDisabled(); }
            SmGui::LeftLabel("Samplerate");
            SmGui::FillWidth();
            if (SmGui::Combo("##spyserver_source_sr", &_this->srId, _this->sampleRatesTxt.c_str())) {
                _this->sampleRate = _this->sampleRates[_this->srId];
                core::setInputSampleRate(_this->sampleRate);
                config.acquire();
                config.conf["devices"][_this->devRef]["sampleRateId"] = _this->srId;
                config.release(true);
            }
            if (_this->running) { style::endDisabled(); }

            SmGui::LeftLabel("Sample bit depth");
            SmGui::FillWidth();
            if (SmGui::Combo("##spyserver_source_type", &_this->iqType, streamFormatStr)) {
                int srvBits = streamFormatsBitCount[_this->iqType];
                _this->client->setSetting(SPYSERVER_SETTING_IQ_FORMAT, streamFormats[_this->iqType]);
                _this->client->setSetting(SPYSERVER_SETTING_IQ_DIGITAL_GAIN, _this->client->computeDigitalGain(srvBits, _this->gain, _this->srId + _this->client->devInfo.MinimumIQDecimation));

                config.acquire();
                config.conf["devices"][_this->devRef]["sampleBitDepthId"] = _this->iqType;
                config.release(true);
            }

            if (_this->client->devInfo.MaximumGainIndex) {
                SmGui::FillWidth();
                if (SmGui::SliderInt("##spyserver_source_gain", (int*)&_this->gain, 0, _this->client->devInfo.MaximumGainIndex)) {
                    int srvBits = streamFormatsBitCount[_this->iqType];
                    _this->client->setSetting(SPYSERVER_SETTING_GAIN, _this->gain);
                    _this->client->setSetting(SPYSERVER_SETTING_IQ_DIGITAL_GAIN, _this->client->computeDigitalGain(srvBits, _this->gain, _this->srId + _this->client->devInfo.MinimumIQDecimation));
                    config.acquire();
                    config.conf["devices"][_this->devRef]["gainId"] = _this->gain;
                    config.release(true);
                }
            }

            SmGui::Text("Status:");
            SmGui::SameLine();
            ImGui::TextColored(ImVec4(0.20f, 0.85f, 0.55f, 1.0f), "Connected (%s)", deviceTypesStr[_this->client->devInfo.DeviceType]);
        }
        else if (isConnecting) {
            SmGui::Text("Status:");
            SmGui::SameLine();
            ImGui::TextColored(ImVec4(0.22f, 0.74f, 0.97f, 1.0f), "Connecting...");
        }
        else {
            SmGui::Text("Status:");
            SmGui::SameLine();
            SmGui::Text("Not connected");
            std::string errCopy;
            {
                std::lock_guard<std::mutex> lck(_this->errMtx);
                errCopy = _this->lastError;
            }
            if (!errCopy.empty()) {
                ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "%s", errCopy.c_str());
            }
        }
    }

    void joinConnectThread() {
        if (connectThread.joinable()) {
            connectThread.join();
        }
    }

    void beginAsyncConnect(bool autoStartAfter) {
        uint64_t myEpoch = ++connectEpoch;

        if (running) { stop(this); }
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

        pendingAutoStart.store(autoStartAfter);
        pendingSampleRateSync.store(false);
        connecting.store(true);

        std::string hostStr = hostname;
        int portVal = port;
        std::thread([this, hostStr, portVal, myEpoch]() {
            bool ok = tryConnectInternal(hostStr, portVal, false, myEpoch);
            if (connectEpoch.load() != myEpoch) { return; }
            if (ok) {
                pendingSampleRateSync.store(true);
            }
            else {
                pendingAutoStart.store(false);
            }
            connecting.store(false);
        }).detach();
    }

    void processPendingMainThreadEvents() {
        std::lock_guard<std::mutex> lck(clientMtx);
        bool connected = (client && client->isOpen() && !sampleRates.empty());
        if (pendingSampleRateSync.exchange(false) && connected) {
            core::setInputSampleRate(sampleRate);
            gui::mainWindow.playButtonLocked = false;
            if (pendingAutoStart.exchange(false)) {
                gui::mainWindow.setPlayState(true);
            }
        }
    }

    static void moduleInterfaceHandler(int code, void* in, void* out, void* ctx) {
        SpyServerSourceModule* _this = (SpyServerSourceModule*)ctx;
        _this->processPendingMainThreadEvents();

        if (code == REMOTE_IFACE_CMD_CONNECT && in != nullptr) {
            RemoteConnectRequest* req = (RemoteConnectRequest*)in;
            snprintf(_this->hostname, sizeof(_this->hostname), "%s", req->host.c_str());
            _this->port = req->port > 0 ? req->port : 5555;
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
            bool conn = (_this->client && _this->client->isOpen() && !_this->sampleRates.empty());
            info->connected = conn;
            info->connecting = _this->connecting.load();
            info->label = conn ? (std::string("SpyServer · ") + deviceTypesStr[_this->client->devInfo.DeviceType] + " (" + _this->hostname + ")") : "SpyServer";
            if (conn) {
                info->minFreq = (double)_this->client->devInfo.MinimumFrequency;
                info->maxFreq = (double)_this->client->devInfo.MaximumFrequency;
            }
            std::lock_guard<std::mutex> lck(_this->errMtx);
            info->error = _this->lastError;
        }
    }

    void tryConnect() {
        tryConnectInternal(hostname, port, true, connectEpoch.load());
    }

    bool tryConnectInternal(const std::string& hostStr, int portVal, bool updateUiSampleRate, uint64_t myEpoch) {
        try {
            auto newClient = spyserver::connect(hostStr, portVal, &stream);
            if (!newClient) {
                if (connectEpoch.load() == myEpoch) {
                    std::lock_guard<std::mutex> lck(errMtx);
                    lastError = "Could not connect to " + hostStr;
                }
                return false;
            }

            if (!newClient->waitForDevInfo(3500)) {
                flog::error("SpyServer didn't respond with device information");
                newClient->close();
                if (connectEpoch.load() == myEpoch) {
                    std::lock_guard<std::mutex> lck(errMtx);
                    lastError = "Server did not respond (busy or offline)";
                }
                return false;
            }

            if (connectEpoch.load() != myEpoch) {
                newClient->close();
                return false;
            }

            std::lock_guard<std::mutex> lck(clientMtx);
            if (client) {
                client->close();
                client.reset();
            }
            client = std::move(newClient);

            uint32_t devTypeIdx = (client->devInfo.DeviceType <= 3) ? client->devInfo.DeviceType : 0;
            char buf[1024];
            snprintf(buf, sizeof(buf), "%s [%08X]", deviceTypesStr[devTypeIdx], client->devInfo.DeviceSerial);
            devRef = std::string(buf);

            config.acquire();
            if (!config.conf["devices"].contains(devRef)) {
                config.conf["devices"][devRef]["sampleRateId"] = 0;
                config.conf["devices"][devRef]["sampleBitDepthId"] = 1;
                config.conf["devices"][devRef]["gainId"] = 0;
            }
            srId = config.conf["devices"][devRef]["sampleRateId"];
            iqType = config.conf["devices"][devRef]["sampleBitDepthId"];
            gain = config.conf["devices"][devRef]["gainId"];
            config.release(true);

            gain = std::clamp<int>(gain, 0, client->devInfo.MaximumGainIndex);

            // Refresh sample rates
            sampleRates.clear();
            sampleRatesTxt.clear();
            int minDecim = (int)client->devInfo.MinimumIQDecimation;
            int maxDecim = (int)client->devInfo.DecimationStageCount;
            if (maxDecim >= minDecim && maxDecim - minDecim < 32 && client->devInfo.MaximumSampleRate > 0) {
                for (int i = minDecim; i <= maxDecim; i++) {
                    double sr = (double)client->devInfo.MaximumSampleRate / ((double)(1 << i));
                    sampleRates.push_back(sr);
                    sampleRatesTxt += getBandwdithScaled(sr);
                    sampleRatesTxt += '\0';
                }
            }

            if (sampleRates.empty()) {
                double fallbackSr = (client->devInfo.MaximumSampleRate > 0) ? (double)client->devInfo.MaximumSampleRate : 1000000.0;
                sampleRates.push_back(fallbackSr);
                sampleRatesTxt += getBandwdithScaled(fallbackSr);
                sampleRatesTxt += '\0';
            }

            srId = std::clamp<int>(srId, 0, (int)sampleRates.size() - 1);

            sampleRate = sampleRates[srId];
            if (updateUiSampleRate) {
                core::setInputSampleRate(sampleRate);
            }
            flog::info("Connected to server");
            return true;
        }
        catch (const std::exception& e) {
            flog::error("Could not connect to spyserver {}", e.what());
            if (connectEpoch.load() == myEpoch) {
                std::lock_guard<std::mutex> lck(errMtx);
                lastError = std::string("Connection failed: ") + e.what();
            }
            return false;
        }
    }

    std::string name;
    bool enabled = true;
    bool running = false;
    double sampleRate = 1000000;
    double freq;

    char hostname[1024];
    int port = 5555;
    int iqType = 0;

    int srId = 0;
    std::vector<double> sampleRates;
    std::string sampleRatesTxt;

    uint32_t gain = 0;

    std::string devRef = "";

    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler;

    spyserver::SpyServerClient client;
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
    def["hostname"] = "localhost";
    def["port"] = 5555;
    def["devices"] = json::object();
    config.setPath(core::args["root"].s() + "/spyserver_config.json");
    config.load(def);
    config.enableAutoSave();

    // Check config in case a user has a very old version
    config.acquire();
    bool corrected = false;
    if (!config.conf.contains("hostname") || !config.conf.contains("port") || !config.conf.contains("devices")) {
        config.conf = def;
        corrected = true;
    }
    config.release(corrected);
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new SpyServerSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (SpyServerSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}