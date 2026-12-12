#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace asb {

class RbspWriter {
public:
    void bits(unsigned value, unsigned count)
    {
        while (count) {
            if (!used_) bytes_.push_back(0);
            bytes_.back() |= ((--count < 32 ? value >> count : 0u) & 1u) << (7 - used_);
            used_ = (used_ + 1) & 7u;
        }
    }
    void flag(bool value) { bits(value, 1); }
    std::size_t position() const noexcept { return bytes_.size() * 8 - ((8u - used_) & 7u); }
    void ue(unsigned value)
    {
        const auto code = value + 1;
        unsigned zeros = 0;
        for (auto remaining = code >> 1; remaining; remaining >>= 1) ++zeros;
        bits(0, zeros);
        bits(code, zeros + 1);
    }
    void se(int value) { ue(value > 0 ? static_cast<unsigned>(value * 2 - 1) : static_cast<unsigned>(-value * 2)); }
    void appendNal(std::vector<std::uint8_t> &bytes, std::initializer_list<std::uint8_t> header)
    {
        bytes.insert(bytes.end(), {0, 0, 0, 1});
        bytes.insert(bytes.end(), header);
        appendAligned(bytes);
    }
    void appendAligned(std::vector<std::uint8_t> &bytes)
    {
        flag(true);
        appendEscaped(bytes);
    }
    void appendEscaped(std::vector<std::uint8_t> &bytes) const
    {
        unsigned zeros = 0;
        for (const auto value : bytes_) {
            if (zeros == 2 && value < 4) {
                bytes.push_back(3);
                zeros = 0;
            }
            bytes.push_back(value);
            zeros = value ? 0 : zeros + 1;
        }
    }
private:
    std::vector<std::uint8_t> bytes_;
    unsigned used_ = 0;
};

class RbspReader {
public:
    RbspReader(const std::uint8_t *data, std::size_t bytes) : data_(data), bytes_(bytes) {}
    unsigned bits(unsigned count) noexcept
    {
        std::uint32_t value = 0;
        valid_ = valid_ && bits(count, value);
        return value;
    }
    unsigned ue() noexcept
    {
        std::uint32_t value = 0;
        valid_ = valid_ && ue(value);
        return value;
    }
    bool valid() const noexcept { return valid_; }
    std::size_t position() const noexcept { return position_; }
    const std::uint8_t *alignedTail() const noexcept { return valid_ && !remaining_ ? data_ : nullptr; }
    bool ue(std::uint32_t &value) noexcept
    {
        unsigned zeros = 0, bit = 0;
        for (;;) {
            if (!read(bit)) return false;
            if (bit) break;
            if (++zeros > 31) return false;
        }
        value = 1;
        while (zeros--) {
            if (!read(bit)) return false;
            value = value * 2 + bit;
        }
        --value;
        return true;
    }
    bool bits(unsigned count, std::uint32_t &value) noexcept
    {
        value = 0;
        while (count--) {
            unsigned bit = 0;
            if (!read(bit)) return false;
            value = value * 2 + bit;
        }
        return true;
    }
private:
    bool read(unsigned &value) noexcept
    {
        if (!remaining_) {
            if (!bytes_) return false;
            byte_ = *data_++;
            --bytes_;
            if (zeros_ == 2) {
                if (byte_ < 3) return false;
                if (byte_ == 3) {
                    if (!bytes_ || *data_ > 3) return false;
                    byte_ = *data_++;
                    --bytes_;
                    zeros_ = 0;
                }
            }
            zeros_ = byte_ ? 0 : zeros_ + 1;
            remaining_ = 8;
        }
        value = (byte_ >> --remaining_) & 1;
        ++position_;
        return true;
    }
    const std::uint8_t *data_;
    std::size_t bytes_, position_ = 0;
    unsigned zeros_ = 0, byte_ = 0, remaining_ = 0;
    bool valid_ = true;
};

}
