// Tests GudCore against a simulated GUD device. Build: build_test.cmd, exit code = number of failed checks.

#include "../GudUsbDisplay/GudCore.h"

#include <cstdio>
#include <cstring>

using namespace Gud;
using std::vector;

static int s_Failed = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); s_Failed++; } } while (0)

static bool Lz4Decompress(const vector<uint8_t>& in, size_t Length, vector<uint8_t>& out)
{
    out.clear();
    size_t i = 0;
    auto Len = [&](size_t v) { if (v == 15) { uint8_t b; do { b = in.at(i++); v += b; } while (b == 255); } return v; };
    while (i < Length)
    {
        const uint8_t Token = in.at(i++);
        const size_t Literals = Len(Token >> 4);
        if (i + Literals > Length) { return false; }
        out.insert(out.end(), in.begin() + i, in.begin() + i + Literals);
        i += Literals;
        if (i == Length) { return true; }
        const size_t Offset = in.at(i) | (in.at(i + 1) << 8);
        i += 2;
        const size_t Match = Len(Token & 15) + 4;
        if (!Offset || Offset > out.size()) { return false; }
        for (size_t n = 0; n < Match; n++) { out.push_back(out[out.size() - Offset]); }
    }
    return false; // must end with literals
}

/// Behaves like a GUD gadget and keeps a framebuffer in wire format.
class FakeDevice : public ITransport
{
public:
    DisplayDescriptor Desc = { DISPLAY_MAGIC, 1, 0, 0, 0, 72, 72, 40, 40 };
    vector<uint8_t> Formats = { FORMAT_R1 };
    vector<DisplayMode> Modes = { Mode(72, 40, MODE_FLAG_PREFERRED) };
    vector<ConnectorDescriptor> Connectors = { { 0, 0 } };
    vector<Property> ConnectorProps, Props;
    vector<uint8_t> Edid;
    uint8_t ConnectorStatus = CONNECTOR_STATUS_CONNECTED;

    bool FailBulk = false;
    int StatusReads = 0, SetBuffers = 0, Bulks = 0, Commits = 0;
    bool Controller = false, On = false;
    vector<uint8_t> State, Fb;
    SetBuffer Last = {};
    uint32_t W = 0, H = 0;
    uint8_t Format = 0;

    static DisplayMode Mode(uint16_t w, uint16_t h, uint32_t Flags = 0)
    {
        const uint32_t ht = w + 10u, vt = h + 10u;
        return { ht * vt * 60 / 1000 + 1, w, (uint16_t) (w + 2), (uint16_t) (w + 4), (uint16_t) ht, h, (uint16_t) (h + 2), (uint16_t) (h + 4), (uint16_t) vt, Flags };
    }

    template <class T> bool Reply(const vector<T>& v, void* p, size_t Size, size_t& Got)
    {
        Got = std::min(Size, v.size() * sizeof(T));
        if (Got) { memcpy(p, v.data(), Got); }
        return true;
    }

    bool ControlIn(uint8_t r, uint16_t Value, void* p, size_t Size, size_t& Got) override
    {
        Got = 0;
        switch (r)
        {
        case REQ_GET_STATUS:               StatusReads++; return Reply(vector<uint8_t>{ 0 }, p, Size, Got);
        case REQ_GET_DESCRIPTOR:           return Reply(vector<DisplayDescriptor>{ Desc }, p, Size, Got);
        case REQ_GET_FORMATS:              return Reply(Formats, p, Size, Got);
        case REQ_GET_PROPERTIES:           return Reply(Props, p, Size, Got);
        case REQ_GET_CONNECTORS:           return Reply(Connectors, p, Size, Got);
        case REQ_GET_CONNECTOR_PROPERTIES: return Reply(ConnectorProps, p, Size, Got);
        case REQ_GET_CONNECTOR_STATUS:     return Reply(vector<uint8_t>{ (uint8_t) (Value == Connectors.size() - 1 ? ConnectorStatus : 0) }, p, Size, Got);
        case REQ_GET_CONNECTOR_MODES:      return Reply(Modes, p, Size, Got);
        case REQ_GET_CONNECTOR_EDID:       return Reply(Edid, p, Size, Got);
        }
        return false;
    }

    bool ControlOut(uint8_t r, uint16_t, const void* p, size_t Size) override
    {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        switch (r)
        {
        case REQ_SET_CONNECTOR_FORCE_DETECT: return true;
        case REQ_SET_STATE_CHECK:            State.assign(b, b + Size); return true;
        case REQ_SET_CONTROLLER_ENABLE:      Controller = *b != 0; return true;
        case REQ_SET_DISPLAY_ENABLE:         On = *b != 0; return true;
        case REQ_SET_STATE_COMMIT:
        {
            StateHeader h;
            memcpy(&h, State.data(), sizeof(h));
            W = h.mode.hdisplay; H = h.mode.vdisplay; Format = h.format;
            Fb.assign(Pitch(Format, W) * H, 0x55);
            Last = { 0, 0, W, H, (uint32_t) Fb.size(), 0, 0 };
            Commits++;
            return Controller;
        }
        case REQ_SET_BUFFER:
            SetBuffers++;
            CHECK(Size == sizeof(Last));
            memcpy(&Last, p, sizeof(Last));
            CHECK(Last.x + Last.width <= W && Last.y + Last.height <= H && Last.width && Last.height);
            CHECK(Last.length == Pitch(Format, Last.width) * Last.height);
            CHECK(!Desc.max_buffer_size || Last.length <= Desc.max_buffer_size);
            return true;
        }
        return false;
    }

    bool BulkOut(const void* p, size_t Size) override
    {
        if (FailBulk) { return false; }
        Bulks++;
        CHECK(On && Controller);
        const uint8_t* b = static_cast<const uint8_t*>(p);
        vector<uint8_t> Data(b, b + Size);
        if (Last.compression)
        {
            vector<uint8_t> Raw;
            CHECK(Size == Last.compressed_length && Lz4Decompress(Data, Size, Raw));
            Data = Raw;
        }
        CHECK(Data.size() == Last.length);
        const size_t Row = Pitch(Format, Last.width), Offset = (size_t) Last.x * BitsPerPixel(Format) / 8;
        CHECK((Last.x * BitsPerPixel(Format)) % 8 == 0);
        for (uint32_t y = 0; y < Last.height; y++)
        {
            memcpy(&Fb[(Last.y + y) * Pitch(Format, W) + Offset], &Data[y * Row], Row);
        }
        return true;
    }
};

static vector<uint8_t> Image(uint32_t w, uint32_t h, uint32_t Seed)
{
    vector<uint8_t> v((size_t) w * h * 4);
    for (size_t i = 0; i < v.size(); i++)
    {
        Seed = Seed * 1664525 + 1013904223;
        v[i] = (uint8_t) (i % 512 < 256 ? Seed >> 24 : 40); // half noise, half flat
    }
    return v;
}

static vector<uint8_t> Expected(const vector<uint8_t>& Img, uint32_t w, uint32_t h, uint8_t Format)
{
    vector<uint8_t> v(Pitch(Format, w) * h);
    Convert(Format, Img.data(), w, h, v.data());
    return v;
}

static bool Start(Display& d, MonitorDescription& m)
{
    bool Changed;
    return d.Probe() && d.Detect(true, Changed) && Changed && d.ReadMonitor("Test", 0x614d, 42, m);
}

static void TestThumby()
{
    FakeDevice f;
    f.Desc.flags = DISPLAY_FLAG_STATUS_ON_SET;
    f.Props = { { PROPERTY_ROTATION, 0x3f }, { 999, 1 } };
    f.ConnectorProps = { { 12, 80 }, { 777, 1 } };
    Display d(f);
    MonitorDescription m;
    CHECK(Start(d, m));
    CHECK(m.Modes.size() == 8); // multiples only, Windows does not accept 72x40
    for (const auto& Mode : m.Modes) { CHECK(Mode.Width % 72 == 0 && Mode.Height == Mode.Width / 72 * 40); }
    CHECK((m.Modes[1] == DesktopMode{ 288, 160, 60 }));
    CHECK((m.Modes[2] == DesktopMode{ 360, 200, 60 }));
    CHECK((m.Modes[m.PreferredMode] == DesktopMode{ 864, 480, 60 }));
    CHECK(EdidIsValid(m.Edid) && m.Edid.size() == 128);
    const auto e = ModesFromEdid(m.Edid);
    CHECK(e.size() == 1 && e[0].hdisplay == 864 && e[0].vdisplay == 480 && RefreshRate(e[0]) == 60);

    // 1:1, orientation and bit order: only the pixel at (9,2) is white
    vector<uint8_t> Img(72 * 40 * 4, 0);
    memset(&Img[(2 * 72 + 9) * 4], 0xff, 4);
    CHECK(d.Present(Img.data(), 72 * 4, 72, 40));
    CHECK(f.Fb.size() == 360 && f.Fb[2 * 9 + 1] == 0x40);
    size_t Set = 0;
    for (uint8_t b : f.Fb) { Set += b != 0; }
    CHECK(Set == 1);
    CHECK(f.StatusReads > 0 && f.Commits == 1);

    // State: header, backlight and rotation, unknown properties filtered, internal PREFERRED flag removed
    CHECK(f.State.size() == sizeof(StateHeader) + 2 * sizeof(Property));
    StateHeader h;
    memcpy(&h, f.State.data(), sizeof(h));
    CHECK(h.format == FORMAT_R1 && h.connector == 0 && !(h.mode.flags & MODE_FLAG_PREFERRED));

    // Unchanged image: no traffic. One changed pixel: one byte.
    int Bulks = f.Bulks;
    CHECK(d.Present(Img.data(), 72 * 4, 72, 40) && f.Bulks == Bulks);
    memset(&Img[(5 * 72 + 70) * 4], 0xff, 4);
    CHECK(d.Present(Img.data(), 72 * 4, 72, 40) && f.Bulks == Bulks + 1);
    CHECK(f.Last.x == 64 && f.Last.y == 5 && f.Last.width == 8 && f.Last.height == 1 && f.Last.length == 1);

    // Scaled desktop: left half white
    vector<uint8_t> Big(864 * 480 * 4, 0);
    for (size_t y = 0; y < 480; y++) { memset(&Big[y * 864 * 4], 0xff, 432 * 4); }
    CHECK(d.Present(Big.data(), 864 * 4, 864, 480));
    CHECK(f.Commits == 1);
    for (int y = 0; y < 40; y++)
    {
        static const uint8_t Row[9] = { 0xff, 0xff, 0xff, 0xff, 0xf0, 0, 0, 0, 0 };
        CHECK(memcmp(&f.Fb[y * 9], Row, 9) == 0);
    }

    // Failed transfer is repeated with the complete image
    f.FailBulk = true;
    CHECK(!d.Present(Img.data(), 72 * 4, 72, 40));
    CHECK(!d.Retry());
    f.FailBulk = false;
    CHECK(d.Retry() && f.Fb == Expected(Img, 72, 40, FORMAT_R1));
    Bulks = f.Bulks;
    CHECK(d.Retry() && f.Bulks == Bulks);

    // Sleep/resume restores mode and image, no output while suspended
    d.Suspend();
    CHECK(!f.On && !f.Controller && !d.Retry());
    f.Fb.clear();
    d.Resume();
    CHECK(d.Retry() && f.On && f.Fb == Expected(Img, 72, 40, FORMAT_R1));

    d.Disable();
    CHECK(!f.On && d.Retry() && !f.On);
}

// Whatever the panel size, Windows must only see modes it can activate (see MIN_WINDOWS_SIDE)
static void TestSmallPanels()
{
    static const uint16_t Sizes[][2] = { { 640, 80 }, { 80, 640 }, { 128, 64 }, { 240, 135 }, { 320, 240 }, { 64, 32 }, { 1000, 16 }, { 4000, 8 }, { 8, 8 }, { 1, 1 }, { 1920, 60 } };
    for (const auto& s : Sizes)
    {
        FakeDevice f;
        f.Desc.min_width = f.Desc.min_height = 1;
        f.Desc.max_width = f.Desc.max_height = 4096;
        f.Modes = { FakeDevice::Mode(s[0], s[1], MODE_FLAG_PREFERRED), FakeDevice::Mode(640, 80) };
        Display d(f);
        MonitorDescription m;
        CHECK(Start(d, m) && !m.Modes.empty() && m.PreferredMode < m.Modes.size());
        for (const auto& Mode : m.Modes)
        {
            CHECK(Mode.Width >= 100 && Mode.Height >= 100 && Mode.Width * Mode.Height >= 33600 && Mode.Width <= 4096 && Mode.Height <= 4096);
            auto Img = Image(Mode.Width, Mode.Height, 5);
            CHECK(d.Present(Img.data(), Mode.Width * 4, Mode.Width, Mode.Height) && f.W == s[0] && f.H == s[1]);
        }
    }
}

static void TestFormat(uint8_t Format, uint32_t Flags, uint8_t Compression, uint32_t MaxBuffer)
{
    FakeDevice f;
    f.Desc = { DISPLAY_MAGIC, 1, Flags, Compression, MaxBuffer, 1, 4096, 1, 4096 };
    f.Formats = { Format };
    f.Modes = { FakeDevice::Mode(641, 481, MODE_FLAG_PREFERRED), FakeDevice::Mode(1024, 600) };
    Display d(f);
    MonitorDescription m;
    CHECK(Start(d, m));
    CHECK(m.Modes.size() == 2);

    auto Img = Image(641, 481, 1);
    CHECK(d.Present(Img.data(), 641 * 4, 641, 481) && f.Fb == Expected(Img, 641, 481, Format));
    for (uint32_t i = 0; i < 40; i++)
    {
        const uint32_t x = (i * 97) % 600, y = (i * 53) % 400;
        for (uint32_t yy = y; yy < y + 1 + i; yy++) { memset(&Img[(yy * 641 + x) * 4], i * 6, 4 * (1 + i)); }
        CHECK(d.Present(Img.data(), 641 * 4, 641, 481) && f.Fb == Expected(Img, 641, 481, Format));
    }
    if (Flags & DISPLAY_FLAG_FULL_UPDATE)
    {
        CHECK(f.SetBuffers == 0);
        f.FailBulk = true;
        Img[0] ^= 0xff; Img[1] ^= 0xff; Img[2] ^= 0xff;
        CHECK(!d.Present(Img.data(), 641 * 4, 641, 481));
        f.FailBulk = false;
        CHECK(d.Retry() && f.SetBuffers == 1 && f.Fb == Expected(Img, 641, 481, Format));
    }

    auto Other = Image(1024, 600, 2);
    CHECK(d.Present(Other.data(), 1024 * 4, 1024, 600) && f.W == 1024 && f.Fb == Expected(Other, 1024, 600, Format));
}

static void TestConversion()
{
    const uint8_t Px[] = { 0x10, 0x80, 0xff, 0 }; // B G R
    uint8_t o[4];
    Convert(FORMAT_RGB565, Px, 1, 1, o);   CHECK((o[0] | o[1] << 8) == ((0x1f << 11) | (0x20 << 5) | 0x02));
    Convert(FORMAT_RGB332, Px, 1, 1, o);   CHECK(o[0] == 0xf0);
    Convert(FORMAT_RGB888, Px, 1, 1, o);   CHECK(o[0] == 0x10 && o[1] == 0x80 && o[2] == 0xff);
    Convert(FORMAT_R8, Px, 1, 1, o);       CHECK(o[0] == (3 * 255 + 6 * 128 + 16) / 10);
    const uint8_t Two[] = { 0, 0, 255, 0, 255, 0, 0, 0 }; // red, blue
    Convert(FORMAT_XRGB1111, Two, 2, 1, o); CHECK(o[0] == 0x41);
}

static void TestLz4()
{
    for (size_t Size : { 1, 5, 12, 13, 14, 64, 1000, 70000, 300000 })
    {
        for (int Kind = 0; Kind < 3; Kind++)
        {
            vector<uint8_t> In(Size), Out(Size), Back;
            uint32_t s = 7;
            for (size_t i = 0; i < Size; i++)
            {
                s = s * 1664525 + 1013904223;
                In[i] = Kind == 0 ? 0 : Kind == 1 ? (uint8_t) (s >> 24) : (uint8_t) ((i / 37) * (s >> 31));
            }
            const size_t n = Lz4Compress(In.data(), Size, Out.data());
            CHECK(n < Size);
            if (n) { CHECK(Lz4Decompress(Out, n, Back) && Back == In); }
            if (Kind == 0 && Size >= 64) { CHECK(n > 0); }
            if (Kind == 1) { CHECK(n == 0); }
        }
    }
}

static void TestDetection()
{
    // Not GUD, wrong version
    { FakeDevice f; f.Desc.magic = 1; Display d(f); CHECK(!d.Probe()); }
    { FakeDevice f; f.Desc.version = 2; Display d(f); CHECK(!d.Probe()); }

    // Second connector connected, hotplug, EDID passed through and used for the modes
    FakeDevice f;
    f.Desc.min_width = f.Desc.min_height = 1;
    f.Desc.max_width = f.Desc.max_height = 2000;
    f.Connectors = { { 1, 0 }, { 7, CONNECTOR_FLAG_POLL_STATUS } };
    f.Edid = BuildEdid("Real", 1, 2, { 1280, 720, 60 });
    f.Modes.clear();
    f.Formats = { FORMAT_R8, FORMAT_XRGB8888, FORMAT_RGB565 };
    Display d(f);
    MonitorDescription m;
    CHECK(Start(d, m) && d.NeedsPolling());
    CHECK(m.Edid == f.Edid && m.Modes.size() == 1 && m.Modes[0].Width == 1280 && m.Modes[0].Refresh == 60);
    auto Img = Image(1280, 720, 3);
    CHECK(d.Present(Img.data(), 1280 * 4, 1280, 720) && f.Format == FORMAT_RGB565 && f.State[25] == 1);

    bool Changed;
    CHECK(d.Detect(false, Changed) && !Changed);
    f.ConnectorStatus = CONNECTOR_STATUS_CONNECTED | CONNECTOR_STATUS_CHANGED;
    CHECK(d.Detect(false, Changed) && Changed);
    f.ConnectorStatus = CONNECTOR_STATUS_DISCONNECTED;
    CHECK(!d.Detect(false, Changed) && Changed);
    CHECK(!d.Detect(false, Changed) && !Changed);
}

int main()
{
    TestConversion();
    TestLz4();
    TestThumby();
    TestSmallPanels();
    TestDetection();
    for (uint8_t Format : { FORMAT_R1, FORMAT_R8, FORMAT_XRGB1111, FORMAT_RGB332, FORMAT_RGB565, FORMAT_RGB888, FORMAT_XRGB8888, FORMAT_ARGB8888 })
    {
        TestFormat(Format, 0, 0, 0);
        TestFormat(Format, DISPLAY_FLAG_STATUS_ON_SET, COMPRESSION_LZ4, 10000);
        TestFormat(Format, DISPLAY_FLAG_FULL_UPDATE, 0, 0);
    }
    printf(s_Failed ? "%d check(s) FAILED\n" : "all tests passed\n", s_Failed);
    return s_Failed;
}
