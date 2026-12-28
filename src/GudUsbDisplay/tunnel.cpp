// SPDX-License-Identifier: MIT
#include "tunnel.hpp"

#include <algorithm>

namespace gud::tunnel {
namespace {

constexpr auto kCrcTable = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        t[i] = c;
    }
    return t;
}();

void put16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
void put32(uint8_t* p, uint32_t v) {
    put16(p, static_cast<uint16_t>(v));
    put16(p + 2, static_cast<uint16_t>(v >> 16));
}
uint16_t get16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t get32(const uint8_t* p) { return get16(p) | static_cast<uint32_t>(get16(p + 2)) << 16; }

bool lengthOk(Type t, uint32_t n) {
    switch (t) {
        case Type::Hello:
        case Type::HelloAck:
        case Type::Event: return n == 8;
        case Type::CtrlIn: return n == 2;
        case Type::Bye: return n == 0;
        case Type::CtrlOut:
        case Type::CtrlResp: return n <= GUD_TUNNEL_MAX_CTRL;
        case Type::Bulk: return n <= GUD_TUNNEL_MAX_BULK;
    }
    return false;
}

bool typeOk(uint8_t t, Receiver r) {
    switch (t) {
        case GUD_TUNNEL_HELLO:
        case GUD_TUNNEL_CTRL_IN:
        case GUD_TUNNEL_CTRL_OUT:
        case GUD_TUNNEL_BULK: return r == Receiver::App;
        case GUD_TUNNEL_HELLO_ACK:
        case GUD_TUNNEL_CTRL_RESP:
        case GUD_TUNNEL_EVENT: return r == Receiver::Pc;
        case GUD_TUNNEL_BYE: return true;
        default: return false;
    }
}

// request and status are only meaningful for some types and otherwise 0.
bool fieldsOk(const Header& h) {
    bool ctrl = h.type == Type::CtrlIn || h.type == Type::CtrlOut || h.type == Type::CtrlResp;
    return (ctrl || h.request == 0) && (h.type == Type::CtrlResp || h.status == 0);
}

}  // namespace

uint32_t crc32(Bytes data) {
    uint32_t c = ~0u;
    for (uint8_t b : data) c = kCrcTable[(c ^ b) & 0xFF] ^ (c >> 8);
    return ~c;
}

HeaderBytes encodeHeader(const Header& h) {
    HeaderBytes b{};
    put32(&b[0], GUD_TUNNEL_MAGIC);
    b[4] = static_cast<uint8_t>(h.type);
    b[5] = h.request;
    b[6] = h.status;
    put16(&b[8], h.seq);
    put16(&b[10], h.value);
    put32(&b[12], h.length);
    put32(&b[16], crc32(Bytes(b).first(16)));
    return b;
}

bool serialize(std::vector<uint8_t>& out, Header header, Bytes payload) {
    if (payload.size() > GUD_TUNNEL_MAX_BULK) return false;
    header.length = static_cast<uint32_t>(payload.size());
    if (!lengthOk(header.type, header.length) || !fieldsOk(header)) return false;
    auto head = encodeHeader(header);
    out.insert(out.end(), head.begin(), head.end());
    out.insert(out.end(), payload.begin(), payload.end());
    out.insert(out.end(), paddingFor(header.length), uint8_t{0});
    return true;
}

Error decodeHeader(std::span<const uint8_t, GUD_TUNNEL_HDR_SIZE> raw, Receiver receiver, Header& out) {
    if (get32(&raw[0]) != GUD_TUNNEL_MAGIC || get32(&raw[16]) != crc32(raw.first(16)))
        return Error::BadHeader;
    if (!typeOk(raw[4], receiver)) return Error::BadType;
    Header h;
    h.type = static_cast<Type>(raw[4]);
    h.request = raw[5];
    h.status = raw[6];
    h.seq = get16(&raw[8]);
    h.value = get16(&raw[10]);
    h.length = get32(&raw[12]);
    if (raw[7] != 0 || !fieldsOk(h)) return Error::BadHeader;
    if (!lengthOk(h.type, h.length)) return Error::BadLength;
    out = h;
    return Error::None;
}

void Parser::reset(Start start) {
    state_ = State::Header;
    error_ = Error::None;
    synced_ = start == Start::Aligned;
    have_ = 0;
    left_ = 0;
}

Error Parser::feed(Bytes data) {
    if (error_ != Error::None) return error_;
    if (!synced_) {
        Header h;
        if (data.size() < GUD_TUNNEL_HDR_SIZE ||
            decodeHeader(data.first<GUD_TUNNEL_HDR_SIZE>(), receiver_, h) != Error::None ||
            h.type != Type::Hello)
            return Error::None;
        synced_ = true;
    }
    while (!data.empty()) {
        if (state_ == State::Header) {
            size_t n = std::min(data.size(), raw_.size() - have_);
            std::copy_n(data.data(), n, raw_.data() + have_);
            data = data.subspan(n);
            have_ += n;
            if (have_ == raw_.size() && finishHeader() != Error::None) return error_;
            continue;
        }
        size_t n = std::min<size_t>(data.size(), left_);
        Bytes part = data.first(n);
        data = data.subspan(n);
        left_ -= static_cast<uint32_t>(n);
        if (state_ == State::Payload) {
            sink_.onPayload(part);
        } else if (std::any_of(part.begin(), part.end(), [](uint8_t b) { return b != 0; })) {
            return fail(Error::BadPadding);
        }
        if (left_ == 0) {
            left_ = state_ == State::Payload ? paddingFor(header_.length) : 0;
            if (left_ != 0) state_ = State::Padding;
            else if (finishMessage() != Error::None) return error_;
        }
    }
    return Error::None;
}

Error Parser::finishHeader() {
    have_ = 0;
    if (Error e = decodeHeader(raw_, receiver_, header_); e != Error::None) return fail(e);
    if (!sink_.onHeader(header_)) return fail(Error::Rejected);
    left_ = header_.length;
    if (left_ == 0) return finishMessage();  // 20 bytes never need padding
    state_ = State::Payload;
    return Error::None;
}

Error Parser::finishMessage() {
    state_ = State::Header;
    return sink_.onEnd(header_) ? Error::None : fail(Error::Rejected);
}

std::array<uint8_t, 8> Hello::encode() const {
    std::array<uint8_t, 8> b{};
    put16(&b[0], minVersion);
    put16(&b[2], maxVersion);
    put32(&b[4], nonce);
    return b;
}
std::optional<Hello> Hello::decode(Bytes p) {
    if (p.size() != 8) return std::nullopt;
    Hello h{get16(&p[0]), get16(&p[2]), get32(&p[4])};
    if (h.minVersion > h.maxVersion) return std::nullopt;
    return h;
}

std::array<uint8_t, 8> HelloAck::encode() const {
    std::array<uint8_t, 8> b{};
    put16(&b[0], version);
    put32(&b[4], nonce);
    return b;
}
std::optional<HelloAck> HelloAck::decode(Bytes p) {
    if (p.size() != 8 || get16(&p[2]) != 0) return std::nullopt;
    return HelloAck{get16(&p[0]), get32(&p[4])};
}

std::array<uint8_t, 2> CtrlIn::encode() const {
    std::array<uint8_t, 2> b{};
    put16(&b[0], wLength);
    return b;
}
std::optional<CtrlIn> CtrlIn::decode(Bytes p) {
    if (p.size() != 2 || get16(&p[0]) > GUD_TUNNEL_MAX_CTRL) return std::nullopt;
    return CtrlIn{get16(&p[0])};
}

std::array<uint8_t, 8> Event::encode() const {
    std::array<uint8_t, 8> b{};
    put16(&b[0], event);
    put32(&b[4], param);
    return b;
}
std::optional<Event> Event::decode(Bytes p) {
    if (p.size() != 8 || get16(&p[2]) != 0) return std::nullopt;
    return Event{get16(&p[0]), get32(&p[4])};
}

}  // namespace gud::tunnel
