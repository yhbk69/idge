#pragma once
// SHA1 (RFC 6455 accept key), MD5 (firmware/model checksum), Base64, hex.
// Header-only, no OpenSSL and no third-party code.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace wd {

inline uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32 - n));
}

inline std::string hexEncode(const uint8_t* data, size_t len) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 0x0F]);
    }
    return out;
}

inline std::string base64Encode(const uint8_t* data, size_t len) {
    static const char* tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(tbl[(v >> 18) & 63]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(i + 1 < len ? tbl[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < len ? tbl[v & 63] : '=');
    }
    return out;
}

inline std::string base64Encode(const std::string& s) {
    return base64Encode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

inline std::array<uint8_t, 20> sha1(const uint8_t* data, size_t len) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu,
                     0x10325476u, 0xC3D2E1F0u};
    std::vector<uint8_t> msg(data, data + len);
    const uint64_t bits = static_cast<uint64_t>(len) * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i)
        msg.push_back(static_cast<uint8_t>((bits >> (8 * i)) & 0xFF));

    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = &msg[off + static_cast<size_t>(i) * 4];
            w[i] = (static_cast<uint32_t>(p[0]) << 24) |
                   (static_cast<uint32_t>(p[1]) << 16) |
                   (static_cast<uint32_t>(p[2]) << 8) |
                   static_cast<uint32_t>(p[3]);
        }
        for (int i = 16; i < 80; ++i)
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20)      { f = (b & c) | (~b & d);         k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d;                  k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else             { f = b ^ c ^ d;                  k = 0xCA62C1D6u; }
            const uint32_t t = rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl32(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }

    std::array<uint8_t, 20> out{};
    for (int i = 0; i < 5; ++i) {
        out[static_cast<size_t>(i) * 4 + 0] = static_cast<uint8_t>(h[i] >> 24);
        out[static_cast<size_t>(i) * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
        out[static_cast<size_t>(i) * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
        out[static_cast<size_t>(i) * 4 + 3] = static_cast<uint8_t>(h[i]);
    }
    return out;
}

inline std::array<uint8_t, 20> sha1(const std::string& s) {
    return sha1(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

// RFC 6455: Sec-WebSocket-Accept = base64(SHA1(key + GUID))
inline std::string websocketAccept(const std::string& key) {
    const std::string magic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const auto digest = sha1(key + magic);
    return base64Encode(digest.data(), digest.size());
}

class Md5 {
public:
    Md5() { reset(); }
    void reset() {
        a_ = 0x67452301u; b_ = 0xEFCDAB89u; c_ = 0x98BADCFEu; d_ = 0x10325476u;
        total_ = 0; buffered_ = 0;
        std::memset(buffer_, 0, sizeof(buffer_));
    }
    void update(const uint8_t* data, size_t len) {
        total_ += len;
        while (len > 0) {
            const size_t take = 64 - buffered_;
            const size_t n = len < take ? len : take;
            std::memcpy(buffer_ + buffered_, data, n);
            buffered_ += n; data += n; len -= n;
            if (buffered_ == 64) { transform(buffer_); buffered_ = 0; }
        }
    }
    void update(const std::string& s) {
        update(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    std::array<uint8_t, 16> finish() {
        const uint64_t bits = total_ * 8;
        const uint8_t one = 0x80;
        update(&one, 1);
        const uint8_t zero = 0;
        while (buffered_ != 56) update(&zero, 1);
        uint8_t tail[8];
        for (int i = 0; i < 8; ++i) tail[i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFF);
        update(tail, 8);
        std::array<uint8_t, 16> out{};
        const uint32_t state[4] = {a_, b_, c_, d_};
        for (int i = 0; i < 4; ++i) {
            out[static_cast<size_t>(i) * 4 + 0] = static_cast<uint8_t>(state[i]);
            out[static_cast<size_t>(i) * 4 + 1] = static_cast<uint8_t>(state[i] >> 8);
            out[static_cast<size_t>(i) * 4 + 2] = static_cast<uint8_t>(state[i] >> 16);
            out[static_cast<size_t>(i) * 4 + 3] = static_cast<uint8_t>(state[i] >> 24);
        }
        return out;
    }
    std::string hex() {
        const auto d = finish();
        return hexEncode(d.data(), d.size());
    }
private:
    static uint32_t le32(const uint8_t* p) {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }
    void transform(const uint8_t block[64]) {
        static const int S[64] = {
            7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
            5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
            4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
            6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
        };
        static const uint32_t K[64] = {
            0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,
            0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
            0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,
            0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
            0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,
            0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
            0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,
            0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
            0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,
            0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
            0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,
            0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
            0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,
            0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
            0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,
            0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
        };
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) m[i] = le32(block + i * 4);
        uint32_t A = a_, B = b_, C = c_, D = d_;
        for (int i = 0; i < 64; ++i) {
            uint32_t f = 0;
            int g = 0;
            if (i < 16)      { f = (B & C) | (~B & D);     g = i; }
            else if (i < 32) { f = (D & B) | (~D & C);     g = (5 * i + 1) % 16; }
            else if (i < 48) { f = B ^ C ^ D;              g = (3 * i + 5) % 16; }
            else             { f = C ^ (B | ~D);           g = (7 * i) % 16; }
            const uint32_t t = D;
            D = C; C = B;
            f = f + A + K[i] + m[g];
            B = B + rotl32(f, static_cast<unsigned>(S[i]));
            A = t;
        }
        a_ += A; b_ += B; c_ += C; d_ += D;
    }
    uint32_t a_ = 0, b_ = 0, c_ = 0, d_ = 0;
    uint64_t total_ = 0;
    size_t buffered_ = 0;
    uint8_t buffer_[64]{};
};

inline std::string md5Hex(const std::string& s) {
    Md5 m;
    m.update(s);
    return m.hex();
}

} // namespace wd
