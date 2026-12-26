// QrCode.cpp : ISO/IEC 18004 QR Model 2，支持自动选择 1-40 版本
#include "QrCode.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <stdexcept>

namespace QrCode
{
namespace
{
    constexpr int kEccPerBlock[41] = {
        -1,7,10,15,20,26,18,20,24,30,18,20,24,26,30,22,24,28,30,28,28,
        28,28,30,30,26,28,30,30,30,30,30,30,30,30,30,30,30,30,30,30
    };
    constexpr int kNumBlocks[41] = {
        -1,1,1,1,1,1,2,2,2,2,4,4,4,4,4,6,6,6,6,7,8,
        8,9,9,10,12,12,12,13,14,15,16,17,18,19,19,20,21,22,24,25
    };

    struct Encoder
    {
        int version = 1;
        int size = 17;
        std::vector<std::uint8_t> modules;
        std::vector<std::uint8_t> function;

        explicit Encoder(int v) : version(v), size(v * 4 + 17),
            modules((size_t)(v * 4 + 17) * (v * 4 + 17), 0),
            function(modules.size(), 0) {}

        void Set(int x, int y, bool black, bool isFunction = true)
        {
            if (x < 0 || y < 0 || x >= size || y >= size) return;
            size_t i = (size_t)y * size + x;
            modules[i] = black ? 1 : 0;
            if (isFunction) function[i] = 1;
        }
        void Finder(int cx, int cy)
        {
            for (int dy = -4; dy <= 4; ++dy) for (int dx = -4; dx <= 4; ++dx) {
                int d = (std::max)(std::abs(dx), std::abs(dy));
                Set(cx + dx, cy + dy, d != 2 && d != 4);
            }
        }
        void Alignment(int cx, int cy)
        {
            for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx)
                Set(cx + dx, cy + dy, (std::max)(std::abs(dx), std::abs(dy)) != 1);
        }
        std::vector<int> AlignPositions() const
        {
            if (version == 1) return {};
            int n = version / 7 + 2;
            int step = version == 32 ? 26 : (version * 4 + n * 2 + 1) / (n * 2 - 2) * 2;
            std::vector<int> p(n);
            p[0] = 6;
            for (int i = n - 1, pos = size - 7; i >= 1; --i, pos -= step) p[i] = pos;
            return p;
        }
        void DrawPatterns()
        {
            for (int i = 0; i < size; ++i) {
                Set(6, i, i % 2 == 0);
                Set(i, 6, i % 2 == 0);
            }
            Finder(3, 3); Finder(size - 4, 3); Finder(3, size - 4);
            auto p = AlignPositions();
            for (size_t i = 0; i < p.size(); ++i) for (size_t j = 0; j < p.size(); ++j) {
                if ((i == 0 && j == 0) || (i == 0 && j + 1 == p.size()) || (i + 1 == p.size() && j == 0)) continue;
                Alignment(p[i], p[j]);
            }
            DrawFormat(0);
            DrawVersion();
        }
        void DrawFormat(int mask)
        {
            int data = (1 << 3) | mask; // 低容错的格式指示位为 01
            int rem = data;
            for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
            int bits = ((data << 10) | rem) ^ 0x5412;
            auto bit = [&](int i) { return ((bits >> i) & 1) != 0; };
            for (int i = 0; i <= 5; ++i) Set(8, i, bit(i));
            Set(8, 7, bit(6)); Set(8, 8, bit(7)); Set(7, 8, bit(8));
            for (int i = 9; i < 15; ++i) Set(14 - i, 8, bit(i));
            for (int i = 0; i < 8; ++i) Set(size - 1 - i, 8, bit(i));
            for (int i = 8; i < 15; ++i) Set(8, size - 15 + i, bit(i));
            Set(8, size - 8, true);
        }
        void DrawVersion()
        {
            if (version < 7) return;
            int rem = version;
            for (int i = 0; i < 12; ++i) rem = (rem << 1) ^ ((rem >> 11) * 0x1f25);
            int bits = (version << 12) | rem;
            for (int i = 0; i < 18; ++i) {
                bool b = ((bits >> i) & 1) != 0;
                int a = size - 11 + i % 3, c = i / 3;
                Set(a, c, b); Set(c, a, b);
            }
        }
        void DrawData(const std::vector<std::uint8_t>& codewords)
        {
            size_t bit = 0, total = codewords.size() * 8;
            for (int right = size - 1; right >= 1; right -= 2) {
                if (right == 6) right = 5;
                for (int vert = 0; vert < size; ++vert) {
                    for (int j = 0; j < 2; ++j) {
                        int x = right - j;
                        bool upward = ((right + 1) & 2) == 0;
                        int y = upward ? size - 1 - vert : vert;
                        size_t index = (size_t)y * size + x;
                        if (function[index]) continue;
                        bool dark = false;
                        if (bit < total) dark = ((codewords[bit >> 3] >> (7 - (bit & 7))) & 1) != 0;
                        ++bit;
                        if ((x + y) % 2 == 0) dark = !dark; // 掩码 0
                        modules[index] = dark ? 1 : 0;
                    }
                }
            }
        }
    };

    int RawModules(int v)
    {
        int r = (16 * v + 128) * v + 64;
        if (v >= 2) {
            int n = v / 7 + 2;
            r -= (25 * n - 10) * n - 55;
            if (v >= 7) r -= 36;
        }
        return r;
    }

    std::uint8_t Multiply(std::uint8_t x, std::uint8_t y)
    {
        std::uint8_t z = 0;
        for (int i = 7; i >= 0; --i) {
            z = (std::uint8_t)((z << 1) ^ ((z >> 7) * 0x11d));
            z ^= ((y >> i) & 1) * x;
        }
        return z;
    }

    std::vector<std::uint8_t> Divisor(int degree)
    {
        std::vector<std::uint8_t> r(degree, 0);
        r[degree - 1] = 1;
        std::uint8_t root = 1;
        for (int i = 0; i < degree; ++i) {
            for (int j = 0; j < degree; ++j) {
                r[j] = Multiply(r[j], root);
                if (j + 1 < degree) r[j] ^= r[j + 1];
            }
            root = Multiply(root, 2);
        }
        return r;
    }

    std::vector<std::uint8_t> Remainder(const std::uint8_t* data, int length, const std::vector<std::uint8_t>& divisor)
    {
        std::vector<std::uint8_t> r(divisor.size(), 0);
        for (int i = 0; i < length; ++i) {
            std::uint8_t factor = data[i] ^ r.front();
            r.erase(r.begin()); r.push_back(0);
            for (size_t j = 0; j < r.size(); ++j) r[j] ^= Multiply(divisor[j], factor);
        }
        return r;
    }

    void AppendBits(std::vector<std::uint8_t>& bits, unsigned value, int count)
    {
        for (int i = count - 1; i >= 0; --i) bits.push_back((value >> i) & 1);
    }

    std::vector<std::uint8_t> MakeCodewords(const std::string& text, int version)
    {
        int raw = RawModules(version) / 8;
        int dataLength = raw - kEccPerBlock[version] * kNumBlocks[version];
        std::vector<std::uint8_t> bits;
        AppendBits(bits, 4, 4); // 字节模式
        AppendBits(bits, (unsigned)text.size(), version <= 9 ? 8 : 16);
        for (unsigned char c : text) AppendBits(bits, c, 8);
        AppendBits(bits, 0, (std::min)(4, dataLength * 8 - (int)bits.size()));
        AppendBits(bits, 0, (8 - (int)bits.size() % 8) % 8);
        for (unsigned pad = 0xec; (int)bits.size() < dataLength * 8; pad ^= 0xec ^ 0x11) AppendBits(bits, pad, 8);

        std::vector<std::uint8_t> data;
        data.reserve(dataLength);
        for (size_t i = 0; i < bits.size(); i += 8) {
            unsigned b = 0; for (int j = 0; j < 8; ++j) b = (b << 1) | bits[i + j];
            data.push_back((std::uint8_t)b);
        }

        int blocks = kNumBlocks[version], eccLen = kEccPerBlock[version];
        int shortBlocks = blocks - raw % blocks;
        int shortLen = raw / blocks - eccLen;
        auto divisor = Divisor(eccLen);
        std::vector<std::vector<std::uint8_t>> dataBlocks(blocks), eccBlocks(blocks);
        int offset = 0, maxData = 0;
        for (int i = 0; i < blocks; ++i) {
            int len = shortLen + (i < shortBlocks ? 0 : 1);
            dataBlocks[i].assign(data.begin() + offset, data.begin() + offset + len);
            eccBlocks[i] = Remainder(data.data() + offset, len, divisor);
            offset += len; maxData = (std::max)(maxData, len);
        }
        std::vector<std::uint8_t> result;
        result.reserve(raw);
        for (int i = 0; i < maxData; ++i)
            for (int b = 0; b < blocks; ++b) if (i < (int)dataBlocks[b].size()) result.push_back(dataBlocks[b][i]);
        for (int i = 0; i < eccLen; ++i)
            for (int b = 0; b < blocks; ++b) result.push_back(eccBlocks[b][i]);
        return result;
    }
}

bool Image::Black(int x, int y) const
{
    return x >= 0 && y >= 0 && x < size && y < size && modules[(size_t)y * size + x] != 0;
}

Image Generate(const std::string& text)
{
    try {
        if (text.size() > 2953) return {};
        for (int v = 1; v <= 40; ++v) {
            int capacity = RawModules(v) / 8 - kEccPerBlock[v] * kNumBlocks[v];
            int countBits = v <= 9 ? 8 : 16;
            long long used = 4 + countBits + (long long)text.size() * 8;
            if (used > (long long)capacity * 8) continue;
            Encoder encoder(v);
            encoder.DrawPatterns();
            encoder.DrawData(MakeCodewords(text, v));
            Image image;
            image.size = encoder.size;
            image.modules = std::move(encoder.modules);
            return image;
        }
    } catch (...) {}
    return {};
}

} // namespace QrCode
