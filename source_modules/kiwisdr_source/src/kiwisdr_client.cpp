#include "kiwisdr_client.h"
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

KiwiSDRClient::KiwiSDRClient(const std::string& host, int port, const std::string& password, dsp::stream<dsp::complex_t>* stream)
    : host(host), port(port), password(password), stream(stream) {}

KiwiSDRClient::~KiwiSDRClient() {
    close();
}

std::string KiwiSDRClient::getServerStatus() const {
    std::lock_guard<std::mutex> lck(statusMtx);
    return serverStatus;
}

bool KiwiSDRClient::connect(std::string& errOut) {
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
            int pr = poll(&pfd, 1, 5000);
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

    // WebSocket Upgrade handshake
    uint8_t nonce[16];
    std::random_device rd;
    for (int i = 0; i < 16; i++) nonce[i] = (uint8_t)(rd() & 0xFF);
    std::string wsKey = base64Encode(nonce, 16);

    uint64_t ts = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::string req =
        "GET /kiwi/" + std::to_string(ts) + "/SND HTTP/1.1\r\n"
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
            errOut = "Handshake timeout from KiwiSDR";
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
            errOut = "Invalid HTTP response from KiwiSDR";
            closeNativeSock(sock);
            sock = -1;
            return false;
        }
    }

    if (hdr.find("101") == std::string::npos) {
        errOut = "KiwiSDR rejected WebSocket upgrade";
        closeNativeSock(sock);
        sock = -1;
        return false;
    }

    open.store(true);
    stopRequested.store(false);
    stream->clearWriteStop();

    std::string pwd = password.empty() ? "#" : password;
    sendWsText("SET auth t=kiwi p=" + pwd);
    sendWsText("SET ident_user=SDRPlusPlus");
    sendWsText("SET AR OK in=12000 out=48000");
    sendWsText("SET compression=0");
    setFrequency(freqHz.load());
    sendWsText("SET agc=1 hang=0 thresh=-100 slope=6 decay=1000 manGain=50");
    sendWsText("SET keepalive");

    workerThread = std::thread(&KiwiSDRClient::worker, this);
    return true;
}

void KiwiSDRClient::close() {
    stopRequested.store(true);
    open.store(false);
    if (stream) { stream->stopWriter(); }
    if (sock >= 0) {
        closeNativeSock(sock);
        sock = -1;
    }
    if (workerThread.joinable()) {
        workerThread.join();
    }
    if (stream) { stream->clearWriteStop(); }
}

void KiwiSDRClient::setFrequency(double hz) {
    hz = std::clamp(hz, 0.0, 32000000.0);
    freqHz.store(hz);
    if (open.load()) {
        char buf[160];
        snprintf(buf, sizeof(buf), "SET mod=iq low_cut=-6000 high_cut=6000 freq=%.3f", hz / 1000.0);
        sendWsText(buf);
    }
}

bool KiwiSDRClient::recvExact(uint8_t* buf, size_t len, int timeoutMs) {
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

bool KiwiSDRClient::sendAll(const uint8_t* buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        if (sock < 0) return false;
        ssize_t s = ::send(sock, (const char*)(buf + sent), len - sent, 0);
        if (s <= 0) return false;
        sent += (size_t)s;
    }
    return true;
}

bool KiwiSDRClient::sendWsFrame(uint8_t opcode, const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lck(sendMtx);
    if (!open.load() || sock < 0) return false;

    uint8_t mask[4] = { 0x3A, 0x7F, 0x91, 0x4C };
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

bool KiwiSDRClient::sendWsText(const std::string& text) {
    return sendWsFrame(0x01, (const uint8_t*)text.data(), text.size());
}

bool KiwiSDRClient::readWsFrame(uint8_t& opcode, std::vector<uint8_t>& payload, int timeoutMs) {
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

    if (len > 1024 * 1024) return false;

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

void KiwiSDRClient::worker() {
    auto lastKeepalive = std::chrono::steady_clock::now();
    std::vector<uint8_t> payload;

    while (!stopRequested.load() && open.load()) {
        auto now = std::chrono::steady_clock::now();
        if (now - lastKeepalive >= std::chrono::seconds(4)) {
            sendWsText("SET keepalive");
            lastKeepalive = now;
        }

        uint8_t opcode = 0;
        if (!readWsFrame(opcode, payload, 1500)) {
            if (!stopRequested.load()) {
                // Retry once on idle timeout; exit if socket died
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

        if (payload.size() < 4) continue;

        if (memcmp(payload.data(), "MSG", 3) == 0) {
            std::string msg((const char*)payload.data() + 4, payload.size() - 4);
            size_t srPos = msg.find("sample_rate=");
            if (srPos != std::string::npos) {
                try {
                    double sr = std::stod(msg.substr(srPos + 12));
                    if (sr > 1000.0) {
                        sampleRate.store(sr);
                        int rounded = (int)std::llround(sr);
                        sendWsText("SET AR OK in=" + std::to_string(rounded) + " out=48000");
                        if (onSampleRateChanged) onSampleRateChanged(sr);
                    }
                }
                catch (...) {}
            }
            if (msg.find("too_busy=") != std::string::npos || msg == "monitor") {
                std::string err = "KiwiSDR is full (all receiver slots busy)";
                {
                    std::lock_guard<std::mutex> lck(statusMtx);
                    serverStatus = err;
                }
                if (onError) onError(err);
                break;
            }
            if (msg.find("badp=1") != std::string::npos) {
                std::string err = "KiwiSDR rejected password";
                {
                    std::lock_guard<std::mutex> lck(statusMtx);
                    serverStatus = err;
                }
                if (onError) onError(err);
                break;
            }
        }
        else if (memcmp(payload.data(), "SND", 3) == 0) {
            uint8_t flags = payload[3];
            uint16_t smRaw = ((uint16_t)payload[8] << 8) | payload[9];
            smeterDbm.store(0.1f * (float)smRaw - 127.0f);

            bool isIQ = (flags & 0x08) != 0;
            size_t headerLen = isIQ ? 20 : 10;
            if (isIQ && payload.size() > headerLen) {
                int sampCount = (int)((payload.size() - headerLen) / 4);
                if (sampCount > 0 && streaming.load()) {
                    const uint8_t* ptr = payload.data() + headerLen;
                    const float scale = 1.0f / 32768.0f;
                    for (int i = 0; i < sampCount; i++) {
                        int16_t iVal = (int16_t)(((uint16_t)ptr[4 * i] << 8) | ptr[4 * i + 1]);
                        int16_t qVal = (int16_t)(((uint16_t)ptr[4 * i + 2] << 8) | ptr[4 * i + 3]);
                        stream->writeBuf[i].re = (float)iVal * scale;
                        stream->writeBuf[i].im = (float)qVal * scale;
                    }
                    if (!stream->swap(sampCount)) {
                        break;
                    }
                }
            }
        }
    }

    open.store(false);
}
