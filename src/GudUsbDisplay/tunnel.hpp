// SPDX-License-Identifier: MIT
// GUD tunnel: serializer and incremental parser. No platform dependencies.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "gud_tunnel.h"

namespace gud::tunnel {

using Bytes = std::span<const uint8_t>;

uint32_t crc32(Bytes data);

enum class Type : uint8_t {
    Hello = GUD_TUNNEL_HELLO,
    HelloAck = GUD_TUNNEL_HELLO_ACK,
    CtrlIn = GUD_TUNNEL_CTRL_IN,
    CtrlOut = GUD_TUNNEL_CTRL_OUT,
    CtrlResp = GUD_TUNNEL_CTRL_RESP,
    Bulk = GUD_TUNNEL_BULK,
    Bye = GUD_TUNNEL_BYE,
    Event = GUD_TUNNEL_EVENT,
};

struct Header {
    Type type{};
    uint8_t request = 0;
    uint8_t status = 0;
    uint16_t seq = 0;
    uint16_t value = 0;
    uint32_t length = 0;
    bool operator==(const Header&) const = default;
};

// Number of zero bytes after the payload (0 or 4), so that every message ends
// with a short USB packet.
constexpr uint32_t paddingFor(uint32_t length) {
    return (uint64_t{GUD_TUNNEL_HDR_SIZE} + length) % GUD_TUNNEL_PAD_ALIGN ? 0 : GUD_TUNNEL_PAD_SIZE;
}
constexpr uint64_t wireSize(uint32_t length) {
    return uint64_t{GUD_TUNNEL_HDR_SIZE} + length + paddingFor(length);
}

using HeaderBytes = std::array<uint8_t, GUD_TUNNEL_HDR_SIZE>;
HeaderBytes encodeHeader(const Header& h);

// Appends header, payload and padding. header.length is taken from the payload.
// Returns false and appends nothing if the message would break the protocol.
bool serialize(std::vector<uint8_t>& out, Header header, Bytes payload);

// Which side is receiving. A type sent in the wrong direction is an error.
enum class Receiver { App, Pc };

enum class Error {
    None,
    BadHeader,   // magic, CRC, reserved or misplaced fields
    BadType,     // unknown or wrong direction
    BadLength,   // violates the type's limit
    BadPadding,  // padding is not zero
    Rejected,    // the sink refused the message
};

// Checks magic and CRC before anything else.
Error decodeHeader(std::span<const uint8_t, GUD_TUNNEL_HDR_SIZE> raw, Receiver receiver, Header& out);

// Receives messages. Payload arrives in pieces, so nothing is allocated on the
// strength of a received length.
class Sink {
public:
    virtual ~Sink() = default;
    // Return false to reject, e.g. if a BULK length does not match SET_BUFFER.
    virtual bool onHeader(const Header& h) = 0;
    virtual void onPayload(Bytes part) = 0;
    // Called once payload and padding are complete.
    virtual bool onEnd(const Header& h) = 0;
};

enum class Start {
    // Drop everything until one feed() call begins with a valid HELLO. Each
    // feed() must then be exactly one read() from the accessory.
    AwaitHello,
    // The first byte is the start of a message.
    Aligned,
};

class Parser {
public:
    Parser(Receiver receiver, Start start, Sink& sink) : receiver_(receiver), sink_(sink) { reset(start); }

    // Any split of the input is allowed once synchronised. After an error the
    // parser ignores all input until reset(); the connection must be restarted.
    Error feed(Bytes data);
    void reset(Start start);
    Error error() const { return error_; }
    bool synced() const { return synced_; }
    // True between two messages.
    bool idle() const { return state_ == State::Header && have_ == 0; }

private:
    enum class State { Header, Payload, Padding };
    Error fail(Error e) { return error_ = e; }
    Error finishHeader();
    Error finishMessage();

    Receiver receiver_;
    Sink& sink_;
    State state_ = State::Header;
    Error error_ = Error::None;
    bool synced_ = false;
    HeaderBytes raw_{};
    size_t have_ = 0;
    uint32_t left_ = 0;
    Header header_;
};

// Fixed payloads. decode() returns nothing if the size or content is invalid.
struct Hello {
    uint16_t minVersion = GUD_TUNNEL_VERSION;
    uint16_t maxVersion = GUD_TUNNEL_VERSION;
    uint32_t nonce = 0;
    std::array<uint8_t, 8> encode() const;
    static std::optional<Hello> decode(Bytes p);
};
struct HelloAck {
    uint16_t version = GUD_TUNNEL_VERSION;
    uint32_t nonce = 0;
    std::array<uint8_t, 8> encode() const;
    static std::optional<HelloAck> decode(Bytes p);
};
struct CtrlIn {
    uint16_t wLength = 0;
    std::array<uint8_t, 2> encode() const;
    static std::optional<CtrlIn> decode(Bytes p);  // at most GUD_TUNNEL_MAX_CTRL
};
struct Event {
    uint16_t event = 0;
    uint32_t param = 0;
    std::array<uint8_t, 8> encode() const;
    static std::optional<Event> decode(Bytes p);
};

}  // namespace gud::tunnel
