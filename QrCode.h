// QrCode.h : 无外部依赖的 QR Code 生成器（字节模式、低容错）
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace QrCode
{
    struct Image
    {
        int size = 0;
        std::vector<std::uint8_t> modules; // 0=白，1=黑；不包含静区
        bool Black(int x, int y) const;
    };

    Image Generate(const std::string& utf8Text);
}
