#pragma once
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <dsp/stream.h>
#include <dsp/types.h>

class OpenWebRXClient {
public:
    struct Profile {
        std::string id;
        std::string name;
    };

    OpenWebRXClient(const std::string& host, int port, dsp::stream<dsp::complex_t>* stream);
    ~OpenWebRXClient();

    bool connect(std::string& errOut);
    void close();

    bool isOpen() const { return open.load(); }
    void setStreaming(bool enabled);
    void setFrequency(double freqHz);
    void setMode(const std::string& mod, int lowCut, int highCut);
    void selectProfile(const std::string& profileId);

    double getAudioRate() const { return audioRate.load(); }
    double getCenterFreq() const { return centerFreq.load(); }
    double getSampleRate() const { return sdrSampleRate.load(); }
    float getSmeter() const { return smeterVal.load(); }
    std::string getReceiverName() const;
    std::vector<Profile> getProfiles() const;

    std::function<void(double)> onAudioRateChanged;
    std::function<void(double)> onCenterFreqChanged;
    std::function<void(const std::string&)> onError;

private:
    struct ImaAdpcmState {
        int phase = 0;
        int synchronized = 0;
        int syncBufferIndex = 0;
        uint8_t syncBuffer[8] = {0};
        int syncCounter = 0;
        int16_t stepIndex = 0;
        int16_t predictor = 0;
        int16_t stepIndexR = 0;
        int16_t predictorR = 0;

        void reset();
        int16_t decodeNibble(uint8_t nibble, int16_t& idx, int16_t& pred);
        void decodeMonoWithSync(const uint8_t* data, size_t len, std::vector<int16_t>& out);
        void decodeStereoWithSync(const uint8_t* data, size_t len, std::vector<int16_t>& outL, std::vector<int16_t>& outR);
    };

    bool recvExact(uint8_t* buf, size_t len, int timeoutMs);
    bool sendAll(const uint8_t* buf, size_t len);
    bool sendWsFrame(uint8_t opcode, const uint8_t* data, size_t len);
    bool sendWsText(const std::string& text);
    bool readWsFrame(uint8_t& opcode, std::vector<uint8_t>& payload, int timeoutMs);
    void sendDspControl();
    void handleTextMessage(const std::string& msg);
    void handleBinaryMessage(const std::vector<uint8_t>& payload);
    void worker();

    std::string host;
    int port;
    dsp::stream<dsp::complex_t>* stream;

    int sock = -1;
    std::atomic<bool> open{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> streaming{false};

    std::atomic<double> targetFreqHz{14200000.0};
    std::atomic<double> centerFreq{14000000.0};
    std::atomic<double> sdrSampleRate{1000000.0};
    std::atomic<double> audioRate{12000.0};
    std::atomic<float> smeterVal{0.0f};
    std::atomic<bool> allowCenterFreqChanges{false};

    std::string currentMod = "usb";
    int currentLowCut = -4000;
    int currentHighCut = 4000;
    std::string audioCompression = "none";

    ImaAdpcmState adpcmMono;
    ImaAdpcmState adpcmHd;
    ImaAdpcmState adpcmHdStereo;

    mutable std::mutex metaMtx;
    std::string receiverName;
    std::vector<Profile> profiles;

    std::mutex sendMtx;
    std::thread workerThread;
};
