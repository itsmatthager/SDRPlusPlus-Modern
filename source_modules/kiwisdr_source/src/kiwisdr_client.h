#pragma once
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <dsp/stream.h>
#include <dsp/types.h>

class KiwiSDRClient {
public:
    KiwiSDRClient(const std::string& host, int port, const std::string& password, dsp::stream<dsp::complex_t>* stream);
    ~KiwiSDRClient();

    bool connect(std::string& errOut);
    void close();

    bool isOpen() const { return open.load(); }
    void setStreaming(bool enabled) { streaming.store(enabled); }
    void setFrequency(double freqHz);
    double getSampleRate() const { return sampleRate.load(); }
    float getSmeterDbm() const { return smeterDbm.load(); }
    std::string getServerStatus() const;

    std::function<void(double)> onSampleRateChanged;
    std::function<void(const std::string&)> onError;

private:
    bool recvExact(uint8_t* buf, size_t len, int timeoutMs);
    bool sendAll(const uint8_t* buf, size_t len);
    bool sendWsFrame(uint8_t opcode, const uint8_t* data, size_t len);
    bool sendWsText(const std::string& text);
    bool readWsFrame(uint8_t& opcode, std::vector<uint8_t>& payload, int timeoutMs);
    void worker();

    std::string host;
    int port;
    std::string password;
    dsp::stream<dsp::complex_t>* stream;

    int sock = -1;
    std::atomic<bool> open{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> streaming{false};
    std::atomic<double> freqHz{7100000.0};
    std::atomic<double> sampleRate{12000.0};
    std::atomic<float> smeterDbm{-127.0f};

    std::mutex sendMtx;
    mutable std::mutex statusMtx;
    std::string serverStatus;
    std::thread workerThread;
};
