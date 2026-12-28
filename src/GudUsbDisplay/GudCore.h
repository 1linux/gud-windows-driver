#pragma once

// Device independent part of the GUD host driver: protocol state machine, pixel conversion, mode list and EDID.
// Has no WDF/IddCx dependency so that it can be tested against a simulated device (see ..\GudTest).

#include "GudProtocol.h"

#include <mutex>
#include <string>
#include <vector>

namespace Gud
{
    /// USB access as needed by the protocol. All control requests are vendor requests to the interface.
    class ITransport
    {
    public:
        virtual ~ITransport() = default;
        virtual bool ControlIn(uint8_t Request, uint16_t Value, void* pData, size_t Size, size_t& Received) = 0;
        virtual bool ControlOut(uint8_t Request, uint16_t Value, const void* pData, size_t Size) = 0;
        virtual bool BulkOut(const void* pData, size_t Size) = 0;
    };

    typedef void (*LogFunction)(const char* pMessage);
    void SetLogFunction(LogFunction Function);
    void Log(const char* pFormat, ...);

    /// A desktop size offered to Windows.
    struct DesktopMode
    {
        uint32_t Width;
        uint32_t Height;
        uint32_t Refresh;
        bool operator==(const DesktopMode& o) const { return Width == o.Width && Height == o.Height && Refresh == o.Refresh; }
    };

    /// Everything Windows needs to know about the monitor behind the GUD device.
    struct MonitorDescription
    {
        std::vector<uint8_t> Edid;
        std::vector<DesktopMode> Modes;
        size_t PreferredMode = 0;
    };

    // --- helpers, exposed for testing ---

    uint32_t BitsPerPixel(uint8_t Format);
    size_t Pitch(uint8_t Format, uint32_t Width);
    /// Converts a tightly packed BGRX image. Formats with 1 bit per channel are dithered; pure black/white stay exact.
    void Convert(uint8_t Format, const uint8_t* pBgrx, uint32_t Width, uint32_t Height, uint8_t* pDst);
    /// Scales a BGRX image with an area average (exact copy if the sizes match).
    void Scale(const uint8_t* pSrc, size_t SrcPitch, uint32_t SrcWidth, uint32_t SrcHeight,
               uint8_t* pDst, uint32_t DstWidth, uint32_t DstHeight);
    /// LZ4 block compression. Returns 0 if the result would not be smaller than Size.
    size_t Lz4Compress(const uint8_t* pSrc, size_t Size, uint8_t* pDst);
    uint32_t RefreshRate(const DisplayMode& Mode);
    std::vector<uint8_t> BuildEdid(const std::string& Name, uint16_t ProductId, uint32_t Serial, const DesktopMode& Preferred);
    std::vector<DisplayMode> ModesFromEdid(const std::vector<uint8_t>& Edid);
    bool EdidIsValid(const std::vector<uint8_t>& Edid);

    /// One GUD display. All public methods are thread safe.
    class Display
    {
    public:
        explicit Display(ITransport& Transport) : m_Transport(Transport) {}

        /// Reads the static description. Fails if the interface does not speak GUD.
        bool Probe();

        /// True if at least one connector can change its status at runtime.
        bool NeedsPolling() const { return m_NeedsPolling; }

        /// Looks for a connected connector and makes it the active one. Changed is set if the monitor on the
        /// active connector is a different one than on the previous call.
        bool Detect(bool Force, bool& Changed);

        /// Reads modes/EDID of the active connector.
        bool ReadMonitor(const std::string& Name, uint16_t ProductId, uint32_t Serial, MonitorDescription& Description);

        /// Shows a desktop image, sets the display mode if necessary, transfers only what changed.
        bool Present(const uint8_t* pBgrx, size_t SrcPitch, uint32_t Width, uint32_t Height);

        /// Repeats the last image after a failed Present or after Invalidate. No-op if the display is up to date.
        bool Retry();

        /// Before the device loses power: switches the display off and holds back output until Resume. The image is kept.
        void Suspend();

        /// Device is powered again: the next Present/Retry performs a complete setup.
        void Resume();

        /// Switches display and controller off.
        void Disable();

    private:
        struct Rect { uint32_t x1, y1, x2, y2; };

        bool Get(uint8_t Request, uint16_t Value, void* pData, size_t Size, size_t& Received);
        bool Set(uint8_t Request, uint16_t Value, const void* pData, size_t Size);
        bool CheckStatus(uint8_t Request);
        bool SelectFormat();
        const DisplayMode& ModeForDesktop(uint32_t Width, uint32_t Height) const;
        bool SetMode(const DisplayMode& Mode);
        void SwitchOff();
        bool Commit();
        bool Flush();
        bool FlushRect(const Rect& r);
        bool FindDamage(Rect& r) const;

        ITransport& m_Transport;
        std::mutex m_Lock;

        DisplayDescriptor m_Descriptor = {};
        uint8_t m_Format = FORMAT_NONE;
        size_t m_MaxTransfer = 0;
        std::vector<Property> m_Properties;
        std::vector<ConnectorDescriptor> m_Connectors;
        bool m_NeedsPolling = false;

        uint16_t m_Connector = 0;
        bool m_Connected = false;
        std::vector<Property> m_ConnectorProperties;
        std::vector<DisplayMode> m_Modes;
        size_t m_PreferredMode = 0;

        DisplayMode m_WantedMode = {};
        DisplayMode m_CurrentMode = {};
        bool m_Suspended = false;
        bool m_Enabled = false;     // CurrentMode is active on the device
        bool m_HasImage = false;    // m_Frame holds an image for m_WantedMode
        bool m_SentValid = false;   // m_Sent mirrors the device's framebuffer
        bool m_BulkFailed = false;  // FULL_UPDATE devices get SET_BUFFER only after a failed bulk transfer

        std::vector<uint8_t> m_Scaled, m_Frame, m_Sent, m_Transfer, m_Compressed;
    };
}
