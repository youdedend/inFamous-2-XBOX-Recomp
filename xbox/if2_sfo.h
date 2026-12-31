// if2_sfo.h -- bounded, allocation-conscious PARAM.SFO TITLE_ID parser.
// Pure C++17; no Windows, game data, or runtime dependency.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace xbox::if2 {

inline uint16_t If2Le16(const uint8_t* p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
inline uint32_t If2Le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

inline std::string If2ParseTitleId(const uint8_t* data, size_t size) {
    if (!data || size < 0x20 || data[0] != 0x00 || data[1] != 'P' ||
        data[2] != 'S' || data[3] != 'F') return {};
    const uint32_t keys = If2Le32(data + 0x08);
    const uint32_t values = If2Le32(data + 0x0c);
    const uint32_t count = If2Le32(data + 0x10);
    if (count > 4096 || keys > size || values > size || count > (size - 0x14) / 16) return {};
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = data + 0x14 + (size_t)i * 16;
        const uint16_t keyOffset = If2Le16(entry);
        const uint32_t dataLength = If2Le32(entry + 4);
        const uint32_t dataOffset = If2Le32(entry + 12);
        if (keys >= size || keyOffset >= size - keys || values >= size || dataOffset >= size - values)
            continue;
        const char* key = reinterpret_cast<const char*>(data + keys + keyOffset);
        const size_t keyLeft = size - (keys + keyOffset);
        if (keyLeft < 9 || std::memcmp(key, "TITLE_ID", 9) != 0) continue;
        if (dataLength < 8 || dataOffset > size - values ||
            dataLength > size - values - dataOffset) continue;
        const char* id = reinterpret_cast<const char*>(data + values + dataOffset);
        std::string result(id, std::min<size_t>(dataLength, 16));
        const size_t nul = result.find('\0');
        if (nul != std::string::npos) result.resize(nul);
        const size_t first = result.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return {};
        const size_t last = result.find_last_not_of(" \t\r\n");
        return result.substr(first, last - first + 1);
    }
    return {};
}

} // namespace xbox::if2
