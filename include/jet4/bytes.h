#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include <string>

namespace jet4 {

using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
using ByteView = const Byte*;

inline Bytes make_bytes(std::size_t n, Byte fill = 0) {
    return Bytes(n, fill);
}

} // namespace jet4