#pragma once
#include <string>

namespace remote_receivers {
    enum ReceiverType {
        RECEIVER_SPYSERVER,
        RECEIVER_KIWISDR,
        RECEIVER_OPENWEBRX,
        RECEIVER_SDRPP,
        RECEIVER_RTLTCP
    };

    void init();
    void shutdown();
    void update();
    void openModal();
    bool isModalOpen();
    void drawModal();
    void drawSidebar(void* ctx);

    void quickConnectBest(ReceiverType type);
    bool getActiveRemoteStatus(std::string& outLabel, bool& outConnected, bool& outConnecting, std::string& outError, double& outMinFreq, double& outMaxFreq);
}
