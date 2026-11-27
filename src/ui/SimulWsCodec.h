// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The few pieces of RFC 6455 the Hy-SimulMT client needs: client frames (always masked)
// and a bounded reader for server frames. Portable C++ (no Qt), so it is testable; the
// opening handshake and the socket live in SimulWebSocket.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace veyra::ui::ws {

enum Opcode : uint8_t { Continuation = 0x0, Text = 0x1, Binary = 0x2, Close = 0x8, Ping = 0x9, Pong = 0xA };

inline std::string clientFrame(uint8_t opcode, std::string_view payload, uint32_t mask) {
    std::string out;
    out.reserve(payload.size() + 14);
    out.push_back(char(0x80 | (opcode & 0x0F)));
    const uint64_t size = payload.size();
    if (size < 126) {
        out.push_back(char(0x80 | size));
    } else if (size <= 0xFFFF) {
        out.push_back(char(0x80 | 126));
        out.push_back(char(size >> 8));
        out.push_back(char(size));
    } else {
        out.push_back(char(0x80 | 127));
        for (int shift = 56; shift >= 0; shift -= 8) out.push_back(char(size >> shift));
    }
    const char key[4] = {char(mask >> 24), char(mask >> 16), char(mask >> 8), char(mask)};
    out.append(key, 4);
    const size_t begin = out.size();
    out.append(payload);
    for (size_t i = 0; i < payload.size(); ++i) out[begin + i] = char(out[begin + i] ^ key[i & 3]);
    return out;
}

class FrameReader {
public:
    enum class Result { NeedMore, Message, Error };
    struct Message {
        uint8_t opcode = 0;
        std::string payload;
    };

    explicit FrameReader(size_t maxMessage = 1 << 20) : maxMessage_(maxMessage) {}

    void feed(std::string_view bytes) { buffer_.append(bytes); }
    void reset() {
        buffer_.clear();
        partial_.clear();
        partialOpcode_ = 0;
    }

    // The next complete message; control frames come out as soon as they arrive, also in
    // the middle of a fragmented data message.
    Result next(Message& out, std::string& error) {
        for (;;) {
            if (buffer_.size() < 2) return Result::NeedMore;
            const auto b0 = uint8_t(buffer_[0]), b1 = uint8_t(buffer_[1]);
            const bool fin = (b0 & 0x80) != 0;
            const uint8_t opcode = b0 & 0x0F;
            const bool masked = (b1 & 0x80) != 0;
            if (b0 & 0x70) return fail(error, "reserved bits set");
            size_t header = 2;
            uint64_t size = b1 & 0x7F;
            if (size == 126) {
                if (buffer_.size() < 4) return Result::NeedMore;
                size = (uint64_t(uint8_t(buffer_[2])) << 8) | uint8_t(buffer_[3]);
                header = 4;
            } else if (size == 127) {
                if (buffer_.size() < 10) return Result::NeedMore;
                size = 0;
                for (int i = 0; i < 8; ++i) size = (size << 8) | uint8_t(buffer_[2 + i]);
                header = 10;
            }
            const bool control = opcode >= 0x8;
            if (control && (!fin || size > 125)) return fail(error, "bad control frame");
            if (!control && opcode != Continuation && opcode != Text && opcode != Binary)
                return fail(error, "unknown opcode");
            if (size > maxMessage_ || partial_.size() + size > maxMessage_) return fail(error, "message too large");
            const size_t keyAt = header;
            if (masked) header += 4;
            if (buffer_.size() < header + size) return Result::NeedMore;
            std::string payload = buffer_.substr(header, size_t(size));
            if (masked)
                for (size_t i = 0; i < payload.size(); ++i) payload[i] = char(payload[i] ^ buffer_[keyAt + (i & 3)]);
            buffer_.erase(0, header + size_t(size));

            if (control) {
                out.opcode = opcode;
                out.payload = std::move(payload);
                return Result::Message;
            }
            if (opcode == Continuation) {
                if (!partialOpcode_) return fail(error, "continuation without a message");
            } else {
                if (partialOpcode_) return fail(error, "new message inside a fragmented one");
                partialOpcode_ = opcode;
            }
            partial_.append(payload);
            if (!fin) continue;
            out.opcode = partialOpcode_;
            out.payload = std::move(partial_);
            partial_.clear();
            partialOpcode_ = 0;
            return Result::Message;
        }
    }

private:
    static Result fail(std::string& error, const char* why) {
        error = why;
        return Result::Error;
    }
    std::string buffer_, partial_;
    uint8_t partialOpcode_ = 0;
    size_t maxMessage_;
};

} // namespace veyra::ui::ws
