/*++

Copyright (c) Microsoft Corporation

Abstract:

    Indirect display driver for GUD (Generic USB Display) devices, based on the Microsoft indirect display driver sample.

    The driver is the PnP function driver of the GUD USB interface. Resolution, pixel format, EDID and connector state
    are read from the device at runtime (see GudCore.cpp), nothing in here is specific to a certain device.

Environment:

    User Mode, UMDF

--*/

#include "Driver.h"
#include <initguid.h> // devpkey.h below defines its keys here
#include <devpkey.h>
#include "Driver.tmh"

using namespace std;
using namespace GudDriver;
using namespace Microsoft::WRL;

static constexpr DWORD CONTROL_TIMEOUT_MS = 5000;
static constexpr DWORD BULK_TIMEOUT_MS = 3000;
static constexpr DWORD POLL_INTERVAL_MS = 10000; // as defined by GUD_CONNECTOR_FLAGS_POLL_STATUS
// Linux asks three times right after plugging in and then every POLL_INTERVAL_MS. The first time is
// AdapterReady, these are the pauses before the other two and before two more after 2.5 s and 5.5 s in total: devices
// may report "disconnected" for the first seconds, because Mutter (GNOME) before version 52 ignores displays that are
// connected at once (GNOME/mutter#4617), and would otherwise stay dark until the next interval.
static constexpr DWORD FIRST_POLL_DELAYS_MS[] = { 270, 80, 2150, 3000 };
static constexpr DWORD RETRY_INTERVAL_MS = 500;

// Android phones in accessory mode, the second one with USB debugging
static constexpr USHORT ACCESSORY_VENDOR_ID = 0x18d1;
static constexpr USHORT ACCESSORY_PRODUCT_IDS[] = { 0x2d00, 0x2d01 };
// The app starts after the phone has switched to accessory mode, and Android may ask the user first
static constexpr DWORD HELLO_WRITE_TIMEOUT_MS = 500;
static constexpr DWORD HELLO_INTERVAL_MS = 500;
// Larger transfers are split. A multiple of the packet size, so the phone sees no difference.
static constexpr size_t MAX_USB_WRITE = 1024 * 1024;

#pragma region Logging

// Diagnostics go to the debugger and, if the directory exists (install.ps1 creates it), to this file.
static const wchar_t s_LogFile[] = L"C:\\ProgramData\\GudUsbDisplay\\driver.log";
static constexpr LONGLONG MAX_LOG_SIZE = 1024 * 1024;

static void WriteLog(const char* pMessage)
{
    static mutex s_Lock;
    lock_guard<mutex> Guard(s_Lock);

    SYSTEMTIME Now;
    GetLocalTime(&Now);
    char Line[640];
    const int Length = sprintf_s(Line, "%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu:%lu] %s\r\n", Now.wYear, Now.wMonth, Now.wDay,
        Now.wHour, Now.wMinute, Now.wSecond, Now.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId(), pMessage);
    OutputDebugStringA(Line);

    HANDLE hFile = CreateFileW(s_LogFile, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE)
    {
        LARGE_INTEGER Size;
        DWORD Written;
        if (Length > 0 && GetFileSizeEx(hFile, &Size) && Size.QuadPart < MAX_LOG_SIZE)
        {
            WriteFile(hFile, Line, (DWORD) Length, &Written, nullptr);
        }
        CloseHandle(hFile);
    }
}

#pragma endregion

#pragma region helpers

static inline void FillSignalInfo(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& Mode, const Gud::DesktopMode& Desktop, bool bMonitorMode)
{
    Mode.totalSize.cx = Mode.activeSize.cx = Desktop.Width;
    Mode.totalSize.cy = Mode.activeSize.cy = Desktop.Height;

    // See https://docs.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-displayconfig_video_signal_info
    Mode.AdditionalSignalInfo.vSyncFreqDivider = bMonitorMode ? 0 : 1;
    Mode.AdditionalSignalInfo.videoStandard = 255;

    Mode.vSyncFreq.Numerator = Desktop.Refresh;
    Mode.vSyncFreq.Denominator = 1;
    Mode.hSyncFreq.Numerator = Desktop.Refresh * Desktop.Height;
    Mode.hSyncFreq.Denominator = 1;

    Mode.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;

    Mode.pixelRate = (UINT64) Desktop.Refresh * Desktop.Width * Desktop.Height;
}

static IDDCX_MONITOR_MODE CreateIddCxMonitorMode(const Gud::DesktopMode& Desktop, IDDCX_MONITOR_MODE_ORIGIN Origin)
{
    IDDCX_MONITOR_MODE Mode = {};

    Mode.Size = sizeof(Mode);
    Mode.Origin = Origin;
    FillSignalInfo(Mode.MonitorVideoSignalInfo, Desktop, true);

    return Mode;
}

static IDDCX_TARGET_MODE CreateIddCxTargetMode(const Gud::DesktopMode& Desktop)
{
    IDDCX_TARGET_MODE Mode = {};

    Mode.Size = sizeof(Mode);
    FillSignalInfo(Mode.TargetVideoSignalInfo.targetVideoSignalInfo, Desktop, false);

    return Mode;
}

static string ToAscii(const wstring& Text)
{
    string Result;
    for (wchar_t c : Text)
    {
        Result.push_back(c >= 0x20 && c < 0x7f ? (char) c : '?');
    }
    return Result;
}

// EvtIddCxParseMonitorDescription only gets an EDID, no monitor or adapter object. This table finds the modes that
// belong to it. The host process can serve several devices, hence the lock.
static mutex s_DescriptionLock;
static vector<Gud::MonitorDescription> s_Descriptions;

static void RememberDescription(const Gud::MonitorDescription& Description)
{
    lock_guard<mutex> Guard(s_DescriptionLock);
    for (auto& Known : s_Descriptions)
    {
        if (Known.Edid == Description.Edid)
        {
            Known = Description;
            return;
        }
    }
    s_Descriptions.push_back(Description);
}

#pragma endregion

extern "C" DRIVER_INITIALIZE DriverEntry;

EVT_WDF_DRIVER_DEVICE_ADD GudDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE GudDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE GudDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY GudDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT GudDeviceD0Exit;

EVT_IDD_CX_ADAPTER_INIT_FINISHED GudAdapterInitFinished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES GudAdapterCommitModes;

EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION GudParseMonitorDescription;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES GudMonitorGetDefaultModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES GudMonitorQueryModes;

EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN GudMonitorAssignSwapChain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN GudMonitorUnassignSwapChain;

struct IndirectDeviceContextWrapper
{
    IndirectDeviceContext* pContext;

    void Cleanup()
    {
        delete pContext;
        pContext = nullptr;
    }
};

struct IndirectMonitorContextWrapper
{
    IndirectMonitorContext* pContext;

    void Cleanup()
    {
        delete pContext;
        pContext = nullptr;
    }
};

// This macro creates the methods for accessing an IndirectDeviceContextWrapper as a context for a WDF object
WDF_DECLARE_CONTEXT_TYPE(IndirectDeviceContextWrapper);

WDF_DECLARE_CONTEXT_TYPE(IndirectMonitorContextWrapper);

extern "C" BOOL WINAPI DllMain(
    _In_ HINSTANCE hInstance,
    _In_ UINT dwReason,
    _In_opt_ LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(hInstance);
    UNREFERENCED_PARAMETER(lpReserved);
    UNREFERENCED_PARAMETER(dwReason);

    return TRUE;
}

_Use_decl_annotations_
extern "C" NTSTATUS DriverEntry(
    PDRIVER_OBJECT  pDriverObject,
    PUNICODE_STRING pRegistryPath
)
{
    WDF_DRIVER_CONFIG Config;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);

    Gud::SetLogFunction(WriteLog);

    WDF_DRIVER_CONFIG_INIT(&Config, GudDeviceAdd);

    return WdfDriverCreate(pDriverObject, pRegistryPath, &Attributes, &Config, WDF_NO_HANDLE);
}

#pragma region Device callbacks

_Use_decl_annotations_
NTSTATUS GudDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT pDeviceInit)
{
    NTSTATUS Status = STATUS_SUCCESS;
    WDF_PNPPOWER_EVENT_CALLBACKS PnpPowerCallbacks;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpPowerCallbacks);
    PnpPowerCallbacks.EvtDevicePrepareHardware = GudDevicePrepareHardware;
    PnpPowerCallbacks.EvtDeviceReleaseHardware = GudDeviceReleaseHardware;
    PnpPowerCallbacks.EvtDeviceD0Entry = GudDeviceD0Entry;
    PnpPowerCallbacks.EvtDeviceD0Exit = GudDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(pDeviceInit, &PnpPowerCallbacks);

    IDD_CX_CLIENT_CONFIG IddConfig;
    IDD_CX_CLIENT_CONFIG_INIT(&IddConfig);

    IddConfig.EvtIddCxAdapterInitFinished = GudAdapterInitFinished;

    IddConfig.EvtIddCxParseMonitorDescription = GudParseMonitorDescription;
    IddConfig.EvtIddCxMonitorGetDefaultDescriptionModes = GudMonitorGetDefaultModes;
    IddConfig.EvtIddCxMonitorQueryTargetModes = GudMonitorQueryModes;
    IddConfig.EvtIddCxAdapterCommitModes = GudAdapterCommitModes;
    IddConfig.EvtIddCxMonitorAssignSwapChain = GudMonitorAssignSwapChain;
    IddConfig.EvtIddCxMonitorUnassignSwapChain = GudMonitorUnassignSwapChain;

    Status = IddCxDeviceInitConfig(pDeviceInit, &IddConfig);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IndirectDeviceContextWrapper);
    Attr.EvtCleanupCallback = [](WDFOBJECT Object)
    {
        // Automatically cleanup the context when the WDF object is about to be deleted
        auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(Object);
        if (pContext)
        {
            pContext->Cleanup();
        }
    };

    WDFDEVICE Device = nullptr;
    Status = WdfDeviceCreate(&pDeviceInit, &Attr, &Device);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    // Create a new device context object and attach it to the WDF device object
    auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(Device);
    pContext->pContext = new IndirectDeviceContext(Device);

    return IddCxDeviceInitialize(Device);
}

_Use_decl_annotations_
NTSTATUS GudDevicePrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw, WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    return WdfObjectGet_IndirectDeviceContextWrapper(Device)->pContext->PrepareHardware();
}

_Use_decl_annotations_
NTSTATUS GudDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    WdfObjectGet_IndirectDeviceContextWrapper(Device)->pContext->ReleaseHardware();
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GudDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(PreviousState);

    return WdfObjectGet_IndirectDeviceContextWrapper(Device)->pContext->PowerUp();
}

_Use_decl_annotations_
NTSTATUS GudDeviceD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);

    WdfObjectGet_IndirectDeviceContextWrapper(Device)->pContext->PowerDown();
    return STATUS_SUCCESS;
}

#pragma endregion

#pragma region UsbTransport

NTSTATUS UsbTransport::Open(WDFDEVICE Device)
{
    lock_guard<mutex> Guard(m_Lock);

    WDF_USB_DEVICE_CREATE_CONFIG CreateConfig;
    WDF_USB_DEVICE_CREATE_CONFIG_INIT(&CreateConfig, USBD_CLIENT_CONTRACT_VERSION_602);
    NTSTATUS Status = WdfUsbTargetDeviceCreateWithParameters(Device, &CreateConfig, WDF_NO_OBJECT_ATTRIBUTES, &m_UsbDevice);
    if (!NT_SUCCESS(Status))
    {
        Gud::Log("USB target creation failed 0x%08x", Status);
        return Status;
    }

    USB_DEVICE_DESCRIPTOR Descriptor;
    WdfUsbTargetDeviceGetDeviceDescriptor(m_UsbDevice, &Descriptor);
    m_ProductId = Descriptor.idProduct;
    m_SerialIndex = Descriptor.iSerialNumber;
    m_IsAccessory = Descriptor.idVendor == ACCESSORY_VENDOR_ID &&
        find(begin(ACCESSORY_PRODUCT_IDS), end(ACCESSORY_PRODUCT_IDS), Descriptor.idProduct) != end(ACCESSORY_PRODUCT_IDS);

    // For a function of a composite device this selects the one interface the device node was created for
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS ConfigParams;
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS_INIT_SINGLE_INTERFACE(&ConfigParams);
    Status = WdfUsbTargetDeviceSelectConfig(m_UsbDevice, WDF_NO_OBJECT_ATTRIBUTES, &ConfigParams);
    if (!NT_SUCCESS(Status))
    {
        Gud::Log("USB configuration failed 0x%08x", Status);
        return Status;
    }

    const WDFUSBINTERFACE Interface = ConfigParams.Types.SingleInterface.ConfiguredUsbInterface;
    m_InterfaceNumber = WdfUsbInterfaceGetInterfaceNumber(Interface);

    m_BulkOut = nullptr;
    m_BulkIn = nullptr;
    for (UCHAR i = 0; i < WdfUsbInterfaceGetNumConfiguredPipes(Interface); i++)
    {
        WDF_USB_PIPE_INFORMATION PipeInfo;
        WDF_USB_PIPE_INFORMATION_INIT(&PipeInfo);
        const WDFUSBPIPE Pipe = WdfUsbInterfaceGetConfiguredPipe(Interface, i, &PipeInfo);
        if (PipeInfo.PipeType == WdfUsbPipeTypeBulk && WdfUsbTargetPipeIsOutEndpoint(Pipe) && !m_BulkOut)
        {
            m_BulkOut = Pipe;
        }
        if (PipeInfo.PipeType == WdfUsbPipeTypeBulk && WdfUsbTargetPipeIsInEndpoint(Pipe) && !m_BulkIn)
        {
            m_BulkIn = Pipe;
            WdfUsbTargetPipeSetNoMaximumPacketSizeCheck(Pipe);
        }
    }

    Gud::Log("USB %04x:%04x interface %u, bulk OUT %s", Descriptor.idVendor, Descriptor.idProduct, m_InterfaceNumber,
        m_BulkOut ? "found" : "MISSING");
    if (!m_BulkOut || (m_IsAccessory && !m_BulkIn))
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    m_Open = true;
    return STATUS_SUCCESS;
}

void UsbTransport::Close()
{
    lock_guard<mutex> Guard(m_Lock);
    m_Open = false;
}

wstring UsbTransport::SerialNumber()
{
    lock_guard<mutex> Guard(m_Lock);

    WDFMEMORY Memory = nullptr;
    USHORT Length = 0;
    if (!m_Open || !m_SerialIndex ||
        !NT_SUCCESS(WdfUsbTargetDeviceAllocAndQueryString(m_UsbDevice, WDF_NO_OBJECT_ATTRIBUTES, &Memory, &Length, m_SerialIndex, 0x0409)))
    {
        return wstring();
    }

    wstring Result(static_cast<const wchar_t*>(WdfMemoryGetBuffer(Memory, nullptr)), Length);
    WdfObjectDelete(Memory);
    Result.resize(wcsnlen(Result.c_str(), Result.size()));
    return Result;
}

NTSTATUS UsbTransport::Control(WDF_USB_BMREQUEST_DIRECTION Direction, uint8_t Request, uint16_t Value, void* pData, size_t Size, ULONG& Transferred)
{
    lock_guard<mutex> Guard(m_Lock);
    Transferred = 0;
    if (!m_Open)
    {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    WDF_USB_CONTROL_SETUP_PACKET Packet;
    WDF_USB_CONTROL_SETUP_PACKET_INIT_VENDOR(&Packet, Direction, BmRequestToInterface, Request, Value, m_InterfaceNumber);

    WDF_MEMORY_DESCRIPTOR Memory;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Memory, pData, (ULONG) Size);

    WDF_REQUEST_SEND_OPTIONS Options;
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(CONTROL_TIMEOUT_MS));

    const NTSTATUS Status = WdfUsbTargetDeviceSendControlTransferSynchronously(m_UsbDevice, WDF_NO_HANDLE, &Options, &Packet,
        Size ? &Memory : nullptr, &Transferred);
    if (!NT_SUCCESS(Status))
    {
        Gud::Log("control request 0x%02x value %u length %u failed 0x%08x", Request, Value, (unsigned) Size, Status);
    }
    return Status;
}

bool UsbTransport::ControlIn(uint8_t Request, uint16_t Value, void* pData, size_t Size, size_t& Received)
{
    ULONG Transferred;
    const NTSTATUS Status = Control(BmRequestDeviceToHost, Request, Value, pData, Size, Transferred);
    Received = NT_SUCCESS(Status) ? Transferred : 0;
    return NT_SUCCESS(Status);
}

bool UsbTransport::ControlOut(uint8_t Request, uint16_t Value, const void* pData, size_t Size)
{
    ULONG Transferred;
    return NT_SUCCESS(Control(BmRequestHostToDevice, Request, Value, const_cast<void*>(pData), Size, Transferred)) && Transferred == Size;
}

bool UsbTransport::Read(vector<uint8_t>& Data)
{
    // Does not take m_Lock, a read may wait forever. AllowRead(false) ends it, and the reader is gone before Close.
    Data.resize(GUD_TUNNEL_READ_SIZE);
    WDF_MEMORY_DESCRIPTOR Memory;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Memory, Data.data(), (ULONG) Data.size());
    ULONG Received = 0;
    const NTSTATUS Status = WdfUsbTargetPipeReadSynchronously(m_BulkIn, WDF_NO_HANDLE, nullptr, &Memory, &Received);
    Data.resize(NT_SUCCESS(Status) ? Received : 0);
    if (!NT_SUCCESS(Status))
    {
        Gud::Log("reading ended 0x%08x", Status);
    }
    return NT_SUCCESS(Status);
}

void UsbTransport::AllowRead(bool Allow)
{
    const WDFIOTARGET Target = WdfUsbTargetPipeGetIoTarget(m_BulkIn);
    if (Allow)
    {
        (void) WdfIoTargetStart(Target);
    }
    else
    {
        WdfIoTargetStop(Target, WdfIoTargetCancelSentIo);
    }
}

bool UsbTransport::BulkOut(const void* pData, size_t Size)
{
    return WritePipe(pData, Size, BULK_TIMEOUT_MS, true);
}

bool UsbTransport::Write(const void* pData, size_t Size)
{
    // Only HELLO can meet a phone that does not listen yet
    const bool IsHello = Size == GUD_TUNNEL_HDR_SIZE + 8 && static_cast<const uint8_t*>(pData)[4] == GUD_TUNNEL_HELLO;
    for (size_t Offset = 0; Offset < Size; Offset += MAX_USB_WRITE)
    {
        if (!WritePipe(static_cast<const uint8_t*>(pData) + Offset, min(MAX_USB_WRITE, Size - Offset),
                IsHello ? HELLO_WRITE_TIMEOUT_MS : BULK_TIMEOUT_MS, !IsHello))
        {
            return false;
        }
    }
    return true;
}

bool UsbTransport::WritePipe(const void* pData, size_t Size, DWORD TimeoutMs, bool LogFailure)
{
    lock_guard<mutex> Guard(m_Lock);
    if (!m_Open)
    {
        return false;
    }

    WDF_MEMORY_DESCRIPTOR Memory;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Memory, const_cast<void*>(pData), (ULONG) Size);

    WDF_REQUEST_SEND_OPTIONS Options;
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(TimeoutMs));

    ULONG Written = 0;
    const NTSTATUS Status = WdfUsbTargetPipeWriteSynchronously(m_BulkOut, WDF_NO_HANDLE, &Options, &Memory, &Written);
    if (NT_SUCCESS(Status) && Written == Size)
    {
        return true;
    }

    if (LogFailure)
    {
        Gud::Log("bulk transfer of %u bytes failed 0x%08x, %lu written", (unsigned) Size, Status, Written);
    }

    // Clears a stalled endpoint, fails harmlessly if the device is gone
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(CONTROL_TIMEOUT_MS));
    (void) WdfUsbTargetPipeResetSynchronously(m_BulkOut, WDF_NO_HANDLE, &Options);
    return false;
}

#pragma endregion

#pragma region GudSession

GudSession::GudSession(unique_ptr<UsbTransport> OpenUsb) :
    pUsb(move(OpenUsb)), Usb(*pUsb), Tunnel(Usb),
    Display(Usb.IsAccessory() ? static_cast<Gud::ITransport&>(Tunnel) : Usb)
{
}

GudSession::~GudSession()
{
    StopReading();
}

void GudSession::StartReading()
{
    if (Usb.IsAccessory() && !m_hReadThread.Get())
    {
        Usb.AllowRead(true);
        m_hReadThread.Attach(CreateThread(nullptr, 0, ReadThread, this, 0, nullptr));
    }
}

void GudSession::StopReading()
{
    if (m_hReadThread.Get())
    {
        Usb.AllowRead(false);
        WaitForSingleObject(m_hReadThread.Get(), INFINITE);
        m_hReadThread.Close();
    }
}

DWORD CALLBACK GudSession::ReadThread(LPVOID Argument)
{
    auto* pThis = static_cast<GudSession*>(Argument);
    vector<uint8_t> Data;
    while (pThis->Usb.Read(Data))
    {
        pThis->Tunnel.Receive(Data.data(), Data.size());
    }
    pThis->Tunnel.Disconnect();
    return 0;
}

#pragma endregion

#pragma region Direct3DDevice

Direct3DDevice::Direct3DDevice(LUID AdapterLuid) : AdapterLuid(AdapterLuid)
{
}

HRESULT Direct3DDevice::Init()
{
    // The DXGI factory could be cached, but if a new render adapter appears on the system, a new factory needs to be
    // created. If caching is desired, check DxgiFactory->IsCurrent() each time and recreate the factory if !IsCurrent.
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&DxgiFactory));
    if (FAILED(hr))
    {
        return hr;
    }

    // Find the specified render adapter
    hr = DxgiFactory->EnumAdapterByLuid(AdapterLuid, IID_PPV_ARGS(&Adapter));
    if (FAILED(hr))
    {
        return hr;
    }

    // Create a D3D device using the render adapter. BGRA support is required by the WHQL test suite.
    // If creating the D3D device failed, it's possible the render GPU was lost (e.g. detachable GPU) or else the
    // system is in a transient state.
    return D3D11CreateDevice(Adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &Device, nullptr, &DeviceContext);
}

#pragma endregion

#pragma region SwapChainProcessor

SwapChainProcessor::SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, shared_ptr<Direct3DDevice> Device, HANDLE NewFrameEvent, shared_ptr<GudSession> Session)
    : m_hSwapChain(hSwapChain), m_Device(Device), m_hAvailableBufferEvent(NewFrameEvent), m_Session(Session)
{
    m_hTerminateEvent.Attach(CreateEvent(nullptr, TRUE, FALSE, nullptr));

    // Immediately create and run the swap-chain processing thread, passing 'this' as the thread parameter
    m_hThread.Attach(CreateThread(nullptr, 0, RunThread, this, 0, nullptr));
}

SwapChainProcessor::~SwapChainProcessor()
{
    // Alert the swap-chain processing thread to terminate
    SetEvent(m_hTerminateEvent.Get());

    if (m_hThread.Get())
    {
        // Wait for the thread to terminate
        WaitForSingleObject(m_hThread.Get(), INFINITE);
    }
}

DWORD CALLBACK SwapChainProcessor::RunThread(LPVOID Argument)
{
    reinterpret_cast<SwapChainProcessor*>(Argument)->Run();
    return 0;
}

void SwapChainProcessor::Run()
{
    // For improved performance, make use of the Multimedia Class Scheduler Service, which will intelligently
    // prioritize this thread for improved throughput in high CPU-load scenarios.
    DWORD AvTask = 0;
    HANDLE AvTaskHandle = AvSetMmThreadCharacteristicsW(L"Distribution", &AvTask);

    RunCore();

    // Always delete the swap-chain object when swap-chain processing loop terminates in order to kick the system to
    // provide a new swap-chain if necessary.
    WdfObjectDelete((WDFOBJECT)m_hSwapChain);
    m_hSwapChain = nullptr;

    if (AvTaskHandle)
    {
        AvRevertMmThreadCharacteristics(AvTaskHandle);
    }
}

bool SwapChainProcessor::CopyToStaging(IDXGIResource* pSurface)
{
    ComPtr<ID3D11Texture2D> Texture;
    if (!pSurface || FAILED(pSurface->QueryInterface(IID_PPV_ARGS(&Texture))))
    {
        return false;
    }

    D3D11_TEXTURE2D_DESC Desc;
    Texture->GetDesc(&Desc);
    if (Desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
    {
        Gud::Log("unexpected surface format %u", Desc.Format);
        return false;
    }

    D3D11_TEXTURE2D_DESC Current = {};
    if (m_Staging)
    {
        m_Staging->GetDesc(&Current);
    }
    if (Current.Width != Desc.Width || Current.Height != Desc.Height)
    {
        Desc.MipLevels = 1;
        Desc.ArraySize = 1;
        Desc.SampleDesc = { 1, 0 };
        Desc.Usage = D3D11_USAGE_STAGING;
        Desc.BindFlags = 0;
        Desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Desc.MiscFlags = 0;
        const HRESULT hr = m_Device->Device->CreateTexture2D(&Desc, nullptr, m_Staging.ReleaseAndGetAddressOf());
        if (FAILED(hr))
        {
            Gud::Log("staging texture %ux%u failed 0x%08x", Desc.Width, Desc.Height, hr);
            return false;
        }
        Gud::Log("desktop surface %ux%u", Desc.Width, Desc.Height);
    }

    m_Device->DeviceContext->CopySubresourceRegion(m_Staging.Get(), 0, 0, 0, 0, Texture.Get(), 0, nullptr);
    m_Device->DeviceContext->Flush();
    return true;
}

void SwapChainProcessor::SendStaging()
{
    D3D11_TEXTURE2D_DESC Desc;
    m_Staging->GetDesc(&Desc);

    D3D11_MAPPED_SUBRESOURCE Mapped;
    if (SUCCEEDED(m_Device->DeviceContext->Map(m_Staging.Get(), 0, D3D11_MAP_READ, 0, &Mapped)))
    {
        m_Session->Display.Present(static_cast<const uint8_t*>(Mapped.pData), Mapped.RowPitch, Desc.Width, Desc.Height);
        m_Device->DeviceContext->Unmap(m_Staging.Get(), 0);
    }
}

void SwapChainProcessor::RunCore()
{
    // Get the DXGI device interface
    ComPtr<IDXGIDevice> DxgiDevice;
    HRESULT hr = m_Device->Device.As(&DxgiDevice);
    if (FAILED(hr))
    {
        return;
    }

    IDARG_IN_SWAPCHAINSETDEVICE SetDevice = {};
    SetDevice.pDevice = DxgiDevice.Get();

    hr = IddCxSwapChainSetDevice(m_hSwapChain, &SetDevice);
    if (FAILED(hr))
    {
        Gud::Log("IddCxSwapChainSetDevice failed 0x%08x", hr);
        return;
    }

    ULONGLONG LastAttempt = GetTickCount64();

    // Acquire and release buffers in a loop
    while (WaitForSingleObject(m_hTerminateEvent.Get(), 0) != WAIT_OBJECT_0)
    {
        // Ask for the next buffer from the producer
        IDARG_OUT_RELEASEANDACQUIREBUFFER Buffer = {};
        hr = IddCxSwapChainReleaseAndAcquireBuffer(m_hSwapChain, &Buffer);

        // AcquireBuffer immediately returns STATUS_PENDING if no buffer is yet available
        if (hr == E_PENDING)
        {
            // Windows only delivers changed images, so a failed transfer has to be repeated from here
            if (GetTickCount64() - LastAttempt >= RETRY_INTERVAL_MS)
            {
                m_Session->Display.Retry();
                LastAttempt = GetTickCount64();
            }

            // We must wait for a new buffer
            HANDLE WaitHandles [] =
            {
                m_hAvailableBufferEvent,
                m_hTerminateEvent.Get()
            };
            const DWORD WaitResult = WaitForMultipleObjects(ARRAYSIZE(WaitHandles), WaitHandles, FALSE, 16);
            if (WaitResult == WAIT_OBJECT_0 || WaitResult == WAIT_TIMEOUT)
            {
                // We have a new buffer, so try the AcquireBuffer again
                continue;
            }

            // We need to terminate, or something unexpected happened
            break;
        }
        else if (SUCCEEDED(hr))
        {
            // The surface has a reference on it that the driver has to release. Its content stays valid until the next
            // IddCxSwapChainReleaseAndAcquireBuffer.
            ComPtr<IDXGIResource> AcquiredBuffer;
            AcquiredBuffer.Attach(Buffer.MetaData.pSurface);
            const bool Copied = CopyToStaging(AcquiredBuffer.Get());
            AcquiredBuffer.Reset();

            // Indicate to OS that we have finished inital processing of the frame, it is a hint that
            // OS could start preparing another frame
            hr = IddCxSwapChainFinishedProcessingFrame(m_hSwapChain);
            if (FAILED(hr))
            {
                break;
            }

            // The transfer runs in this thread on purpose: while it is busy Windows merges further updates, so a slow
            // device always continues with the latest image instead of working off a queue.
            if (Copied)
            {
                SendStaging();
                LastAttempt = GetTickCount64();
            }
        }
        else
        {
            // The swap-chain was likely abandoned (e.g. DXGI_ERROR_ACCESS_LOST), so exit the processing loop
            break;
        }
    }
}

#pragma endregion

#pragma region IndirectDeviceContext

IndirectDeviceContext::IndirectDeviceContext(_In_ WDFDEVICE WdfDevice) :
    m_WdfDevice(WdfDevice)
{
    m_hStopPolling.Attach(CreateEvent(nullptr, TRUE, FALSE, nullptr));
    m_hPollNow.Attach(CreateEvent(nullptr, FALSE, FALSE, nullptr));
}

IndirectDeviceContext::~IndirectDeviceContext()
{
    ReleaseHardware();
}

NTSTATUS IndirectDeviceContext::PrepareHardware()
{
    auto Usb = make_unique<UsbTransport>();
    const NTSTATUS Status = Usb->Open(m_WdfDevice);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }
    auto Session = make_shared<GudSession>(move(Usb));

    // The INF matches vendor specific interfaces by vendor id. Whether it is a GUD display is decided here. On a phone
    // the app has to start first, see ConnectPhone.
    if (Session->Usb.IsAccessory())
    {
        Session->Tunnel.SetNotify([hPollNow = m_hPollNow.Get()] { SetEvent(hPollNow); });
    }
    else if (!Session->Display.Probe())
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    m_Session = Session;
    ReadIdentity();
    return STATUS_SUCCESS;
}

void IndirectDeviceContext::ReleaseHardware()
{
    StopPolling();
    if (m_Session)
    {
        // Not released here, IddCx callbacks and the swap-chain thread may still use it
        m_Session->Tunnel.SetNotify(nullptr);
        m_Session->StopReading();
        m_Session->Usb.Close();
    }

    // IddCx destroys adapter and monitor when the device stops
    m_Adapter = nullptr;
    m_Monitor = nullptr;
}

NTSTATUS IndirectDeviceContext::PowerUp()
{
    m_Session->StartReading();
    m_Session->Display.Resume();

    // The adapter outlives power transitions, it is only created on the first start
    if (!m_Adapter)
    {
        return InitAdapter();
    }
    if (m_Session->Usb.IsAccessory())
    {
        StartPolling(); // needs a new session
    }
    return STATUS_SUCCESS;
}

void IndirectDeviceContext::PowerDown()
{
    m_Session->Display.Suspend();
    if (m_Session->Usb.IsAccessory())
    {
        StopPolling();
        m_Session->Tunnel.Bye();
        m_Session->StopReading();
    }
}

void IndirectDeviceContext::ReadIdentity()
{
    auto QueryText = [this](const DEVPROPKEY& Key) -> wstring
    {
        WDF_DEVICE_PROPERTY_DATA Property;
        WDF_DEVICE_PROPERTY_DATA_INIT(&Property, &Key);
        WDFMEMORY Memory = nullptr;
        DEVPROPTYPE Type = DEVPROP_TYPE_EMPTY;
        wstring Result;
        if (NT_SUCCESS(WdfDeviceAllocAndQueryPropertyEx(m_WdfDevice, &Property, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &Memory, &Type)))
        {
            size_t Size = 0;
            const auto* pText = static_cast<const wchar_t*>(WdfMemoryGetBuffer(Memory, &Size));
            if (Type == DEVPROP_TYPE_STRING)
            {
                Result.assign(pText, wcsnlen(pText, Size / sizeof(wchar_t)));
            }
            WdfObjectDelete(Memory);
        }
        return Result;
    };

    m_Name = QueryText(DEVPKEY_Device_BusReportedDeviceDesc);
    if (m_Name.empty())
    {
        m_Name = L"GUD USB Display";
    }

    // Identifies the monitor, so that Windows restores its position and mode. The USB serial number follows the device
    // to other ports, without one the device instance (the port) has to do.
    wstring Serial = m_Session->Usb.SerialNumber();
    if (Serial.empty())
    {
        Serial = QueryText(DEVPKEY_Device_InstanceId);
    }
    Serial.push_back((wchar_t) (L'0' + m_Session->Usb.InterfaceNumber()));
    m_SerialHash = 2166136261u; // FNV-1a
    for (wchar_t c : Serial)
    {
        m_SerialHash = (m_SerialHash ^ c) * 16777619u;
    }

    // The display is part of the USB device, so it shares its container
    WDF_DEVICE_PROPERTY_DATA Property;
    WDF_DEVICE_PROPERTY_DATA_INIT(&Property, &DEVPKEY_Device_ContainerId);
    DEVPROPTYPE Type;
    ULONG Size;
    if (!NT_SUCCESS(WdfDeviceQueryPropertyEx(m_WdfDevice, &Property, sizeof(m_ContainerId), &m_ContainerId, &Size, &Type)) ||
        Type != DEVPROP_TYPE_GUID)
    {
        (void) CoCreateGuid(&m_ContainerId);
    }

    Gud::Log("device '%s' id %08X", ToAscii(m_Name).c_str(), m_SerialHash);
}

NTSTATUS IndirectDeviceContext::InitAdapter()
{
    IDDCX_ADAPTER_CAPS AdapterCaps = {};
    AdapterCaps.Size = sizeof(AdapterCaps);

    // Declare basic feature support for the adapter (required)
    AdapterCaps.MaxMonitorsSupported = 1;
    AdapterCaps.EndPointDiagnostics.Size = sizeof(AdapterCaps.EndPointDiagnostics);
    AdapterCaps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    AdapterCaps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;

    // Declare your device strings for telemetry (required)
    AdapterCaps.EndPointDiagnostics.pEndPointFriendlyName = m_Name.c_str();
    AdapterCaps.EndPointDiagnostics.pEndPointManufacturerName = L"GUD";
    AdapterCaps.EndPointDiagnostics.pEndPointModelName = L"Generic USB Display";

    // Declare your hardware and firmware versions (required)
    IDDCX_ENDPOINT_VERSION Version = {};
    Version.Size = sizeof(Version);
    Version.MajorVer = 1;
    AdapterCaps.EndPointDiagnostics.pFirmwareVersion = &Version;
    AdapterCaps.EndPointDiagnostics.pHardwareVersion = &Version;

    // Initialize a WDF context that can store a pointer to the device context object
    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IndirectDeviceContextWrapper);

    IDARG_IN_ADAPTER_INIT AdapterInit = {};
    AdapterInit.WdfDevice = m_WdfDevice;
    AdapterInit.pCaps = &AdapterCaps;
    AdapterInit.ObjectAttributes = &Attr;

    // Start the initialization of the adapter, which will trigger the AdapterFinishInit callback later
    IDARG_OUT_ADAPTER_INIT AdapterInitOut;
    const NTSTATUS Status = IddCxAdapterInitAsync(&AdapterInit, &AdapterInitOut);
    if (!NT_SUCCESS(Status))
    {
        Gud::Log("IddCxAdapterInitAsync failed 0x%08x", Status);
        return Status;
    }

    // Store a reference to the WDF adapter handle
    m_Adapter = AdapterInitOut.AdapterObject;

    // Store the device context object into the WDF object context
    WdfObjectGet_IndirectDeviceContextWrapper(AdapterInitOut.AdapterObject)->pContext = this;
    return STATUS_SUCCESS;
}

void IndirectDeviceContext::AdapterReady()
{
    if (m_Session->Usb.IsAccessory())
    {
        StartPolling();
        return;
    }

    UpdateMonitor(true);

    if (m_Session->Display.NeedsPolling())
    {
        StartPolling();
    }
}

void IndirectDeviceContext::StartPolling()
{
    if (!m_hPollThread.Get())
    {
        ResetEvent(m_hStopPolling.Get());
        ResetEvent(m_hPollNow.Get());
        m_hPollThread.Attach(CreateThread(nullptr, 0, PollThread, this, 0, nullptr));
    }
}

/// Waits for the app and starts a session. False if there is no GUD app or the thread has to stop.
bool IndirectDeviceContext::ConnectPhone()
{
    LARGE_INTEGER Now;
    QueryPerformanceCounter(&Now);
    uint32_t Nonce = Now.LowPart;

    const ULONGLONG Begin = GetTickCount64();
    do
    {
        const Gud::HelloResult Result = m_Session->Tunnel.Hello(Nonce++);
        if (Result == Gud::HelloResult::Ok)
        {
            Gud::Log("app connected after %llu ms", GetTickCount64() - Begin);
            return m_Session->Display.Probe();
        }
        if (Result == Gud::HelloResult::NotGud)
        {
            Gud::Log("no answer to HELLO, not a GUD app");
            return false;
        }
    }
    while (WaitForSingleObject(m_hStopPolling.Get(), HELLO_INTERVAL_MS) == WAIT_TIMEOUT); // the user may take long to allow it on the phone
    Gud::Log("unplugged before the app started");
    return false;
}

DWORD CALLBACK IndirectDeviceContext::PollThread(LPVOID Argument)
{
    static_cast<IndirectDeviceContext*>(Argument)->Poll();
    return 0;
}

void IndirectDeviceContext::Poll()
{
    const bool IsAccessory = m_Session->Usb.IsAccessory();
    if (IsAccessory)
    {
        if (!ConnectPhone())
        {
            return;
        }
        UpdateMonitor(true);
    }

    const HANDLE Events[] = { m_hStopPolling.Get(), m_hPollNow.Get() };
    for (size_t i = 0;; i++)
    {
        const DWORD Delay = i < ARRAYSIZE(FIRST_POLL_DELAYS_MS) ? FIRST_POLL_DELAYS_MS[i] : POLL_INTERVAL_MS;
        const DWORD Result = WaitForMultipleObjects(ARRAYSIZE(Events), Events, FALSE, Delay);
        if (Result != WAIT_TIMEOUT && Result != WAIT_OBJECT_0 + 1)
        {
            return;
        }
        if (IsAccessory && !m_Session->Tunnel.Connected())
        {
            // The app was closed. It only comes back with a new USB connection.
            MonitorDeparture();
            return;
        }
        UpdateMonitor(false);
    }
}

void IndirectDeviceContext::StopPolling()
{
    if (m_hPollThread.Get())
    {
        SetEvent(m_hStopPolling.Get());
        WaitForSingleObject(m_hPollThread.Get(), INFINITE);
        m_hPollThread.Close();
    }
}

void IndirectDeviceContext::UpdateMonitor(bool Force)
{
    bool Changed = false;
    const bool Connected = m_Session->Display.Detect(Force, Changed);
    if (!Changed)
    {
        return;
    }

    if (Connected && m_Monitor && m_Session->Usb.IsAccessory() && TurnMonitor())
    {
        return;
    }

    Gud::Log("monitor %s", Connected ? "connected" : "disconnected");
    MonitorDeparture();
    if (Connected)
    {
        MonitorArrival();
    }
}

/// The phone was turned. The monitor stays and only gets another mode: Windows would take a monitor that leaves and comes
/// back with another size for a new one and mirror the desktop on it.
bool IndirectDeviceContext::TurnMonitor()
{
    Gud::MonitorDescription Description;
    if (!m_Session->Display.ReadMonitor(ToAscii(m_Name), m_Session->Usb.ProductId(), m_SerialHash, Description))
    {
        return false;
    }
    WdfObjectGet_IndirectMonitorContextWrapper(m_Monitor)->pContext->SetModes(Description.Modes);

    vector<IDDCX_TARGET_MODE> Modes;
    for (const auto& Mode : Description.Modes)
    {
        Modes.push_back(CreateIddCxTargetMode(Mode));
    }
    IDARG_IN_UPDATEMODES Update = {};
    Update.Reason = IDDCX_UPDATE_REASON_OTHER;
    Update.TargetModeCount = (UINT) Modes.size();
    Update.pTargetModes = Modes.data();
    const NTSTATUS Status = IddCxMonitorUpdateModes(m_Monitor, &Update);
    Gud::Log("phone turned, now %ux%u, update 0x%08x", Description.Modes[Description.PreferredMode].Width,
        Description.Modes[Description.PreferredMode].Height, Status);
    return NT_SUCCESS(Status);
}

void IndirectDeviceContext::MonitorDeparture()
{
    if (m_Monitor)
    {
        // Also destroys the monitor object, and with it the swap-chain thread
        const NTSTATUS Status = IddCxMonitorDeparture(m_Monitor);
        if (!NT_SUCCESS(Status))
        {
            Gud::Log("IddCxMonitorDeparture failed 0x%08x", Status);
        }
        m_Monitor = nullptr;
    }
}

void IndirectDeviceContext::MonitorArrival()
{
    Gud::MonitorDescription Description;
    if (!m_Session->Display.ReadMonitor(ToAscii(m_Name), m_Session->Usb.ProductId(), m_SerialHash, Description))
    {
        return;
    }
    const auto CurrentModes = Description.Modes;
    if (m_Session->Usb.IsAccessory())
    {
        // The monitor knows both orientations, the display offers the current one, see TurnMonitor
        for (const auto& Mode : CurrentModes)
        {
            const Gud::DesktopMode Turned = { Mode.Height, Mode.Width, Mode.Refresh };
            if (find(Description.Modes.begin(), Description.Modes.end(), Turned) == Description.Modes.end())
            {
                Description.Modes.push_back(Turned);
            }
        }
    }
    RememberDescription(Description);

    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IndirectMonitorContextWrapper);
    Attr.EvtCleanupCallback = [](WDFOBJECT Object)
    {
        auto* pContext = WdfObjectGet_IndirectMonitorContextWrapper(Object);
        if (pContext)
        {
            pContext->Cleanup();
        }
    };

    IDDCX_MONITOR_INFO MonitorInfo = {};
    MonitorInfo.Size = sizeof(MonitorInfo);
    MonitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    MonitorInfo.ConnectorIndex = 0;
    MonitorInfo.MonitorContainerId = m_ContainerId;

    MonitorInfo.MonitorDescription.Size = sizeof(MonitorInfo.MonitorDescription);
    MonitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    MonitorInfo.MonitorDescription.DataSize = (UINT) Description.Edid.size();
    MonitorInfo.MonitorDescription.pData = Description.Edid.data();

    IDARG_IN_MONITORCREATE MonitorCreate = {};
    MonitorCreate.ObjectAttributes = &Attr;
    MonitorCreate.pMonitorInfo = &MonitorInfo;

    // Create a monitor object with the specified monitor descriptor
    IDARG_OUT_MONITORCREATE MonitorCreateOut;
    NTSTATUS Status = IddCxMonitorCreate(m_Adapter, &MonitorCreate, &MonitorCreateOut);
    if (!NT_SUCCESS(Status))
    {
        Gud::Log("IddCxMonitorCreate failed 0x%08x", Status);
        return;
    }

    // Create a new monitor context object and attach it to the Idd monitor object
    auto* pMonitorContextWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorCreateOut.MonitorObject);
    pMonitorContextWrapper->pContext = new IndirectMonitorContext(m_Session, CurrentModes);

    // Tell the OS that the monitor has been plugged in
    IDARG_OUT_MONITORARRIVAL ArrivalOut;
    Status = IddCxMonitorArrival(MonitorCreateOut.MonitorObject, &ArrivalOut);
    Gud::Log("IddCxMonitorArrival 0x%08x, %u desktop mode(s), preferred %ux%u", Status, (unsigned) CurrentModes.size(),
        Description.Modes[Description.PreferredMode].Width, Description.Modes[Description.PreferredMode].Height);
    if (NT_SUCCESS(Status))
    {
        m_Monitor = MonitorCreateOut.MonitorObject;
    }
    else
    {
        WdfObjectDelete(MonitorCreateOut.MonitorObject);
    }
}

void IndirectDeviceContext::CommitModes(const IDARG_IN_COMMITMODES* pInArgs)
{
    // Display modes are set together with the first image. Here only switching off has to be handled.
    for (UINT i = 0; i < pInArgs->PathCount; i++)
    {
        const bool Active = (pInArgs->pPaths[i].Flags & IDDCX_PATH_FLAGS_ACTIVE) != 0;
        const auto& Signal = pInArgs->pPaths[i].TargetVideoSignalInfo;
        Gud::Log("commit: %s %ux%u", Active ? "active" : "inactive", Signal.activeSize.cx, Signal.activeSize.cy);
        if (!Active && m_Session)
        {
            m_Session->Display.Disable();
        }
    }
}

#pragma endregion

#pragma region IndirectMonitorContext

IndirectMonitorContext::IndirectMonitorContext(shared_ptr<GudSession> Session, vector<Gud::DesktopMode> Modes) :
    m_Session(Session), m_Modes(Modes)
{
}

IndirectMonitorContext::~IndirectMonitorContext()
{
    m_ProcessingThread.reset();
}

vector<Gud::DesktopMode> IndirectMonitorContext::Modes()
{
    lock_guard<mutex> Guard(m_ModesLock);
    return m_Modes;
}

void IndirectMonitorContext::SetModes(const vector<Gud::DesktopMode>& Modes)
{
    lock_guard<mutex> Guard(m_ModesLock);
    m_Modes = Modes;
}

void IndirectMonitorContext::AssignSwapChain(IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent)
{
    m_ProcessingThread.reset();

    auto Device = make_shared<Direct3DDevice>(RenderAdapter);
    const HRESULT hr = Device->Init();
    if (FAILED(hr))
    {
        // It's important to delete the swap-chain if D3D initialization fails, so that the OS knows to generate a new
        // swap-chain and try again.
        Gud::Log("D3D device failed 0x%08x", hr);
        WdfObjectDelete(SwapChain);
    }
    else
    {
        // Create a new swap-chain processing thread
        m_ProcessingThread.reset(new SwapChainProcessor(SwapChain, Device, NewFrameEvent, m_Session));
    }
}

void IndirectMonitorContext::UnassignSwapChain()
{
    // Stop processing the last swap-chain
    m_ProcessingThread.reset();
}

#pragma endregion

#pragma region DDI Callbacks

_Use_decl_annotations_
NTSTATUS GudAdapterInitFinished(IDDCX_ADAPTER AdapterObject, const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs)
{
    // This is called when the OS has finished setting up the adapter for use by the IddCx driver. It's now possible
    // to report attached monitors.
    Gud::Log("adapter init finished 0x%08x", pInArgs->AdapterInitStatus);
    if (NT_SUCCESS(pInArgs->AdapterInitStatus))
    {
        WdfObjectGet_IndirectDeviceContextWrapper(AdapterObject)->pContext->AdapterReady();
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GudAdapterCommitModes(IDDCX_ADAPTER AdapterObject, const IDARG_IN_COMMITMODES* pInArgs)
{
    WdfObjectGet_IndirectDeviceContextWrapper(AdapterObject)->pContext->CommitModes(pInArgs);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GudParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* pInArgs, IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs)
{
    const auto* pEdid = static_cast<const uint8_t*>(pInArgs->MonitorDescription.pData);
    const size_t EdidSize = pInArgs->MonitorDescription.DataSize;

    lock_guard<mutex> Guard(s_DescriptionLock);
    for (const auto& Known : s_Descriptions)
    {
        if (Known.Edid.size() != EdidSize || memcmp(Known.Edid.data(), pEdid, EdidSize) != 0)
        {
            continue;
        }

        pOutArgs->MonitorModeBufferOutputCount = (UINT) Known.Modes.size();
        if (pInArgs->MonitorModeBufferInputCount < Known.Modes.size())
        {
            // Return success if there was no buffer, since the caller was only asking for a count of modes
            return (pInArgs->MonitorModeBufferInputCount > 0) ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
        }

        for (size_t i = 0; i < Known.Modes.size(); i++)
        {
            pInArgs->pMonitorModes[i] = CreateIddCxMonitorMode(Known.Modes[i], IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR);
        }
        pOutArgs->PreferredMonitorModeIdx = (UINT) Known.PreferredMode;
        return STATUS_SUCCESS;
    }

    // This EDID does not belong to the monitors we reported earlier
    return STATUS_INVALID_PARAMETER;
}

_Use_decl_annotations_
NTSTATUS GudMonitorGetDefaultModes(IDDCX_MONITOR MonitorObject, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs, IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs)
{
    UNREFERENCED_PARAMETER(MonitorObject);
    UNREFERENCED_PARAMETER(pInArgs);
    UNREFERENCED_PARAMETER(pOutArgs);

    // Only called for monitors without EDID. Devices that have none get a generated one (Gud::BuildEdid).
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
NTSTATUS GudMonitorQueryModes(IDDCX_MONITOR MonitorObject, const IDARG_IN_QUERYTARGETMODES* pInArgs, IDARG_OUT_QUERYTARGETMODES* pOutArgs)
{
    // The OS offers the intersection of monitor modes and target modes. Both are the same, except that the monitor
    // description of a phone also contains the other orientation.
    const auto Modes = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject)->pContext->Modes();

    pOutArgs->TargetModeBufferOutputCount = (UINT) Modes.size();
    if (pInArgs->TargetModeBufferInputCount >= Modes.size())
    {
        for (size_t i = 0; i < Modes.size(); i++)
        {
            pInArgs->pTargetModes[i] = CreateIddCxTargetMode(Modes[i]);
        }
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GudMonitorAssignSwapChain(IDDCX_MONITOR MonitorObject, const IDARG_IN_SETSWAPCHAIN* pInArgs)
{
    auto* pMonitorContextWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
    pMonitorContextWrapper->pContext->AssignSwapChain(pInArgs->hSwapChain, pInArgs->RenderAdapterLuid, pInArgs->hNextSurfaceAvailable);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GudMonitorUnassignSwapChain(IDDCX_MONITOR MonitorObject)
{
    auto* pMonitorContextWrapper = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
    pMonitorContextWrapper->pContext->UnassignSwapChain();
    return STATUS_SUCCESS;
}

#pragma endregion
