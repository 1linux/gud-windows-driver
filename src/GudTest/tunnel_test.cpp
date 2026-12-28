// Tests TunnelTransport against a simulated phone. Returns the number of failed checks.

#include "../GudUsbDisplay/TunnelTransport.h"

#include "../GudPhone/PhoneId.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace Gud;
using namespace gud::tunnel;
using std::vector;

static int s_Failed = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED tunnel_test line %d: %s\n", __LINE__, #x); s_Failed++; } } while (0)

/// Answers like the Android app: GET_DESCRIPTOR with Reply, SET requests with Status.
class FakePhone : public IPipe, private Sink
{
public:
    TunnelTransport* pHost = nullptr;
    bool Listening = true, Answering = true, WrongNonce = false;
    uint8_t Status = 0;
    vector<uint8_t> Reply = { 1, 2, 3, 4 };
    vector<uint8_t> LastData, LastBulk;
    gud::tunnel::Header Last;
    int Messages = 0;

    bool Write(const void* pData, size_t Size) override
    {
        CHECK(Size % 512 != 0); // must end with a short packet
        if (!Listening) { return false; }
        CHECK(m_Parser.feed(Bytes(static_cast<const uint8_t*>(pData), Size)) == Error::None && m_Parser.idle());
        return true;
    }

    void Send(Type t, const vector<uint8_t>& Data, uint8_t Request = 0, uint16_t Seq = 0, uint8_t ReplyStatus = 0)
    {
        gud::tunnel::Header h;
        h.type = t; h.request = Request; h.seq = Seq; h.status = ReplyStatus;
        vector<uint8_t> Out;
        CHECK(serialize(Out, h, Data));
        pHost->Receive(Out.data(), Out.size());
    }

    void Turn()
    {
        const auto e = Event{ GUD_TUNNEL_EVENT_ORIENTATION, 0 }.encode();
        Send(Type::Event, { e.begin(), e.end() });
    }

private:
    bool onHeader(const gud::tunnel::Header& h) override { Last = h; LastData.clear(); return true; }
    void onPayload(Bytes p) override { LastData.insert(LastData.end(), p.begin(), p.end()); }
    bool onEnd(const gud::tunnel::Header& h) override
    {
        Messages++;
        if (h.type == Type::Bulk) { LastBulk = LastData; }
        if (!Answering) { return true; }
        if (h.type == Type::Hello)
        {
            const auto Ack = HelloAck{ GUD_TUNNEL_VERSION, Hello::decode(LastData)->nonce + (WrongNonce ? 1u : 0u) }.encode();
            Send(Type::HelloAck, { Ack.begin(), Ack.end() });
        }
        if (h.type == Type::CtrlIn) { Send(Type::CtrlResp, Status ? vector<uint8_t>() : Reply, h.request, h.seq, Status); }
        if (h.type == Type::CtrlOut) { Send(Type::CtrlResp, {}, h.request, h.seq, Status); }
        return true;
    }

    Parser m_Parser{ Receiver::App, Start::AwaitHello, *this };
};

struct Rig
{
    FakePhone Phone;
    TunnelTransport Host{ Phone };
    int Notified = 0;
    Rig() { Phone.pHost = &Host; Host.SetNotify([this] { Notified++; }); }
};

int TestTunnel()
{
    uint8_t Buffer[16];
    size_t Got;

    { // Requests, status, bulk with and without padding
        Rig r;
        CHECK(!r.Host.ControlIn(1, 0, Buffer, 4, Got) && !r.Host.BulkOut(Buffer, 4) && r.Phone.Messages == 0);
        CHECK(r.Host.Hello(42) == HelloResult::Ok && r.Host.Connected());
        CHECK(r.Host.ControlIn(1, 7, Buffer, 4, Got) && Got == 4 && !memcmp(Buffer, r.Phone.Reply.data(), 4) && r.Phone.Last.value == 7);
        CHECK(!r.Host.ControlIn(1, 0, Buffer, 2, Got) && Got == 0); // longer than asked for
        CHECK(r.Host.ControlOut(0x60, 0, "abc", 3) && r.Phone.LastData == vector<uint8_t>({ 'a', 'b', 'c' }));
        r.Phone.Status = 3;
        CHECK(!r.Host.ControlOut(0x60, 0, nullptr, 0) && !r.Host.ControlIn(1, 0, Buffer, 4, Got) && r.Host.Connected());
        for (size_t Size : { 1, 491, 492, 493, 512, 1004, 100000 })
        {
            const vector<uint8_t> Data(Size, 0x5a);
            CHECK(r.Host.BulkOut(Data.data(), Size) && r.Phone.LastBulk == Data);
        }
        CHECK(r.Notified == 0);
        r.Phone.Turn();
        CHECK(r.Notified == 1 && r.Host.Connected());
        r.Host.Bye();
        CHECK(!r.Host.Connected() && r.Phone.Last.type == Type::Bye && r.Notified == 1);
        CHECK(r.Host.Hello(43) == HelloResult::Ok); // a new session is possible
        r.Phone.Send(Type::Bye, {});
        CHECK(!r.Host.Connected() && r.Notified == 2);
    }
    { // Nobody there, somebody else there, leftovers of an earlier session
        Rig r;
        r.Phone.Listening = false;
        CHECK(r.Host.Hello(1) == HelloResult::NobodyListens);
        r.Phone.Listening = true;
        r.Phone.WrongNonce = true;
        CHECK(r.Host.Hello(2) == HelloResult::NotGud && !r.Host.Connected());
        r.Phone.WrongNonce = false;
        r.Phone.Send(Type::CtrlResp, { 9 }, 1, 0);
        r.Phone.Turn();
        const uint8_t Junk[30] = { 1 };
        r.Host.Receive(Junk, sizeof(Junk));
        CHECK(r.Notified == 0 && r.Host.Hello(3) == HelloResult::Ok);
        r.Phone.Send(Type::CtrlResp, { 9 }, 1, 999); // answer nobody asked for
        CHECK(r.Host.ControlIn(1, 0, Buffer, 4, Got) && Got == 4 && Buffer[0] == 1);
        r.Host.Receive(Junk, sizeof(Junk));
        CHECK(!r.Host.Connected() && r.Notified == 1);
    }
    { // Unplugging wakes a waiting request
        Rig r;
        CHECK(r.Host.Hello(1) == HelloResult::Ok);
        r.Phone.Answering = false;
        std::thread Unplug([&] { std::this_thread::sleep_for(std::chrono::milliseconds(100)); r.Host.Disconnect(); });
        const auto Begin = std::chrono::steady_clock::now();
        CHECK(!r.Host.ControlIn(1, 0, Buffer, 4, Got));
        CHECK(std::chrono::steady_clock::now() - Begin < std::chrono::seconds(2));
        Unplug.join();
        CHECK(r.Notified == 1);
    }
    { // Which device is which phone
        using namespace GudPhone;
        CHECK(Serial(L"USB\\VID_05F9&PID_0422\\a1b2c3d4") == L"A1B2C3D4");
        CHECK(Serial(L"USB\\VID_05F9&PID_0422\\6&12BE366A&0&2").empty() && Serial(L"USB\\VID_05F9&PID_0422&MI_01\\X").empty() && Serial(L"PCI\\X\\Y").empty() && Serial(L"").empty());
        CHECK(IsFunction(L"USB\\VID_05F9&PID_0426&MI_01\\6&1") && !IsFunction(L"USB\\VID_05F9&PID_0422\\A1B2C3D4"));
        CHECK(IsAccessory(L"USB\\VID_18D1&PID_2D01\\A1B2C3D4") && IsAccessory(L"usb\\vid_18d1&pid_2d00\\X") && !IsAccessory(L"USB\\VID_18D1&PID_4EE7\\X"));
        CHECK(MayAssign(L"USB\\VID_05F9&PID_0426&MI_00\\6&1") && !MayAssign(L"USB\\VID_18D1&PID_2D00\\X") && !MayAssign(L"PCI\\X\\Y") && !MayAssign(L"USB\\VID_1\\\"X"));
        vector<Candidate> List;
        Add(List, { L"", L"A", L"Phone", L"files" });
        CHECK(List.size() == 1 && List[0].Path.empty());
        Add(List, { L"debug", L"A", L"Phone", L"" });
        Add(List, { L"", L"B", L"Other", L"files2" });
        CHECK(List.size() == 2 && List[0].Path == L"debug" && List[0].FilesId == L"files" && List[1].Path.empty());
    }
    return s_Failed;
}
