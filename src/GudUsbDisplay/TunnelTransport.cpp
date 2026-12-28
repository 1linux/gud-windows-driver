#include "TunnelTransport.h"

#include <algorithm>
#include <chrono>
#include <cstring>

using namespace gud::tunnel;

namespace Gud
{

static constexpr std::chrono::milliseconds HELLO_TIMEOUT{ 2000 };
static constexpr std::chrono::milliseconds CONTROL_TIMEOUT{ 5000 };

bool TunnelTransport::Send(Header Header, const void* pData, size_t Size)
{
    m_Out.clear();
    return serialize(m_Out, Header, Bytes(static_cast<const uint8_t*>(pData), Size)) && m_Pipe.Write(m_Out.data(), m_Out.size());
}

HelloResult TunnelTransport::Hello(uint32_t Nonce)
{
    std::lock_guard<std::mutex> SendGuard(m_SendLock);
    {
        std::lock_guard<std::mutex> Guard(m_Lock);
        m_Connected = false;
        m_Waiting.reset();
        m_Reply.reset();
        m_Nonce = Nonce;
        m_Parser.reset(Start::Aligned);
    }

    Header Header;
    Header.type = Type::Hello;
    Header.seq = m_Seq++;
    gud::tunnel::Hello Payload;
    Payload.nonce = Nonce;
    const auto Encoded = Payload.encode();
    const bool Sent = Send(Header, Encoded.data(), Encoded.size());

    std::unique_lock<std::mutex> Guard(m_Lock);
    if (Sent)
    {
        m_Arrived.wait_for(Guard, HELLO_TIMEOUT, [this] { return !m_Nonce; });
    }
    m_Nonce.reset();
    return m_Connected ? HelloResult::Ok : Sent ? HelloResult::NotGud : HelloResult::NobodyListens;
}

void TunnelTransport::Bye()
{
    std::lock_guard<std::mutex> SendGuard(m_SendLock);
    {
        std::lock_guard<std::mutex> Guard(m_Lock);
        if (!m_Connected)
        {
            return;
        }
        m_Connected = false;
    }
    Header Header;
    Header.type = Type::Bye;
    Header.seq = m_Seq++;
    Send(Header, nullptr, 0);
}

bool TunnelTransport::Connected()
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    return m_Connected;
}

void TunnelTransport::SetNotify(std::function<void()> Notify)
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    m_Notify = std::move(Notify);
}

void TunnelTransport::Receive(const uint8_t* pData, size_t Size)
{
    std::function<void()> Notify;
    {
        std::lock_guard<std::mutex> Guard(m_Lock);
        const bool WasConnected = m_Connected;
        m_WantNotify = false;
        const Error Result = m_Parser.feed(Bytes(pData, Size));
        if (Result != Error::None)
        {
            if (WasConnected && m_Connected)
            {
                Log("the app broke the protocol (error %d, %u bytes)", (int) Result, (unsigned) Size);
            }
            // Before HELLO_ACK this is a leftover of an earlier session. Every message is one transfer, so the next
            // one starts cleanly.
            m_Connected = false;
            m_Parser.reset(Start::Aligned);
        }
        if (WasConnected && !m_Connected)
        {
            m_WantNotify = true;
            m_Arrived.notify_all();
        }
        if (m_WantNotify)
        {
            Notify = m_Notify;
        }
    }
    if (Notify)
    {
        Notify();
    }
}

void TunnelTransport::Disconnect()
{
    std::function<void()> Notify;
    {
        std::lock_guard<std::mutex> Guard(m_Lock);
        if (m_Connected)
        {
            Notify = m_Notify;
        }
        m_Connected = false;
        m_Nonce.reset();
        m_Arrived.notify_all();
    }
    if (Notify)
    {
        Notify();
    }
}

// The three callbacks run inside Receive and hold m_Lock.

bool TunnelTransport::onHeader(const Header& h)
{
    m_Current.Header = h;
    m_Current.Data.clear();
    return true;
}

void TunnelTransport::onPayload(Bytes Part)
{
    m_Current.Data.insert(m_Current.Data.end(), Part.begin(), Part.end()); // at most GUD_TUNNEL_MAX_CTRL
}

bool TunnelTransport::onEnd(const Header& h)
{
    if (h.type == Type::HelloAck)
    {
        const auto Ack = HelloAck::decode(m_Current.Data);
        if (Ack && m_Nonce && Ack->nonce == *m_Nonce)
        {
            m_Connected = Ack->version == GUD_TUNNEL_VERSION;
            m_Nonce.reset();
            m_Arrived.notify_all();
        }
        return true;
    }
    if (!m_Connected)
    {
        return true; // leftover of an earlier session
    }
    switch (h.type)
    {
    case Type::CtrlResp:
        // An answer that came after the timeout does not match and is dropped
        if (m_Waiting && m_Waiting->seq == h.seq && m_Waiting->request == h.request)
        {
            m_Waiting.reset();
            m_Reply = std::move(m_Current);
            m_Arrived.notify_all();
        }
        return true;
    case Type::Event:
    {
        const auto Decoded = Event::decode(m_Current.Data);
        if (!Decoded)
        {
            return false;
        }
        m_WantNotify |= Decoded->event == GUD_TUNNEL_EVENT_ORIENTATION;
        return true;
    }
    case Type::Bye:
        Log("the app has ended the connection");
        m_Connected = false;
        return true;
    default:
        return false;
    }
}

bool TunnelTransport::Exchange(Header Header, const void* pData, size_t Size, std::vector<uint8_t>& Reply)
{
    std::lock_guard<std::mutex> SendGuard(m_SendLock);
    Header.seq = m_Seq++;
    {
        std::lock_guard<std::mutex> Guard(m_Lock);
        if (!m_Connected)
        {
            return false;
        }
        m_Reply.reset();
        m_Waiting = Header;
    }

    const bool Sent = Send(Header, pData, Size);

    std::unique_lock<std::mutex> Guard(m_Lock);
    if (Sent)
    {
        m_Arrived.wait_for(Guard, CONTROL_TIMEOUT, [this] { return m_Reply || !m_Connected; });
    }
    m_Waiting.reset();
    if (!m_Reply)
    {
        Log("request 0x%02x: %s", Header.request, !Sent ? "not sent" : m_Connected ? "no answer" : "connection ended");
        return false;
    }
    Reply = std::move(m_Reply->Data);
    return m_Reply->Header.status == STATUS_CODE_OK; // like a stalled request, GET_STATUS tells the reason
}

bool TunnelTransport::ControlIn(uint8_t Request, uint16_t Value, void* pData, size_t Size, size_t& Received)
{
    Received = 0;
    Header Header;
    Header.type = Type::CtrlIn;
    Header.request = Request;
    Header.value = Value;
    CtrlIn Payload;
    Payload.wLength = (uint16_t) std::min<size_t>(Size, GUD_TUNNEL_MAX_CTRL);
    const auto Encoded = Payload.encode();

    std::vector<uint8_t> Reply;
    if (!Exchange(Header, Encoded.data(), Encoded.size(), Reply) || Reply.size() > Payload.wLength)
    {
        return false;
    }
    if (!Reply.empty())
    {
        memcpy(pData, Reply.data(), Reply.size());
    }
    Received = Reply.size();
    return true;
}

bool TunnelTransport::ControlOut(uint8_t Request, uint16_t Value, const void* pData, size_t Size)
{
    if (Size > GUD_TUNNEL_MAX_CTRL)
    {
        return false;
    }
    Header Header;
    Header.type = Type::CtrlOut;
    Header.request = Request;
    Header.value = Value;
    std::vector<uint8_t> Reply;
    return Exchange(Header, pData, Size, Reply);
}

bool TunnelTransport::BulkOut(const void* pData, size_t Size)
{
    std::lock_guard<std::mutex> SendGuard(m_SendLock);
    if (!Connected())
    {
        return false;
    }
    Header Header;
    Header.type = Type::Bulk;
    Header.seq = m_Seq++;
    return Send(Header, pData, Size);
}

}
