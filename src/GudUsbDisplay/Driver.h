#pragma once

#define NOMINMAX
#include <windows.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <usb.h>
#include <wdfusb.h>
#include <iddcx.h>

#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <avrt.h>
#include <wrl.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Trace.h"
#include "GudCore.h"

namespace Microsoft
{
    namespace WRL
    {
        namespace Wrappers
        {
            // Adds a wrapper for thread handles to the existing set of WRL handle wrapper classes
            typedef HandleT<HandleTraits::HANDLENullTraits> Thread;
        }
    }
}

namespace GudDriver
{
    /// <summary>
    /// GUD transport on top of the WDF USB I/O target.
    /// </summary>
    class UsbTransport : public Gud::ITransport
    {
    public:
        /// Opens the USB interface this device node stands for and looks for its bulk OUT endpoint.
        NTSTATUS Open(WDFDEVICE Device);

        /// Waits for a running transfer. All later transfers fail, so the WDF handles are no longer touched.
        void Close();

        USHORT ProductId() const { return m_ProductId; }
        UCHAR InterfaceNumber() const { return m_InterfaceNumber; }
        std::wstring SerialNumber();

        bool ControlIn(uint8_t Request, uint16_t Value, void* pData, size_t Size, size_t& Received) override;
        bool ControlOut(uint8_t Request, uint16_t Value, const void* pData, size_t Size) override;
        bool BulkOut(const void* pData, size_t Size) override;

    private:
        NTSTATUS Control(WDF_USB_BMREQUEST_DIRECTION Direction, uint8_t Request, uint16_t Value, void* pData, size_t Size, ULONG& Transferred);

        std::mutex m_Lock;
        bool m_Open = false;
        WDFUSBDEVICE m_UsbDevice = nullptr;
        WDFUSBPIPE m_BulkOut = nullptr;
        UCHAR m_InterfaceNumber = 0;
        USHORT m_ProductId = 0;
        UCHAR m_SerialIndex = 0;
    };

    /// <summary>
    /// The USB side of one GUD device. Shared by the device, its monitor and the swap-chain thread.
    /// </summary>
    struct GudSession
    {
        UsbTransport Usb;
        Gud::Display Display{ Usb };
    };

    /// <summary>
    /// Manages the creation and lifetime of a Direct3D render device.
    /// </summary>
    struct Direct3DDevice
    {
        Direct3DDevice(LUID AdapterLuid);
        HRESULT Init();

        LUID AdapterLuid;
        Microsoft::WRL::ComPtr<IDXGIFactory5> DxgiFactory;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> Adapter;
        Microsoft::WRL::ComPtr<ID3D11Device> Device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> DeviceContext;
    };

    /// <summary>
    /// Manages a thread that consumes buffers from an indirect display swap-chain object and sends them to the GUD device.
    /// </summary>
    class SwapChainProcessor
    {
    public:
        SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DDevice> Device, HANDLE NewFrameEvent, std::shared_ptr<GudSession> Session);
        ~SwapChainProcessor();

    private:
        static DWORD CALLBACK RunThread(LPVOID Argument);

        void Run();
        void RunCore();
        bool CopyToStaging(IDXGIResource* pSurface);
        void SendStaging();

        IDDCX_SWAPCHAIN m_hSwapChain;
        std::shared_ptr<Direct3DDevice> m_Device;
        HANDLE m_hAvailableBufferEvent;
        std::shared_ptr<GudSession> m_Session;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_Staging;
        Microsoft::WRL::Wrappers::Thread m_hThread;
        Microsoft::WRL::Wrappers::Event m_hTerminateEvent;
    };

    /// <summary>
    /// One GUD device: USB connection, indirect display adapter and at most one monitor (GUD has a single display pipeline).
    /// PnP creates an instance per plugged in device, so any number of different devices can run side by side.
    /// </summary>
    class IndirectDeviceContext
    {
    public:
        IndirectDeviceContext(_In_ WDFDEVICE WdfDevice);
        virtual ~IndirectDeviceContext();

        NTSTATUS PrepareHardware();
        void ReleaseHardware();
        NTSTATUS PowerUp();
        void PowerDown();

        void AdapterReady();
        void CommitModes(const IDARG_IN_COMMITMODES* pInArgs);

    private:
        NTSTATUS InitAdapter();
        void ReadIdentity();
        void UpdateMonitor(bool Force);
        void MonitorArrival();
        void StopPolling();
        static DWORD CALLBACK PollThread(LPVOID Argument);

        WDFDEVICE m_WdfDevice;
        IDDCX_ADAPTER m_Adapter = nullptr;
        IDDCX_MONITOR m_Monitor = nullptr;
        std::shared_ptr<GudSession> m_Session;

        std::wstring m_Name;
        uint32_t m_SerialHash = 0;
        GUID m_ContainerId = {};

        Microsoft::WRL::Wrappers::Thread m_hPollThread;
        Microsoft::WRL::Wrappers::Event m_hStopPolling;
    };

    class IndirectMonitorContext
    {
    public:
        IndirectMonitorContext(std::shared_ptr<GudSession> Session, std::vector<Gud::DesktopMode> Modes, size_t PreferredMode);
        virtual ~IndirectMonitorContext();

        void AssignSwapChain(IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent);
        void UnassignSwapChain();

        const std::vector<Gud::DesktopMode>& Modes() const { return m_Modes; }
        size_t PreferredMode() const { return m_PreferredMode; }

    private:
        std::shared_ptr<GudSession> m_Session;
        std::vector<Gud::DesktopMode> m_Modes;
        size_t m_PreferredMode;
        std::unique_ptr<SwapChainProcessor> m_ProcessingThread;
    };
}
