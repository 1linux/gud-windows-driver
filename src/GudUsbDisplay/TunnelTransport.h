#pragma once

// GUD through one bulk pipe per direction, as spoken by the Android app (gud-android, docs/PROTOCOL.md).
// Has no WDF dependency so that it can be tested against a simulated device (see ..\GudTest).

#include "GudCore.h"
#include "tunnel.hpp"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace Gud
{
    /// The bulk OUT pipe. The data of the other direction is passed to TunnelTransport::Receive.
    class IPipe
    {
    public:
        virtual ~IPipe() = default;
        /// Sends one message. False if it was not taken completely.
        virtual bool Write(const void* pData, size_t Size) = 0;
    };

    enum class HelloResult
    {
        Ok,
        NobodyListens,  // the app is not running (yet), try again
        NotGud,         // something else took the message, send nothing more
    };

    class TunnelTransport : public ITransport, private gud::tunnel::Sink
    {
    public:
        explicit TunnelTransport(IPipe& Pipe) : m_Pipe(Pipe) {}

        /// Starts a session.
        HelloResult Hello(uint32_t Nonce);

        /// Tells the app that the PC is leaving.
        void Bye();

        /// Data of one USB transfer from the device. Called by the reader thread.
        void Receive(const uint8_t* pData, size_t Size);

        /// No more data will arrive. Wakes a waiting request.
        void Disconnect();

        /// False before Hello and after the app has ended the session.
        bool Connected();

        /// Called on the reader thread when the phone was turned or the session ended.
        void SetNotify(std::function<void()> Notify);

        bool ControlIn(uint8_t Request, uint16_t Value, void* pData, size_t Size, size_t& Received) override;
        bool ControlOut(uint8_t Request, uint16_t Value, const void* pData, size_t Size) override;
        bool BulkOut(const void* pData, size_t Size) override;

    private:
        struct Message
        {
            gud::tunnel::Header Header;
            std::vector<uint8_t> Data;
        };

        bool onHeader(const gud::tunnel::Header& h) override;
        void onPayload(gud::tunnel::Bytes Part) override;
        bool onEnd(const gud::tunnel::Header& h) override;

        bool Send(gud::tunnel::Header Header, const void* pData, size_t Size);
        bool Exchange(gud::tunnel::Header Header, const void* pData, size_t Size, std::vector<uint8_t>& Reply);

        IPipe& m_Pipe;

        std::mutex m_SendLock;          // one request at a time, taken before m_Lock
        std::vector<uint8_t> m_Out;
        uint16_t m_Seq = 0;

        std::mutex m_Lock;              // everything below
        std::condition_variable m_Arrived;
        std::function<void()> m_Notify;
        bool m_WantNotify = false;
        bool m_Connected = false;
        std::optional<uint32_t> m_Nonce;                    // waiting for this HELLO_ACK
        std::optional<gud::tunnel::Header> m_Waiting;       // waiting for the answer to this request
        std::optional<Message> m_Reply;
        Message m_Current;
        gud::tunnel::Parser m_Parser{ gud::tunnel::Receiver::Pc, gud::tunnel::Start::Aligned, *this };
    };
}
