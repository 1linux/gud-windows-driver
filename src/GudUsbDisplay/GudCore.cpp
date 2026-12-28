#include "GudCore.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

using std::max;
using std::min;
using std::vector;

namespace Gud
{

#pragma region Logging

static LogFunction s_LogFunction = nullptr;

void SetLogFunction(LogFunction Function)
{
    s_LogFunction = Function;
}

void Log(const char* pFormat, ...)
{
    if (!s_LogFunction)
    {
        return;
    }

    char Buffer[512];
    va_list Args;
    va_start(Args, pFormat);
    vsnprintf(Buffer, sizeof(Buffer), pFormat, Args);
    va_end(Args);
    s_LogFunction(Buffer);
}

#pragma endregion

#pragma region Pixel formats

// Largest framebuffer/transfer accepted, protects against misbehaving devices (same limit as the Linux driver)
static constexpr size_t MAX_TRANSFER = 64 * 1024 * 1024;

// Desktops smaller than this are hardly usable, so tiny displays additionally get an integer multiple of their size
static constexpr uint32_t MIN_DESKTOP_WIDTH = 640;
static constexpr uint32_t MIN_DESKTOP_HEIGHT = 480;

// Limits of the Windows desktop, not documented but measured on Windows 11 22631: modes up to 331x100 pixels in area are
// dropped silently, 100x336 is accepted. Worse, a larger mode with a side below 100 (e.g. 640x80) makes the activation
// of the whole monitor fail, so such modes must never be reported.
static constexpr uint32_t MIN_WINDOWS_SIDE = 100;
static constexpr uint32_t MIN_WINDOWS_AREA = 33600;

// Additional sizes for small displays: the smaller the desktop, the larger its content appears on the display.
static constexpr struct { uint32_t Width, Height; } SCALED_DESKTOPS[] =
{
    { 320, 200 }, { 480, 320 }, { 640, 400 }, { 800, 600 }, { 1024, 768 }, { 1280, 960 },
};

static bool IsWindowsMode(uint32_t Width, uint32_t Height)
{
    return Width >= MIN_WINDOWS_SIDE && Height >= MIN_WINDOWS_SIDE && (uint64_t) Width * Height >= MIN_WINDOWS_AREA;
}
static constexpr uint32_t MAX_SCALED_EXTENT = 4096;

uint32_t BitsPerPixel(uint8_t Format)
{
    switch (Format)
    {
    case FORMAT_R1:       return 1;
    case FORMAT_XRGB1111: return 4;
    case FORMAT_R8:
    case FORMAT_RGB332:   return 8;
    case FORMAT_RGB565:   return 16;
    case FORMAT_RGB888:   return 24;
    case FORMAT_XRGB8888:
    case FORMAT_ARGB8888: return 32;
    default:              return 0;
    }
}

size_t Pitch(uint8_t Format, uint32_t Width)
{
    return ((size_t) Width * BitsPerPixel(Format) + 7) / 8;
}

// Same weighting as drm_fb_xrgb8888_to_gray8
static inline uint32_t Gray(const uint8_t* p)
{
    return (3u * p[2] + 6u * p[1] + p[0]) / 10;
}

// Ordered dither thresholds in the range 8..248: 0 is always off and 255 always on
static inline uint32_t Threshold(uint32_t x, uint32_t y)
{
    static const uint8_t Bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    return Bayer[y & 3][x & 3] * 16u + 8;
}

void Convert(uint8_t Format, const uint8_t* pBgrx, uint32_t Width, uint32_t Height, uint8_t* pDst)
{
    const size_t DstPitch = Pitch(Format, Width);

    for (uint32_t y = 0; y < Height; y++)
    {
        const uint8_t* s = pBgrx + (size_t) y * Width * 4;
        uint8_t* d = pDst + y * DstPitch;

        switch (Format)
        {
        case FORMAT_R1:
            memset(d, 0, DstPitch);
            for (uint32_t x = 0; x < Width; x++, s += 4)
            {
                if (Gray(s) > Threshold(x, y))
                {
                    d[x / 8] |= (uint8_t) (0x80 >> (x % 8)); // leftmost pixel in the most significant bit
                }
            }
            break;

        case FORMAT_XRGB1111:
            memset(d, 0, DstPitch);
            for (uint32_t x = 0; x < Width; x++, s += 4)
            {
                const uint32_t t = Threshold(x, y);
                const uint8_t Pixel = (uint8_t) ((s[2] > t ? 4 : 0) | (s[1] > t ? 2 : 0) | (s[0] > t ? 1 : 0));
                d[x / 2] |= (uint8_t) (x % 2 ? Pixel : Pixel << 4);
            }
            break;

        case FORMAT_R8:
            for (uint32_t x = 0; x < Width; x++, s += 4)
            {
                *d++ = (uint8_t) Gray(s);
            }
            break;

        case FORMAT_RGB332:
            for (uint32_t x = 0; x < Width; x++, s += 4)
            {
                *d++ = (uint8_t) ((s[2] & 0xe0) | ((s[1] & 0xe0) >> 3) | (s[0] >> 6));
            }
            break;

        case FORMAT_RGB565:
            for (uint32_t x = 0; x < Width; x++, s += 4)
            {
                const uint16_t Pixel = (uint16_t) (((s[2] & 0xf8) << 8) | ((s[1] & 0xfc) << 3) | (s[0] >> 3));
                *d++ = (uint8_t) Pixel;
                *d++ = (uint8_t) (Pixel >> 8);
            }
            break;

        case FORMAT_RGB888:
            for (uint32_t x = 0; x < Width; x++, s += 4)
            {
                *d++ = s[0];
                *d++ = s[1];
                *d++ = s[2];
            }
            break;

        case FORMAT_XRGB8888:
        case FORMAT_ARGB8888:
            for (uint32_t x = 0; x < Width; x++, s += 4)
            {
                *d++ = s[0];
                *d++ = s[1];
                *d++ = s[2];
                *d++ = 0xff;
            }
            break;
        }
    }
}

void Scale(const uint8_t* pSrc, size_t SrcPitch, uint32_t SrcWidth, uint32_t SrcHeight,
           uint8_t* pDst, uint32_t DstWidth, uint32_t DstHeight)
{
    if (SrcWidth == DstWidth && SrcHeight == DstHeight)
    {
        for (uint32_t y = 0; y < SrcHeight; y++)
        {
            memcpy(pDst + (size_t) y * DstWidth * 4, pSrc + y * SrcPitch, (size_t) DstWidth * 4);
        }
        return;
    }

    for (uint32_t y = 0; y < DstHeight; y++)
    {
        const uint32_t sy0 = (uint32_t) ((uint64_t) y * SrcHeight / DstHeight);
        const uint32_t sy1 = max(sy0 + 1, (uint32_t) ((uint64_t) (y + 1) * SrcHeight / DstHeight));

        for (uint32_t x = 0; x < DstWidth; x++)
        {
            const uint32_t sx0 = (uint32_t) ((uint64_t) x * SrcWidth / DstWidth);
            const uint32_t sx1 = max(sx0 + 1, (uint32_t) ((uint64_t) (x + 1) * SrcWidth / DstWidth));
            uint64_t b = 0, g = 0, r = 0;

            for (uint32_t sy = sy0; sy < sy1; sy++)
            {
                const uint8_t* s = pSrc + sy * SrcPitch + (size_t) sx0 * 4;
                for (uint32_t sx = sx0; sx < sx1; sx++, s += 4)
                {
                    b += s[0];
                    g += s[1];
                    r += s[2];
                }
            }

            const uint64_t Count = (uint64_t) (sy1 - sy0) * (sx1 - sx0);
            *pDst++ = (uint8_t) ((b + Count / 2) / Count);
            *pDst++ = (uint8_t) ((g + Count / 2) / Count);
            *pDst++ = (uint8_t) ((r + Count / 2) / Count);
            *pDst++ = 0xff;
        }
    }
}

#pragma endregion

#pragma region LZ4

// Greedy LZ4 block compressor, format: https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md
size_t Lz4Compress(const uint8_t* pSrc, size_t Size, uint8_t* pDst)
{
    constexpr size_t MIN_MATCH = 4, LAST_LITERALS = 5, MATCH_LIMIT = 12, HASH_BITS = 14;

    vector<uint32_t> Table((size_t) 1 << HASH_BITS, 0); // position + 1
    size_t Pos = 0, Anchor = 0, Out = 0;

    auto Read32 = [&](size_t i) { uint32_t v; memcpy(&v, pSrc + i, 4); return v; };

    auto Emit = [&](size_t Literals, size_t Offset, size_t Match) -> bool
    {
        // Worst case size of this sequence must stay below the uncompressed size
        if (Out + 1 + Literals / 255 + 1 + Literals + 2 + Match / 255 + 1 >= Size)
        {
            return false;
        }

        const size_t MatchCode = Match ? Match - MIN_MATCH : 0;
        pDst[Out++] = (uint8_t) ((min<size_t>(Literals, 15) << 4) | min<size_t>(MatchCode, 15));
        auto Length = [&](size_t v)
        {
            if (v >= 15)
            {
                for (v -= 15; v >= 255; v -= 255)
                {
                    pDst[Out++] = 255;
                }
                pDst[Out++] = (uint8_t) v;
            }
        };
        Length(Literals);
        memcpy(pDst + Out, pSrc + Anchor, Literals);
        Out += Literals;
        if (Match)
        {
            pDst[Out++] = (uint8_t) Offset;
            pDst[Out++] = (uint8_t) (Offset >> 8);
            Length(MatchCode);
        }
        return true;
    };

    while (Pos + MATCH_LIMIT < Size)
    {
        const uint32_t Value = Read32(Pos);
        uint32_t& Slot = Table[(Value * 2654435761u) >> (32 - HASH_BITS)];
        const size_t Candidate = Slot;
        Slot = (uint32_t) (Pos + 1);

        if (Candidate && Pos + 1 - Candidate <= 65535 && Read32(Candidate - 1) == Value)
        {
            const size_t Ref = Candidate - 1;
            size_t Match = MIN_MATCH;
            while (Pos + Match < Size - LAST_LITERALS && pSrc[Ref + Match] == pSrc[Pos + Match])
            {
                Match++;
            }
            if (!Emit(Pos - Anchor, Pos - Ref, Match))
            {
                return 0;
            }
            Pos += Match;
            Anchor = Pos;
        }
        else
        {
            Pos += 1 + ((Pos - Anchor) >> 6); // skip faster through incompressible data
        }
    }

    return Emit(Size - Anchor, 0, 0) ? Out : 0;
}

#pragma endregion

#pragma region Modes and EDID

uint32_t RefreshRate(const DisplayMode& Mode)
{
    const uint64_t Total = (uint64_t) Mode.htotal * Mode.vtotal;
    const uint64_t Rate = Total ? ((uint64_t) Mode.clock * 1000 + Total / 2) / Total : 0;

    // Tiny panels often report placeholder timings. The rate only controls how often Windows composes the desktop.
    return (Rate >= 24 && Rate <= 240) ? (uint32_t) Rate : 60;
}

bool EdidIsValid(const vector<uint8_t>& Edid)
{
    static const uint8_t Header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    if (Edid.size() < 128 || Edid.size() % 128 || memcmp(Edid.data(), Header, sizeof(Header)))
    {
        return false;
    }

    uint8_t Sum = 0;
    for (size_t i = 0; i < 128; i++)
    {
        Sum = (uint8_t) (Sum + Edid[i]);
    }
    return Sum == 0;
}

static bool ModeFromTiming(const uint8_t* p, DisplayMode& Mode)
{
    const uint32_t Clock = p[0] | (p[1] << 8);
    const uint32_t HActive = p[2] | ((p[4] & 0xf0) << 4), HBlank = p[3] | ((p[4] & 0x0f) << 8);
    const uint32_t VActive = p[5] | ((p[7] & 0xf0) << 4), VBlank = p[6] | ((p[7] & 0x0f) << 8);
    const uint32_t HOffset = p[8] | ((p[11] & 0xc0) << 2), HSync = p[9] | ((p[11] & 0x30) << 4);
    const uint32_t VOffset = (p[10] >> 4) | ((p[11] & 0x0c) << 2), VSync = (p[10] & 0x0f) | ((p[11] & 0x03) << 4);

    if (!Clock || !HActive || !VActive || (p[17] & 0x80)) // not a timing, or interlaced
    {
        return false;
    }

    Mode = {};
    Mode.clock = Clock * 10;
    Mode.hdisplay = (uint16_t) HActive;
    Mode.hsync_start = (uint16_t) (HActive + HOffset);
    Mode.hsync_end = (uint16_t) (HActive + HOffset + HSync);
    Mode.htotal = (uint16_t) (HActive + HBlank);
    Mode.vdisplay = (uint16_t) VActive;
    Mode.vsync_start = (uint16_t) (VActive + VOffset);
    Mode.vsync_end = (uint16_t) (VActive + VOffset + VSync);
    Mode.vtotal = (uint16_t) (VActive + VBlank);
    Mode.flags = (p[17] & 0x02 ? 1u : 2u) | (p[17] & 0x04 ? 4u : 8u); // P/N HSYNC, P/N VSYNC
    return true;
}

vector<DisplayMode> ModesFromEdid(const vector<uint8_t>& Edid)
{
    vector<DisplayMode> Modes;
    if (!EdidIsValid(Edid))
    {
        return Modes;
    }

    DisplayMode Mode;
    for (size_t i = 54; i < 126; i += 18)
    {
        if (ModeFromTiming(&Edid[i], Mode))
        {
            Modes.push_back(Mode);
        }
    }

    // CTA-861 extensions carry further detailed timings
    for (size_t Block = 128; Block + 128 <= Edid.size(); Block += 128)
    {
        const size_t First = Edid[Block + 2];
        if (Edid[Block] != 0x02 || First < 4)
        {
            continue;
        }
        for (size_t i = First; i + 18 <= 127 && ModeFromTiming(&Edid[Block + i], Mode); i += 18)
        {
            Modes.push_back(Mode);
        }
    }

    if (!Modes.empty())
    {
        Modes[0].flags |= MODE_FLAG_PREFERRED;
    }

    // The established timings nearly every monitor supports
    static const DisplayMode Dmt1024 = { 65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, 2 | 8 };
    static const DisplayMode Dmt800  = { 40000, 800, 840, 968, 1056, 600, 601, 605, 628, 1 | 4 };
    static const DisplayMode Dmt640  = { 25175, 640, 656, 752, 800, 480, 490, 492, 525, 2 | 8 };
    if (Edid[36] & 0x08) { Modes.push_back(Dmt1024); }
    if (Edid[35] & 0x01) { Modes.push_back(Dmt800); }
    if (Edid[35] & 0x20) { Modes.push_back(Dmt640); }

    return Modes;
}

vector<uint8_t> BuildEdid(const std::string& Name, uint16_t ProductId, uint32_t Serial, const DesktopMode& Preferred)
{
    vector<uint8_t> Edid(128, 0);
    uint8_t* e = Edid.data();

    static const uint8_t Head[] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0x1e, 0xa4 }; // manufacturer "GUD"
    memcpy(e, Head, sizeof(Head));
    e[10] = (uint8_t) ProductId;
    e[11] = (uint8_t) (ProductId >> 8);
    memcpy(e + 12, &Serial, 4);
    e[16] = 1;          // week
    e[17] = 2026 - 1990;
    e[18] = 1;          // EDID 1.4
    e[19] = 4;
    e[20] = 0x80;       // digital input. Physical size stays 0 = unknown, so Windows applies no DPI scaling
    e[23] = 120;        // gamma 2.2
    e[24] = 0x06;       // sRGB, first timing is the native one
    static const uint8_t Srgb[] = { 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54 };
    memcpy(e + 25, Srgb, sizeof(Srgb));
    memset(e + 38, 0x01, 16); // no standard timings

    uint8_t* t = e + 54;
    const uint32_t w = min(Preferred.Width, 4095u), h = min(Preferred.Height, 4095u);
    const uint32_t HBlank = 160, VBlank = 45, HOffset = 48, HSync = 32, VOffset = 3, VSync = 5;
    const uint64_t Clock = (uint64_t) (w + HBlank) * (h + VBlank) * Preferred.Refresh / 10000;
    const uint32_t c = (uint32_t) max<uint64_t>(1, min<uint64_t>(Clock, 65535));
    t[0] = (uint8_t) c;
    t[1] = (uint8_t) (c >> 8);
    t[2] = (uint8_t) w;
    t[3] = (uint8_t) HBlank;
    t[4] = (uint8_t) ((w >> 8) << 4);
    t[5] = (uint8_t) h;
    t[6] = (uint8_t) VBlank;
    t[7] = (uint8_t) ((h >> 8) << 4);
    t[8] = (uint8_t) HOffset;
    t[9] = (uint8_t) HSync;
    t[10] = (uint8_t) ((VOffset << 4) | VSync);
    t[17] = 0x1a;       // digital separate sync

    auto Text = [&](size_t Offset, uint8_t Tag, const std::string& Value)
    {
        uint8_t* d = e + Offset;
        d[3] = Tag;
        for (size_t i = 0; i < 13; i++)
        {
            const char ch = i < Value.size() ? Value[i] : (i == Value.size() ? '\n' : ' ');
            d[5 + i] = (uint8_t) (i < Value.size() && (ch < 0x20 || ch > 0x7e) ? '?' : ch);
        }
    };
    char SerialText[16];
    snprintf(SerialText, sizeof(SerialText), "%08X", Serial);
    Text(72, 0xfc, Name.empty() ? std::string("GUD Display") : Name);
    Text(90, 0xff, SerialText);
    e[108 + 3] = 0x10;  // dummy descriptor

    uint8_t Sum = 0;
    for (size_t i = 0; i < 127; i++)
    {
        Sum = (uint8_t) (Sum + e[i]);
    }
    e[127] = (uint8_t) (0 - Sum);
    return Edid;
}

#pragma endregion

#pragma region Requests

bool Display::CheckStatus(uint8_t Request)
{
    uint8_t Status = 0xff;
    size_t Received = 0;
    if (!m_Transport.ControlIn(REQ_GET_STATUS, 0, &Status, 1, Received) || Received != 1)
    {
        Log("request 0x%02x: status not readable", Request);
        return false;
    }
    if (Status != STATUS_CODE_OK)
    {
        Log("request 0x%02x: device reports status 0x%02x", Request, Status);
        return false;
    }
    return true;
}

bool Display::Get(uint8_t Request, uint16_t Value, void* pData, size_t Size, size_t& Received)
{
    Received = 0;
    if (m_Transport.ControlIn(Request, Value, pData, Size, Received))
    {
        return true;
    }
    CheckStatus(Request); // logs the reason, also required to reset the device's error state
    return false;
}

bool Display::Set(uint8_t Request, uint16_t Value, const void* pData, size_t Size)
{
    if (!m_Transport.ControlOut(Request, Value, pData, Size))
    {
        CheckStatus(Request);
        return false;
    }
    return !(m_Descriptor.flags & DISPLAY_FLAG_STATUS_ON_SET) || CheckStatus(Request);
}

#pragma endregion

#pragma region Setup

bool Display::SelectFormat()
{
    uint8_t Formats[MAX_FORMATS] = {};
    size_t Count = 0;
    if (!Get(REQ_GET_FORMATS, 0, Formats, sizeof(Formats), Count))
    {
        return false;
    }

    // Best quality first, except that RGB565 is preferred because it halves the USB transfer time
    static const uint8_t Order[] = { FORMAT_RGB565, FORMAT_XRGB8888, FORMAT_ARGB8888, FORMAT_RGB888,
                                     FORMAT_RGB332, FORMAT_R8, FORMAT_XRGB1111, FORMAT_R1 };
    for (uint8_t Format : Order)
    {
        if (std::find(Formats, Formats + Count, Format) != Formats + Count)
        {
            m_Format = Format;
            Log("%u pixel format(s), using 0x%02x", (unsigned) Count, Format);
            return true;
        }
    }

    Log("no supported pixel format");
    return false;
}

bool Display::Probe()
{
    std::lock_guard<std::mutex> Guard(m_Lock);

    DisplayDescriptor& d = m_Descriptor;
    d = {};
    size_t Received = 0;
    if (!m_Transport.ControlIn(REQ_GET_DESCRIPTOR, 0, &d, sizeof(d), Received) || Received != sizeof(d) ||
        d.magic != DISPLAY_MAGIC)
    {
        Log("not a GUD display interface (received %u bytes)", (unsigned) Received);
        return false;
    }

    Log("GUD version %u flags 0x%x compression 0x%x max_buffer_size %u, %ux%u - %ux%u", d.version, d.flags, d.compression,
        d.max_buffer_size, d.min_width, d.min_height, d.max_width, d.max_height);

    if (d.version != 1 || !d.max_width || !d.max_height || d.min_width > d.max_width || d.min_height > d.max_height ||
        ((d.flags & DISPLAY_FLAG_FULL_UPDATE) && (d.compression & COMPRESSION_LZ4)))
    {
        Log("unsupported or invalid display descriptor");
        return false;
    }

    if (!SelectFormat())
    {
        return false;
    }

    m_MaxTransfer = d.max_buffer_size ? min<size_t>(d.max_buffer_size, MAX_TRANSFER) : MAX_TRANSFER;

    // Properties are optional. Only those known to protocol version 1 may be sent back.
    Property Properties[MAX_PROPERTIES] = {};
    m_Properties.clear();
    if (Get(REQ_GET_PROPERTIES, 0, Properties, sizeof(Properties), Received))
    {
        for (size_t i = 0; i < Received / sizeof(Property); i++)
        {
            if (Properties[i].prop == PROPERTY_ROTATION && (Properties[i].val & ROTATION_0))
            {
                m_Properties.push_back({ PROPERTY_ROTATION, ROTATION_0 });
            }
        }
    }

    ConnectorDescriptor Connectors[MAX_CONNECTORS] = {};
    if (!Get(REQ_GET_CONNECTORS, 0, Connectors, sizeof(Connectors), Received) || Received < sizeof(ConnectorDescriptor) ||
        Received % sizeof(ConnectorDescriptor))
    {
        Log("no connectors");
        return false;
    }
    m_Connectors.assign(Connectors, Connectors + Received / sizeof(ConnectorDescriptor));
    m_NeedsPolling = false;
    for (const auto& Connector : m_Connectors)
    {
        Log("connector type %u flags 0x%x", Connector.type, Connector.flags);
        m_NeedsPolling |= (Connector.flags & CONNECTOR_FLAG_POLL_STATUS) != 0;
    }
    return true;
}

bool Display::Detect(bool Force, bool& Changed)
{
    std::lock_guard<std::mutex> Guard(m_Lock);

    bool Connected = false, ChangedFlag = false;
    uint16_t Active = 0;
    int Unknown = -1;

    for (uint16_t i = 0; i < m_Connectors.size() && !Connected; i++)
    {
        if (Force)
        {
            Set(REQ_SET_CONNECTOR_FORCE_DETECT, i, nullptr, 0);
        }

        uint8_t Status = 0;
        size_t Received = 0;
        if (!Get(REQ_GET_CONNECTOR_STATUS, i, &Status, 1, Received) || Received != 1)
        {
            if (!Force)
            {
                // A poll that fails says nothing about the monitor, keep the current state
                Changed = false;
                return m_Connected;
            }
            Status = 2;
        }

        ChangedFlag = (Status & CONNECTOR_STATUS_CHANGED) != 0;
        switch (Status & CONNECTOR_STATUS_CONNECTED_MASK)
        {
        case CONNECTOR_STATUS_CONNECTED:
            Connected = true;
            Active = i;
            break;
        case CONNECTOR_STATUS_DISCONNECTED:
            break;
        default:
            Unknown = Unknown < 0 ? i : Unknown;
            break;
        }
    }

    if (!Connected && Unknown >= 0)
    {
        // The device cannot tell, so assume there is something to see
        Connected = true;
        Active = (uint16_t) Unknown;
        ChangedFlag = false;
    }

    Changed = Connected != m_Connected || (Connected && (Active != m_Connector || ChangedFlag));
    m_Connected = Connected;
    m_Connector = Active;
    return Connected;
}

bool Display::ReadMonitor(const std::string& Name, uint16_t ProductId, uint32_t Serial, MonitorDescription& Description)
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    size_t Received = 0;

    Property Properties[MAX_PROPERTIES] = {};
    m_ConnectorProperties.clear();
    if (Get(REQ_GET_CONNECTOR_PROPERTIES, m_Connector, Properties, sizeof(Properties), Received))
    {
        for (size_t i = 0; i < Received / sizeof(Property); i++)
        {
            if (Properties[i].prop >= PROPERTY_CONNECTOR_FIRST && Properties[i].prop <= PROPERTY_CONNECTOR_LAST)
            {
                m_ConnectorProperties.push_back(Properties[i]);
            }
        }
    }

    Description = {};
    Description.Edid.resize(MAX_EDID);
    if (!Get(REQ_GET_CONNECTOR_EDID, m_Connector, Description.Edid.data(), MAX_EDID, Received))
    {
        Received = 0;
    }
    Description.Edid.resize(Received);
    if (!EdidIsValid(Description.Edid))
    {
        Description.Edid.clear();
    }

    vector<DisplayMode> Modes(MAX_MODES);
    if (!Get(REQ_GET_CONNECTOR_MODES, m_Connector, Modes.data(), Modes.size() * sizeof(DisplayMode), Received) ||
        Received % sizeof(DisplayMode))
    {
        Received = 0;
    }
    Modes.resize(Received / sizeof(DisplayMode));
    if (Modes.empty())
    {
        Modes = ModesFromEdid(Description.Edid);
    }

    m_Modes.clear();
    m_PreferredMode = 0;
    for (const DisplayMode& Mode : Modes)
    {
        Log("mode %ux%u clock %u flags 0x%x", Mode.hdisplay, Mode.vdisplay, Mode.clock, Mode.flags);
        if (!Mode.hdisplay || !Mode.vdisplay || (Mode.flags & MODE_FLAG_INTERLACE) ||
            Mode.hdisplay < m_Descriptor.min_width || Mode.hdisplay > m_Descriptor.max_width ||
            Mode.vdisplay < m_Descriptor.min_height || Mode.vdisplay > m_Descriptor.max_height ||
            Pitch(m_Format, Mode.hdisplay) > m_MaxTransfer || Pitch(m_Format, Mode.hdisplay) * Mode.vdisplay > MAX_TRANSFER)
        {
            continue;
        }
        if ((Mode.flags & MODE_FLAG_PREFERRED) && !(m_Modes.size() && (m_Modes[m_PreferredMode].flags & MODE_FLAG_PREFERRED)))
        {
            m_PreferredMode = m_Modes.size();
        }
        m_Modes.push_back(Mode);
    }
    if (m_Modes.empty())
    {
        Log("no usable display mode");
        return false;
    }

    // Returns false if Windows cannot use the size
    auto Add = [&](uint32_t Width, uint32_t Height, uint32_t Refresh, bool Preferred) -> bool
    {
        if (!IsWindowsMode(Width, Height))
        {
            return false;
        }
        const DesktopMode Mode = { Width, Height, Refresh };
        auto It = std::find(Description.Modes.begin(), Description.Modes.end(), Mode);
        if (It == Description.Modes.end())
        {
            It = Description.Modes.insert(It, Mode);
        }
        if (Preferred)
        {
            Description.PreferredMode = It - Description.Modes.begin();
        }
        return true;
    };

    for (size_t i = 0; i < m_Modes.size(); i++)
    {
        const uint32_t w = m_Modes[i].hdisplay, h = m_Modes[i].vdisplay, Refresh = RefreshRate(m_Modes[i]);
        const bool Preferred = i == m_PreferredMode;
        if (!Preferred || (w >= MIN_DESKTOP_WIDTH && h >= MIN_DESKTOP_HEIGHT))
        {
            Add(w, h, Refresh, Preferred);
            continue;
        }

        // Small display: integer multiples keep the pixels aligned
        const uint32_t MaxFactor = max(1u, MAX_SCALED_EXTENT / max(w, h));
        auto AddMultiple = [&](uint32_t Width, uint32_t Height, bool IsPreferred)
        {
            const uint32_t Factor = min(MaxFactor, max((Width + w - 1) / w, (Height + h - 1) / h));
            return Add(w * Factor, h * Factor, Refresh, IsPreferred);
        };

        if (!AddMultiple(MIN_DESKTOP_WIDTH, MIN_DESKTOP_HEIGHT, true))
        {
            Add(MIN_DESKTOP_WIDTH, MIN_DESKTOP_HEIGHT, Refresh, true); // extreme aspect ratio, better distorted than dark
        }
        for (uint32_t Factor = 1; Factor <= MaxFactor && !Add(w * Factor, h * Factor, Refresh, false); Factor++)
        {
        }
        for (const auto& Desktop : SCALED_DESKTOPS)
        {
            AddMultiple(Desktop.Width, Desktop.Height, false);
        }
    }

    if (Description.Edid.empty())
    {
        Description.Edid = BuildEdid(Name, ProductId, Serial, Description.Modes[Description.PreferredMode]);
    }

    m_Enabled = false;
    m_HasImage = false;
    m_SentValid = false;
    return true;
}

#pragma endregion

#pragma region Output

const DisplayMode& Display::ModeForDesktop(uint32_t Width, uint32_t Height) const
{
    const DisplayMode& Preferred = m_Modes[m_PreferredMode];
    if (Preferred.hdisplay == Width && Preferred.vdisplay == Height)
    {
        return Preferred;
    }
    for (const DisplayMode& Mode : m_Modes)
    {
        if (Mode.hdisplay == Width && Mode.vdisplay == Height)
        {
            return Mode;
        }
    }
    return Preferred; // the image is scaled
}

bool Display::SetMode(const DisplayMode& Mode)
{
    vector<uint8_t> State(sizeof(StateHeader));
    StateHeader Header = {};
    Header.mode = Mode;
    Header.mode.flags &= MODE_FLAG_USER_MASK;
    Header.format = m_Format;
    Header.connector = (uint8_t) m_Connector;
    memcpy(State.data(), &Header, sizeof(Header));
    for (const auto* pList : { &m_ConnectorProperties, &m_Properties })
    {
        for (const Property& p : *pList)
        {
            const uint8_t* pBytes = reinterpret_cast<const uint8_t*>(&p);
            State.insert(State.end(), pBytes, pBytes + sizeof(p));
        }
    }

    const uint8_t On = 1;
    m_SentValid = false;
    m_Enabled = Set(REQ_SET_STATE_CHECK, 0, State.data(), State.size()) &&
                Set(REQ_SET_CONTROLLER_ENABLE, 0, &On, 1) &&
                Set(REQ_SET_STATE_COMMIT, 0, nullptr, 0) &&
                Set(REQ_SET_DISPLAY_ENABLE, 0, &On, 1);
    m_CurrentMode = Mode;
    Log("mode set %ux%u format 0x%02x connector %u: %s", Mode.hdisplay, Mode.vdisplay, m_Format, m_Connector,
        m_Enabled ? "ok" : "FAILED");
    return m_Enabled;
}

bool Display::FindDamage(Rect& r) const
{
    const uint32_t Width = m_CurrentMode.hdisplay, Height = m_CurrentMode.vdisplay;
    const size_t RowBytes = Pitch(m_Format, Width);
    size_t First = RowBytes, Last = 0;
    uint32_t Top = Height, Bottom = 0;

    for (uint32_t y = 0; y < Height; y++)
    {
        const uint8_t* a = m_Frame.data() + y * RowBytes;
        const uint8_t* b = m_Sent.data() + y * RowBytes;
        if (memcmp(a, b, RowBytes) == 0)
        {
            continue;
        }
        Top = min(Top, y);
        Bottom = y + 1;
        for (size_t i = 0; i < First; i++)
        {
            if (a[i] != b[i]) { First = i; }
        }
        for (size_t i = RowBytes; i > Last; i--)
        {
            if (a[i - 1] != b[i - 1]) { Last = i; }
        }
    }
    if (Top >= Bottom)
    {
        return false;
    }

    // Byte columns to pixels, rounded outwards. Formats below 8 bpp thereby always start on a byte boundary.
    const uint32_t Bpp = BitsPerPixel(m_Format);
    const uint32_t Unit = max(1u, Bpp / 8);
    r.y1 = Top;
    r.y2 = Bottom;
    r.x1 = (uint32_t) (First / Unit * Unit * 8 / Bpp);
    r.x2 = min(Width, (uint32_t) ((Last + Unit - 1) / Unit * Unit * 8 / Bpp));
    return true;
}

bool Display::FlushRect(const Rect& r)
{
    const size_t FramePitch = Pitch(m_Format, m_CurrentMode.hdisplay);
    const size_t RowBytes = Pitch(m_Format, r.x2 - r.x1);
    const size_t Offset = (size_t) r.x1 * BitsPerPixel(m_Format) / 8;
    const size_t Length = RowBytes * (r.y2 - r.y1);

    m_Transfer.resize(Length);
    for (uint32_t y = r.y1; y < r.y2; y++)
    {
        memcpy(m_Transfer.data() + (y - r.y1) * RowBytes, m_Frame.data() + y * FramePitch + Offset, RowBytes);
    }

    SetBuffer Request = { r.x1, r.y1, r.x2 - r.x1, r.y2 - r.y1, (uint32_t) Length, 0, 0 };
    const vector<uint8_t>* pPayload = &m_Transfer;
    size_t PayloadLength = Length;

    if (m_Descriptor.compression & COMPRESSION_LZ4)
    {
        m_Compressed.resize(Length);
        if (const size_t Compressed = Lz4Compress(m_Transfer.data(), Length, m_Compressed.data()))
        {
            Request.compression = COMPRESSION_LZ4;
            Request.compressed_length = (uint32_t) Compressed;
            pPayload = &m_Compressed;
            PayloadLength = Compressed;
        }
    }

    if (!(m_Descriptor.flags & DISPLAY_FLAG_FULL_UPDATE) || m_BulkFailed)
    {
        if (!Set(REQ_SET_BUFFER, 0, &Request, sizeof(Request)))
        {
            return false;
        }
    }

    m_BulkFailed = !m_Transport.BulkOut(pPayload->data(), PayloadLength);
    return !m_BulkFailed;
}

bool Display::Flush()
{
    Rect Damage = { 0, 0, m_CurrentMode.hdisplay, m_CurrentMode.vdisplay };
    if (m_SentValid)
    {
        Rect Changed;
        if (!FindDamage(Changed))
        {
            return true;
        }
        if (!(m_Descriptor.flags & DISPLAY_FLAG_FULL_UPDATE))
        {
            Damage = Changed;
        }
    }

    const bool WasValid = m_SentValid;
    m_SentValid = false;
    const uint32_t Lines = (uint32_t) max<size_t>(1, min<size_t>(m_MaxTransfer / Pitch(m_Format, Damage.x2 - Damage.x1),
                                                                 Damage.y2 - Damage.y1));
    for (uint32_t y = Damage.y1; y < Damage.y2; y += Lines)
    {
        if (!FlushRect({ Damage.x1, y, Damage.x2, min(y + Lines, Damage.y2) }))
        {
            Log("transfer failed, rect %u,%u-%u,%u", Damage.x1, y, Damage.x2, min(y + Lines, Damage.y2));
            return false;
        }
    }
    if (!WasValid)
    {
        Log("first complete image transferred");
    }

    m_Sent = m_Frame;
    m_SentValid = true;
    return true;
}

bool Display::Commit()
{
    if (m_Suspended)
    {
        return false;
    }
    if ((!m_Enabled || memcmp(&m_WantedMode, &m_CurrentMode, sizeof(DisplayMode)) != 0) && !SetMode(m_WantedMode))
    {
        return false;
    }
    return Flush();
}

bool Display::Present(const uint8_t* pBgrx, size_t SrcPitch, uint32_t Width, uint32_t Height)
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    if (m_Modes.empty() || !Width || !Height)
    {
        return false;
    }

    m_WantedMode = ModeForDesktop(Width, Height);
    const uint32_t w = m_WantedMode.hdisplay, h = m_WantedMode.vdisplay;
    m_Scaled.resize((size_t) w * h * 4);
    m_Frame.resize(Pitch(m_Format, w) * h);
    Scale(pBgrx, SrcPitch, Width, Height, m_Scaled.data(), w, h);
    Convert(m_Format, m_Scaled.data(), w, h, m_Frame.data());
    m_HasImage = true;
    return Commit();
}

bool Display::Retry()
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    return !m_HasImage || (m_Enabled && m_SentValid) || Commit();
}

void Display::Suspend()
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    SwitchOff();
    m_Suspended = true;
}

void Display::Resume()
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    m_Suspended = false;
    m_Enabled = false;
    m_SentValid = false;
}

void Display::Disable()
{
    std::lock_guard<std::mutex> Guard(m_Lock);
    m_HasImage = false;
    SwitchOff();
}

void Display::SwitchOff()
{
    if (m_Enabled)
    {
        const uint8_t Off = 0;
        Set(REQ_SET_DISPLAY_ENABLE, 0, &Off, 1);
        Set(REQ_SET_CONTROLLER_ENABLE, 0, &Off, 1);
        m_Enabled = false;
        m_SentValid = false;
        Log("display disabled");
    }
}

#pragma endregion

}
