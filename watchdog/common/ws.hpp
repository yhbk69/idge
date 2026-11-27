#pragma once
// RFC 6455 client + server, shared by the device watchdog and the WS server.
// Header-only; frame encode/decode are pure functions so they can be unit tested.
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <random>
#include <string>

#include "hash.hpp"
#include "net.hpp"

namespace wd {
namespace ws {

enum class Op : uint8_t { Continuation = 0, Text = 1, Binary = 2,
                          Close = 8, Ping = 9, Pong = 10 };

struct Frame {
    bool fin = true;
    Op opcode = Op::Text;
    std::string payload;
};

const size_t kMaxFrame = 32u * 1024u * 1024u;
const size_t kMaxHttpHead = 64u * 1024u;

inline std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string encodeFrame(Op op, const std::string& payload, bool fin,
                               bool mask, uint32_t seed) {
    std::string out;
    out.push_back(static_cast<char>((fin ? 0x80u : 0u) | static_cast<uint8_t>(op)));
    const uint64_t len = payload.size();
    const uint8_t maskBit = mask ? 0x80u : 0u;
    if (len < 126) {
        out.push_back(static_cast<char>(maskBit | static_cast<uint8_t>(len)));
    } else if (len <= 0xFFFFu) {
        out.push_back(static_cast<char>(maskBit | 126u));
        out.push_back(static_cast<char>((len >> 8) & 0xFF));
        out.push_back(static_cast<char>(len & 0xFF));
    } else {
        out.push_back(static_cast<char>(maskBit | 127u));
        for (int i = 7; i >= 0; --i)
            out.push_back(static_cast<char>((len >> (8 * i)) & 0xFF));
    }
    if (!mask) {
        out.append(payload);
        return out;
    }
    uint8_t key[4];
    key[0] = static_cast<uint8_t>(seed & 0xFF);
    key[1] = static_cast<uint8_t>((seed >> 8) & 0xFF);
    key[2] = static_cast<uint8_t>((seed >> 16) & 0xFF);
    key[3] = static_cast<uint8_t>((seed >> 24) & 0xFF);
    out.append(reinterpret_cast<const char*>(key), 4);
    std::string body = payload;
    for (size_t i = 0; i < body.size(); ++i)
        body[i] = static_cast<char>(static_cast<uint8_t>(body[i]) ^ key[i % 4]);
    out.append(body);
    return out;
}

// Returns false when the buffer does not yet contain a complete frame.
inline bool decodeFrame(const std::string& buf, size_t* consumed, Frame* out) {
    *consumed = 0;
    if (buf.size() < 2) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(buf.data());
    out->fin = (p[0] & 0x80u) != 0;
    out->opcode = static_cast<Op>(p[0] & 0x0Fu);
    const bool masked = (p[1] & 0x80u) != 0;
    uint64_t len = p[1] & 0x7Fu;
    size_t pos = 2;
    if (len == 126) {
        if (buf.size() < pos + 2) return false;
        len = (static_cast<uint64_t>(p[pos]) << 8) | p[pos + 1];
        pos += 2;
    } else if (len == 127) {
        if (buf.size() < pos + 8) return false;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | p[pos + i];
        pos += 8;
        if ((len & 0x8000000000000000ull) != 0 || len > kMaxFrame) return false;
    }
    if (len > kMaxFrame) return false;
    const uint8_t* key = nullptr;
    if (masked) {
        if (buf.size() < pos + 4) return false;
        key = p + pos;
        pos += 4;
    }
    if (buf.size() < pos + len) return false;
    out->payload.assign(buf.data() + pos, static_cast<size_t>(len));
    if (masked) {
        for (size_t i = 0; i < out->payload.size(); ++i)
            out->payload[i] = static_cast<char>(
                static_cast<uint8_t>(out->payload[i]) ^ key[i % 4]);
    }
    *consumed = pos + static_cast<size_t>(len);
    return true;
}

inline std::string randomKey() {
    std::random_device rd;
    uint8_t bytes[16];
    for (uint8_t& b : bytes) b = static_cast<uint8_t>(rd() & 0xFF);
    return base64Encode(bytes, sizeof(bytes));
}

inline bool headerValue(const std::string& head, const std::string& key,
                        std::string* value) {
    const std::string wanted = lower(key);
    size_t start = 0;
    while (start < head.size()) {
        size_t end = head.find("\r\n", start);
        if (end == std::string::npos) end = head.size();
        const std::string line = head.substr(start, end - start);
        const size_t colon = line.find(':');
        if (colon != std::string::npos && lower(line.substr(0, colon)) == wanted) {
            size_t first = colon + 1;
            while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
            *value = line.substr(first);
            return true;
        }
        if (end == head.size()) break;
        start = end + 2;
    }
    return false;
}

// Reads one HTTP header block (used for WS handshake and plain HTTP requests).
// Bytes read past the header are returned in 'remainder'.
inline bool readHttpHead(net::Socket fd, std::string* head, std::string* remainder,
                         std::string* err, int timeoutMs = 15000) {
    std::string buf;
    char tmp[2048];
    const auto begin = std::chrono::steady_clock::now();
    for (;;) {
        const size_t pos = buf.find("\r\n\r\n");
        if (pos != std::string::npos) {
            *head = buf.substr(0, pos + 4);
            *remainder = buf.substr(pos + 4);
            return true;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begin).count();
        if (elapsed > timeoutMs || buf.size() > kMaxHttpHead) {
            if (err) *err = "HTTP header timeout or too large";
            return false;
        }
        int got = 0;
        const net::RecvStatus st = net::recvSome(fd, tmp, static_cast<int>(sizeof(tmp)), &got, err);
        if (st == net::RecvStatus::Ok) buf.append(tmp, static_cast<size_t>(got));
        else if (st == net::RecvStatus::Timeout) continue;
        else {
            if (err && err->empty()) *err = "connection closed while reading HTTP header";
            return false;
        }
    }
}

class Connection {
public:
    Connection(net::Socket fd, bool clientMode)
        : fd_(fd), client_(clientMode) {
        std::random_device rd;
        maskSeed_ = static_cast<uint32_t>(rd());
    }
    ~Connection() { close(); }

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    net::Socket fd() const { return fd_; }
    bool isOpen() const { return open_; }

    void setBuffered(const std::string& data) { rxbuf_ = data; }

    bool handshakeClient(const std::string& host, const std::string& path,
                         const std::string& token, std::string* err) {
        const std::string key = randomKey();
        std::string request =
            "GET " + (path.empty() ? std::string("/") : path) + " HTTP/1.1\r\n" +
            "Host: " + host + "\r\n" +
            "Upgrade: websocket\r\n" +
            "Connection: Upgrade\r\n" +
            "Sec-WebSocket-Key: " + key + "\r\n" +
            "Sec-WebSocket-Version: 13\r\n";
        if (!token.empty()) request += "Authorization: Bearer " + token + "\r\n";
        request += "\r\n";
        if (!net::sendAll(fd_, request, err)) return false;

        std::string head, rest;
        if (!readHttpHead(fd_, &head, &rest, err, 15000)) return false;
        if (head.find(" 101 ") == std::string::npos) {
            if (err) *err = "WebSocket upgrade rejected: " + head.substr(0, head.find("\r\n"));
            return false;
        }
        std::string accept;
        if (headerValue(head, "Sec-WebSocket-Accept", &accept) &&
            accept != websocketAccept(key)) {
            if (err) *err = "Sec-WebSocket-Accept mismatch";
            return false;
        }
        rxbuf_ = rest;
        open_ = true;
        return true;
    }

    // 'requestHead' was already read by the caller (single port HTTP/WS server).
    bool handshakeServer(const std::string& requestHead,
                         const std::string& expectedToken, std::string* err) {
        std::string upgrade, key;
        headerValue(requestHead, "Upgrade", &upgrade);
        if (lower(upgrade) != "websocket") {
            if (err) *err = "not a WebSocket upgrade request";
            return false;
        }
        if (!headerValue(requestHead, "Sec-WebSocket-Key", &key) || key.empty()) {
            if (err) *err = "missing Sec-WebSocket-Key";
            return false;
        }
        if (!expectedToken.empty()) {
            std::string auth;
            headerValue(requestHead, "Authorization", &auth);
            if (auth != "Bearer " + expectedToken) {
                const std::string body = "unauthorized";
                const std::string resp =
                    "HTTP/1.1 401 Unauthorized\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                net::sendAll(fd_, resp, nullptr);
                if (err) *err = "device token mismatch";
                return false;
            }
        }
        const std::string response =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + websocketAccept(key) + "\r\n\r\n";
        if (!net::sendAll(fd_, response, err)) return false;
        open_ = true;
        return true;
    }

    enum class Poll { Message, Timeout, Closed, Error };

    Poll poll(std::string* message, std::string* err) {
        for (;;) {
            if (!rxbuf_.empty()) {
                Frame frame;
                size_t used = 0;
                if (decodeFrame(rxbuf_, &used, &frame)) {
                    rxbuf_.erase(0, used);
                    if (frame.opcode == Op::Close) {
                        sendFrame(Op::Close, std::string(), nullptr);
                        open_ = false;
                        return Poll::Closed;
                    }
                    if (frame.opcode == Op::Ping) {
                        sendFrame(Op::Pong, frame.payload, nullptr);
                        continue;
                    }
                    if (frame.opcode == Op::Pong) continue;
                    if (frame.opcode != Op::Continuation) {
                        fragmentOp_ = frame.opcode;
                        fragment_.clear();
                    }
                    fragment_ += frame.payload;
                    if (frame.fin) {
                        if (fragmentOp_ == Op::Text) {
                            *message = fragment_;
                            fragment_.clear();
                            return Poll::Message;
                        }
                        fragment_.clear();
                    }
                    continue;
                }
            }
            char tmp[4096];
            int got = 0;
            const net::RecvStatus st =
                net::recvSome(fd_, tmp, static_cast<int>(sizeof(tmp)), &got, err);
            if (st == net::RecvStatus::Ok) {
                rxbuf_.append(tmp, static_cast<size_t>(got));
                if (rxbuf_.size() > kMaxFrame + 4096) {
                    if (err) *err = "WebSocket frame too large";
                    open_ = false;
                    return Poll::Error;
                }
                continue;
            }
            if (st == net::RecvStatus::Timeout) return Poll::Timeout;
            if (st == net::RecvStatus::Closed) { open_ = false; return Poll::Closed; }
            open_ = false;
            return Poll::Error;
        }
    }

    bool sendText(const std::string& text, std::string* err) {
        return sendFrame(Op::Text, text, err);
    }

    void close() {
        open_ = false;
        if (fd_ != net::kInvalidSocket) {
            net::closeSocket(fd_);
            fd_ = net::kInvalidSocket;
        }
    }

private:
    bool sendFrame(Op op, const std::string& payload, std::string* err) {
        std::lock_guard<std::mutex> lk(writeMtx_);
        if (fd_ == net::kInvalidSocket) return false;
        maskSeed_ += 0x9E3779B9u;
        const std::string frame = encodeFrame(op, payload, true, client_, maskSeed_);
        return net::sendAll(fd_, frame, err);
    }

    net::Socket fd_;
    bool client_;
    bool open_ = false;
    std::string rxbuf_;
    std::string fragment_;
    Op fragmentOp_ = Op::Text;
    uint32_t maskSeed_ = 0;
    std::mutex writeMtx_;
};

} // namespace ws
} // namespace wd
