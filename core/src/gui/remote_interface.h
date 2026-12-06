#pragma once
#include <string>

enum {
    REMOTE_IFACE_CMD_CONNECT = 100,    // in: RemoteConnectRequest*
    REMOTE_IFACE_CMD_GET_STATUS = 101  // out: RemoteStatusInfo*
};

struct RemoteConnectRequest {
    std::string host;
    int port = 0;
    double initialFreq = 0.0;
    bool autoStart = true;
};

struct RemoteStatusInfo {
    bool connected = false;
    bool connecting = false;
    std::string label;
    std::string error;
    double minFreq = 0.0;
    double maxFreq = 0.0;
};
