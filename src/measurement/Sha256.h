#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace fmvst::measurement {

class Sha256 {
public:
    Sha256() = default;

    void update(const void* data, std::size_t size) noexcept {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        totalBytes_ += static_cast<std::uint64_t>(size);
        while (size != 0) {
            const std::size_t count =
                (size < block_.size() - blockBytes_) ? size : block_.size() - blockBytes_;
            for (std::size_t i = 0; i < count; ++i)
                block_[blockBytes_ + i] = bytes[i];
            blockBytes_ += count;
            bytes += count;
            size -= count;
            if (blockBytes_ == block_.size()) {
                transform(block_.data());
                blockBytes_ = 0;
            }
        }
    }

    std::string finish() noexcept {
        const std::uint64_t bitLength = totalBytes_ * 8u;
        block_[blockBytes_++] = 0x80u;
        if (blockBytes_ > 56) {
            while (blockBytes_ < block_.size())
                block_[blockBytes_++] = 0;
            transform(block_.data());
            blockBytes_ = 0;
        }
        while (blockBytes_ < 56)
            block_[blockBytes_++] = 0;
        for (int shift = 56; shift >= 0; shift -= 8)
            block_[blockBytes_++] = static_cast<std::uint8_t>(
                (bitLength >> shift) & 0xffu);
        transform(block_.data());
        blockBytes_ = 0;

        std::ostringstream output;
        output << std::hex << std::setfill('0');
        for (std::uint32_t value : state_)
            output << std::setw(8) << value;
        return output.str();
    }

private:
    static constexpr std::array<std::uint32_t, 64> kRound {{
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    }};

    static std::uint32_t rotateRight(std::uint32_t value,
                                     unsigned amount) noexcept {
        return (value >> amount) | (value << (32u - amount));
    }

    void transform(const std::uint8_t* block) noexcept {
        std::array<std::uint32_t, 64> words {};
        for (std::size_t i = 0; i < 16; ++i) {
            const std::size_t offset = i * 4;
            words[i] = (std::uint32_t(block[offset]) << 24) |
                (std::uint32_t(block[offset + 1]) << 16) |
                (std::uint32_t(block[offset + 2]) << 8) |
                std::uint32_t(block[offset + 3]);
        }
        for (std::size_t i = 16; i < words.size(); ++i) {
            const std::uint32_t x = words[i - 15];
            const std::uint32_t y = words[i - 2];
            const std::uint32_t s0 = rotateRight(x, 7) ^
                rotateRight(x, 18) ^ (x >> 3);
            const std::uint32_t s1 = rotateRight(y, 17) ^
                rotateRight(y, 19) ^ (y >> 10);
            words[i] = words[i - 16] + s0 + words[i - 7] + s1;
        }

        std::uint32_t a = state_[0], b = state_[1];
        std::uint32_t c = state_[2], d = state_[3];
        std::uint32_t e = state_[4], f = state_[5];
        std::uint32_t g = state_[6], h = state_[7];
        for (std::size_t i = 0; i < words.size(); ++i) {
            const std::uint32_t sum1 = rotateRight(e, 6) ^
                rotateRight(e, 11) ^ rotateRight(e, 25);
            const std::uint32_t choice = (e & f) ^ (~e & g);
            const std::uint32_t temp1 =
                h + sum1 + choice + kRound[i] + words[i];
            const std::uint32_t sum0 = rotateRight(a, 2) ^
                rotateRight(a, 13) ^ rotateRight(a, 22);
            const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = sum0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        state_[0] += a; state_[1] += b;
        state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f;
        state_[6] += g; state_[7] += h;
    }

    std::array<std::uint32_t, 8> state_ {{
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    }};
    std::array<std::uint8_t, 64> block_ {};
    std::size_t blockBytes_ = 0;
    std::uint64_t totalBytes_ = 0;
};

inline bool sha256File(const std::filesystem::path& path,
                       std::string& digest,
                       std::string& error) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error = "Could not open file for SHA-256: " + path.u8string();
        return false;
    }
    Sha256 hash;
    // Keep the streaming buffer on the heap: a 1 MiB automatic array can
    // exhaust Windows' default 1 MiB executable stack in small test hosts.
    std::vector<char> buffer;
    try {
        buffer.resize(1024u * 1024u);
    } catch (...) {
        error = "Not enough memory for the SHA-256 streaming buffer.";
        return false;
    }
    while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = stream.gcount();
        if (count > 0)
            hash.update(buffer.data(), static_cast<std::size_t>(count));
    }
    if (!stream.eof()) {
        error = "Could not read complete file for SHA-256: " + path.u8string();
        return false;
    }
    digest = hash.finish();
    return true;
}

} // namespace fmvst::measurement
