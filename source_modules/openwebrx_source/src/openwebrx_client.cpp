#include "openwebrx_client.h"
#include <json.hpp>
#include <utils/flog.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <random>

#ifdef _WIN32
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <errno.h>
#endif

namespace {
    const int IMA_INDEX_TABLE[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
    const int IMA_STEP_TABLE[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
        19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
        50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
        130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
        337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
        876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
        2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
        5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
    };

    std::string base64Encode(const uint8_t* data, size_t len) {
        static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve(((len + 2) / 3) * 4);
        for (size_t i = 0; i < len; i += 3) {
            uint32_t v = ((uint32_t)data[i]) << 16;
            if (i + 1 < len) v |= ((uint32_t)data[i + 1]) << 8;
            if (i + 2 < len) v |= (uint32_t)data[i + 2];
            out.push_back(tbl[(v >> 18) & 0x3F]);
            out.push_back(tbl[(v >> 12) & 0x3F]);
            out.push_back((i + 1 < len) ? tbl[(v >> 6) & 0x3F] : '=');
            out.push_back((i + 2 < len) ? tbl[v & 0x3F] : '=');
        }
        return out;
    }

    void closeNativeSock(int s) {
        if (s < 0) return;
#ifdef _WIN32
        shutdown(s, SD_BOTH);
        closesocket(s);
#else
        shutdown(s, SHUT_RDWR);
        ::close(s);
#endif
    }
}

void OpenWebRXClient::ImaAdpcmState::reset() {
    phase = 0;
    synchronized = 0;
    syncBufferIndex = 0;
    syncCounter = 0;
    stepIndex = 0;
    predictor = 0;
    stepIndexR = 0;
    predictorR = 0;
}

int16_t OpenWebRXClient::ImaAdpcmState::decodeNibble(uint8_t nibble, int16_t& idx, int16_t& pred) {
    int step = IMA_STEP_TABLE[std::clamp<int>(idx, 0, 88)];
    int diff = step >> 3;
    if (nibble & 1) diff += step >> 2;
    if (nibble & 2) diff += step >> 1;
    if (nibble & 4) diff += step;
    if (nibble & 8) diff = -diff;

    int p = (int)pred + diff;
    p = std::clamp(p, -32768, 32767);
    pred = (int16_t)p;

    int ni = (int)idx + IMA_INDEX_TABLE[nibble & 0x0F];
    idx = (int16_t)std::clamp(ni, 0, 88);
    return pred;
}

void OpenWebRXClient::ImaAdpcmState::decodeMonoWithSync(const uint8_t* data, size_t len, std::vector<int16_t>& out) {
    out.clear();
    out.reserve(len * 2);
    static const char syncWord[4] = { 'S', 'Y', 'N', 'C' };

    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        switch (phase) {
        case 0:
            if (b != (uint8_t)syncWord[synchronized++]) {
                synchronized = (b == (uint8_t)syncWord[0]) ? 1 : 0;
            }
            if (synchronized == 4) {
                syncBufferIndex = 0;
                phase = 1;
            }
            break;
        case 1:
            syncBuffer[syncBufferIndex++] = b;
            if (syncBufferIndex == 4) {
                stepIndex = (int16_t)((uint16_t)syncBuffer[0] | ((uint16_t)syncBuffer[1] << 8));
                predictor = (int16_t)((uint16_t)syncBuffer[2] | ((uint16_t)syncBuffer[3] << 8));
                stepIndex = (int16_t)std::clamp<int>(stepIndex, 0, 88);
                syncCounter = 1000;
                phase = 2;
            }
            break;
        case 2:
            out.push_back(decodeNibble(b & 0x0F, stepIndex, predictor));
            out.push_back(decodeNibble((b >> 4) & 0x0F, stepIndex, predictor));
            if (syncCounter-- == 0) {
                synchronized = 0;
                phase = 0;
            }
            break;
        }
    }
}

void OpenWebRXClient::ImaAdpcmState::decodeStereoWithSync(const uint8_t* data, size_t len, std::vector<int16_t>& outL, std::vector<int16_t>& outR) {
    outL.clear();
    outR.clear();
    outL.reserve(len);
    outR.reserve(len);
    static const char syncWord[4] = { 'S', 'Y', 'N', 'C' };

    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        switch (phase) {
        case 0:
            if (b != (uint8_t)syncWord[synchronized++]) {
                synchronized = (b == (uint8_t)syncWord[0]) ? 1 : 0;
            }
            if (synchronized == 4) {
                syncBufferIndex = 0;
                phase = 1;
            }
            break;
        case 1:
            syncBuffer[syncBufferIndex++] = b;
            if (syncBufferIndex == 8) {
                stepIndex = (int16_t)((uint16_t)syncBuffer[0] | ((uint16_t)syncBuffer[1] << 8));
                predictor = (int16_t)((uint16_t)syncBuffer[2] | ((uint16_t)syncBuffer[3] << 8));
                stepIndexR = (int16_t)((uint16_t)syncBuffer[4] | ((uint16_t)syncBuffer[5] << 8));
                predictorR = (int16_t)((uint16_t)syncBuffer[6] | ((uint16_t)syncBuffer[7] << 8));
                stepIndex = (int16_t)std::clamp<int>(stepIndex, 0, 88);
                stepIndexR = (int16_t)std::clamp<int>(stepIndexR, 0, 88);
                syncCounter = 1000;
                phase = 2;
            }
            break;
        case 2:
            outL.push_back(decodeNibble(b & 0x0F, stepIndex, predictor));
            outR.push_back(decodeNibble((b >> 4) & 0x0F, stepIndexR, predictorR));
            if (syncCounter-- == 0) {
                synchronized = 0;
                phase = 0;
            }
            break;
        }
    }
}

OpenWebRXClient::OpenWebRXClient(const std::string& host, int port, dsp::stream<dsp::complex_t>* stream)
    : host(host), port(port), stream(stream) {}

OpenWebRXClient::~OpenWebRXClient() {
    close();
}

std::string OpenWebRXClient::getReceiverName() const {
    std::lock_guard<std::mutex> lck(metaMtx);
    return receiverName;
}

std::vector<OpenWebRXClient::Profile> OpenWebRXClient::getProfiles() const {
    std::lock_guard<std::mutex> lck(metaMtx);
    return profiles;
}

bool OpenWebRXClient::connect(std::string& errOut) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
        errOut = "Could not resolve host: " + host;
        return false;
    }

    int s = -1;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (s < 0) continue;

        int flags = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, flags | O_NONBLOCK);

        int rc = ::connect(s, rp->ai_addr, rp->ai_addrlen);
        if (rc < 0 && errno != EINPROGRESS) {
            closeNativeSock(s);
            s = -1;
            continue;
        }
        if (rc != 0) {
            struct pollfd pfd{};
            pfd.fd = s;
            pfd.events = POLLOUT;
            int pr = poll(&pfd, 1, 4500);
            int soErr = 0;
            socklen_t len = sizeof(soErr);
            if (pr <= 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
                closeNativeSock(s);
                s = -1;
                continue;
            }
        }
        fcntl(s, F_SETFL, flags);
        break;
    }
    freeaddrinfo(res);

    if (s < 0) {
        errOut = "Connection timed out or refused (" + host + ":" + portStr + ")";
        return false;
    }

    sock = s;

    uint8_t nonce[16];
    std::random_device rd;
    for (int i = 0; i < 16; i++) nonce[i] = (uint8_t)(rd() & 0xFF);
    std::string wsKey = base64Encode(nonce, 16);

    std::string req =
        "GET /ws/ HTTP/1.1\r\n"
        "Host: " + host + ":" + portStr + "\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: " + wsKey + "\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";

    if (!sendAll((const uint8_t*)req.data(), req.size())) {
        errOut = "Failed sending WebSocket handshake";
        closeNativeSock(sock);
        sock = -1;
        return false;
    }

    std::string hdr;
    char ch = 0;
    auto startTime = std::chrono::steady_clock::now();
    while (hdr.find("\r\n\r\n") == std::string::npos) {
        if (std::chrono::steady_clock::now() - startTime > std::chrono::seconds(5)) {
            errOut = "Handshake timeout from OpenWebRX";
            closeNativeSock(sock);
            sock = -1;
            return false;
        }
        if (!recvExact((uint8_t*)&ch, 1, 2000)) {
            errOut = "Connection closed during handshake";
            closeNativeSock(sock);
            sock = -1;
            return false;
        }
        hdr.push_back(ch);
        if (hdr.size() > 8192) {
            errOut = "Invalid HTTP response from OpenWebRX";
            closeNativeSock(sock);
            sock = -1;
            return false;
        }
    }

    if (hdr.find("101") == std::string::npos) {
        errOut = "Server rejected OpenWebRX WebSocket (/ws/)";
        closeNativeSock(sock);
        sock = -1;
        return false;
    }

    open.store(true);
    stopRequested.store(false);
    adpcmMono.reset();
    adpcmHd.reset();
    adpcmHdStereo.reset();
    stream->clearWriteStop();

    sendWsText("SERVER DE CLIENT client=sdrpp_modern type=receiver");
    sendWsText("{\"type\":\"connectionproperties\",\"params\":{\"output_rate\":12000,\"hd_output_rate\":48000}}");

    workerThread = std::thread(&OpenWebRXClient::worker, this);
    return true;
}

void OpenWebRXClient::close() {
    stopRequested.store(true);
    open.store(false);
    if (stream) stream->stopWriter();
    if (sock >= 0) {
        closeNativeSock(sock);
        sock = -1;
    }
    if (workerThread.joinable()) {
        workerThread.join();
    }
    if (stream) stream->clearWriteStop();
}

void OpenWebRXClient::setStreaming(bool enabled) {
    streaming.store(enabled);
    if (open.load()) {
        if (enabled) {
            sendDspControl();
            sendWsText("{\"type\":\"dspcontrol\",\"action\":\"start\"}");
        }
        else {
            sendWsText("{\"type\":\"dspcontrol\",\"action\":\"stop\"}");
        }
    }
}

void OpenWebRXClient::setFrequency(double freqHz) {
    targetFreqHz.store(freqHz);
    if (open.load()) {
        sendDspControl();
    }
}

void OpenWebRXClient::setMode(const std::string& mod, int lowCut, int highCut) {
    {
        std::lock_guard<std::mutex> lck(metaMtx);
        currentMod = mod;
        currentLowCut = lowCut;
        currentHighCut = highCut;
    }
    double newRate = (mod == "wfm") ? 48000.0 : 12000.0;
    if (newRate != audioRate.load()) {
        audioRate.store(newRate);
        if (onAudioRateChanged) onAudioRateChanged(newRate);
    }
    if (open.load()) {
        sendDspControl();
    }
}

void OpenWebRXClient::selectProfile(const std::string& profileId) {
    if (!open.load() || profileId.empty()) return;
    nlohmann::json msg;
    msg["type"] = "selectprofile";
    msg["params"]["profile"] = profileId;
    sendWsText(msg.dump());
}

void OpenWebRXClient::sendDspControl() {
    double cFreq = centerFreq.load();
    double sr = sdrSampleRate.load();
    double tFreq = targetFreqHz.load();
    double offset = tFreq - cFreq;

    if (fabs(offset) > sr * 0.48) {
        offset = std::clamp(offset, -sr * 0.45, sr * 0.45);
    }

    std::string modCopy;
    int lc, hc;
    {
        std::lock_guard<std::mutex> lck(metaMtx);
        modCopy = currentMod;
        lc = currentLowCut;
        hc = currentHighCut;
    }

    nlohmann::json msg;
    msg["type"] = "dspcontrol";
    msg["params"]["low_cut"] = lc;
    msg["params"]["high_cut"] = hc;
    msg["params"]["offset_freq"] = (int64_t)std::llround(offset);
    msg["params"]["mod"] = modCopy;
    msg["params"]["dmr_filter"] = 3;
    msg["params"]["audio_service_id"] = 0;
    msg["params"]["squelch_level"] = -150;
    sendWsText(msg.dump());
}

bool OpenWebRXClient::recvExact(uint8_t* buf, size_t len, int timeoutMs) {
    size_t got = 0;
    while (got < len) {
        if (stopRequested.load() || sock < 0) return false;
        struct pollfd pfd{};
        pfd.fd = sock;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, timeoutMs);
        if (pr <= 0) return false;
        ssize_t r = ::recv(sock, (char*)(buf + got), len - got, 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

bool OpenWebRXClient::sendAll(const uint8_t* buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        if (sock < 0) return false;
        ssize_t s = ::send(sock, (const char*)(buf + sent), len - sent, 0);
        if (s <= 0) return false;
        sent += (size_t)s;
    }
    return true;
}

bool OpenWebRXClient::sendWsFrame(uint8_t opcode, const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lck(sendMtx);
    if (!open.load() || sock < 0) return false;

    uint8_t mask[4] = { 0x42, 0x19, 0xA3, 0x7E };
    std::vector<uint8_t> frame;
    frame.reserve(len + 14);
    frame.push_back(0x80 | (opcode & 0x0F));

    if (len < 126) {
        frame.push_back((uint8_t)(0x80 | len));
    }
    else if (len <= 0xFFFF) {
        frame.push_back(0x80 | 126);
        frame.push_back((uint8_t)((len >> 8) & 0xFF));
        frame.push_back((uint8_t)(len & 0xFF));
    }
    else {
        frame.push_back(0x80 | 127);
        for (int i = 7; i >= 0; i--) {
            frame.push_back((uint8_t)((len >> (i * 8)) & 0xFF));
        }
    }

    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < len; i++) {
        frame.push_back(data[i] ^ mask[i & 3]);
    }
    return sendAll(frame.data(), frame.size());
}

bool OpenWebRXClient::sendWsText(const std::string& text) {
    return sendWsFrame(0x01, (const uint8_t*)text.data(), text.size());
}

bool OpenWebRXClient::readWsFrame(uint8_t& opcode, std::vector<uint8_t>& payload, int timeoutMs) {
    uint8_t hdr[2];
    if (!recvExact(hdr, 2, timeoutMs)) return false;

    opcode = hdr[0] & 0x0F;
    bool masked = (hdr[1] & 0x80) != 0;
    uint64_t len = hdr[1] & 0x7F;

    if (len == 126) {
        uint8_t ext[2];
        if (!recvExact(ext, 2, timeoutMs)) return false;
        len = ((uint64_t)ext[0] << 8) | ext[1];
    }
    else if (len == 127) {
        uint8_t ext[8];
        if (!recvExact(ext, 8, timeoutMs)) return false;
        len = 0;
        for (int i = 0; i < 8; i++) len = (len << 8) | ext[i];
    }

    if (len > 2 * 1024 * 1024) return false;

    uint8_t maskKey[4] = {0};
    if (masked && !recvExact(maskKey, 4, timeoutMs)) return false;

    payload.resize((size_t)len);
    if (len > 0 && !recvExact(payload.data(), (size_t)len, timeoutMs)) return false;

    if (masked) {
        for (size_t i = 0; i < payload.size(); i++) {
            payload[i] ^= maskKey[i & 3];
        }
    }
    return true;
}

void OpenWebRXClient::handleTextMessage(const std::string& msg) {
    if (msg.empty() || msg[0] != '{') return;
    try {
        auto j = nlohmann::json::parse(msg);
        std::string type = j.value("type", "");
        if (type == "receiver_details" && j.contains("value")) {
            std::lock_guard<std::mutex> lck(metaMtx);
            receiverName = j["value"].value("receiver_name", host);
        }
        else if (type == "config" && j.contains("value")) {
            auto& v = j["value"];
            if (v.contains("audio_compression") && v["audio_compression"].is_string()) {
                std::lock_guard<std::mutex> lck(metaMtx);
                audioCompression = v["audio_compression"].get<std::string>();
            }
            if (v.contains("allow_center_freq_changes")) {
                allowCenterFreqChanges.store(v.value("allow_center_freq_changes", false));
            }
            if (v.contains("samp_rate")) {
                sdrSampleRate.store(v.value("samp_rate", 1000000.0));
            }
            if (v.contains("center_freq")) {
                double cf = v.value("center_freq", 14000000.0);
                centerFreq.store(cf);
                double startOff = v.value("start_offset_freq", 0.0);
                targetFreqHz.store(cf + startOff);
                if (onCenterFreqChanged) onCenterFreqChanged(cf + startOff);
            }
            if (v.contains("start_mod") && v["start_mod"].is_string()) {
                std::string m = v["start_mod"].get<std::string>();
                int lc = (m == "wfm") ? -75000 : (m == "lsb" ? -2800 : (m == "usb" ? 300 : -4000));
                int hc = (m == "wfm") ? 75000 : (m == "lsb" ? -300 : (m == "usb" ? 2800 : 4000));
                setMode(m, lc, hc);
            }
        }
        else if (type == "profiles" && j.contains("value") && j["value"].is_array()) {
            std::lock_guard<std::mutex> lck(metaMtx);
            profiles.clear();
            for (auto& p : j["value"]) {
                Profile prof;
                prof.id = p.value("id", "");
                prof.name = p.value("name", prof.id);
                if (!prof.id.empty()) profiles.push_back(std::move(prof));
            }
        }
        else if (type == "smeter" && j.contains("value")) {
            smeterVal.store(j.value("value", 0.0f));
        }
    }
    catch (...) {}
}

void OpenWebRXClient::handleBinaryMessage(const std::vector<uint8_t>& payload) {
    if (payload.size() < 2) return;
    uint8_t binType = payload[0];
    if (!streaming.load()) return;

    if (binType != 2 && binType != 4 && binType != 5) {
        return;
    }

    double expectedRate = (binType == 2) ? 12000.0 : 48000.0;
    if (expectedRate != audioRate.load()) {
        audioRate.store(expectedRate);
        if (onAudioRateChanged) onAudioRateChanged(expectedRate);
    }

    std::string comp;
    {
        std::lock_guard<std::mutex> lck(metaMtx);
        comp = audioCompression;
    }

    const uint8_t* ptr = payload.data() + 1;
    size_t bytes = payload.size() - 1;
    const float scale = 1.0f / 32768.0f;

    if (comp == "adpcm") {
        if (binType == 5) {
            std::vector<int16_t> outL, outR;
            adpcmHdStereo.decodeStereoWithSync(ptr, bytes, outL, outR);
            int n = (int)std::min(outL.size(), outR.size());
            if (n > 0) {
                int cap = std::min(n, 32768);
                for (int i = 0; i < cap; i++) {
                    stream->writeBuf[i].re = (float)outL[i] * scale;
                    stream->writeBuf[i].im = (float)outR[i] * scale;
                }
                stream->swap(cap);
            }
        }
        else {
            std::vector<int16_t> out;
            ImaAdpcmState& st = (binType == 2) ? adpcmMono : adpcmHd;
            st.decodeMonoWithSync(ptr, bytes, out);
            int n = (int)out.size();
            if (n > 0) {
                int cap = std::min(n, 32768);
                for (int i = 0; i < cap; i++) {
                    float v = (float)out[i] * scale;
                    stream->writeBuf[i].re = v;
                    stream->writeBuf[i].im = v;
                }
                stream->swap(cap);
            }
        }
    }
    else {
        if (binType == 5) {
            int n = (int)(bytes / 4);
            if (n > 0) {
                int cap = std::min(n, 32768);
                for (int i = 0; i < cap; i++) {
                    int16_t l = (int16_t)((uint16_t)ptr[4 * i] | ((uint16_t)ptr[4 * i + 1] << 8));
                    int16_t r = (int16_t)((uint16_t)ptr[4 * i + 2] | ((uint16_t)ptr[4 * i + 3] << 8));
                    stream->writeBuf[i].re = (float)l * scale;
                    stream->writeBuf[i].im = (float)r * scale;
                }
                stream->swap(cap);
            }
        }
        else {
            int n = (int)(bytes / 2);
            if (n > 0) {
                int cap = std::min(n, 32768);
                for (int i = 0; i < cap; i++) {
                    int16_t s = (int16_t)((uint16_t)ptr[2 * i] | ((uint16_t)ptr[2 * i + 1] << 8));
                    float v = (float)s * scale;
                    stream->writeBuf[i].re = v;
                    stream->writeBuf[i].im = v;
                }
                stream->swap(cap);
            }
        }
    }
}

void OpenWebRXClient::worker() {
    std::vector<uint8_t> payload;
    while (!stopRequested.load() && open.load()) {
        uint8_t opcode = 0;
        if (!readWsFrame(opcode, payload, 2000)) {
            if (!stopRequested.load()) {
                struct pollfd pfd{};
                pfd.fd = sock;
                pfd.events = POLLERR | POLLHUP;
                if (sock < 0 || poll(&pfd, 1, 0) > 0) {
                    break;
                }
                continue;
            }
            break;
        }

        if (opcode == 0x08) {
            break;
        }
        else if (opcode == 0x09) {
            sendWsFrame(0x0A, payload.data(), payload.size());
            continue;
        }
        else if (opcode == 0x01) {
            handleTextMessage(std::string((const char*)payload.data(), payload.size()));
        }
        else if (opcode == 0x02) {
            handleBinaryMessage(payload);
        }
    }
    open.store(false);
}
