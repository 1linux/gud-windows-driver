// Notification area program for Android phones and tablets as displays.
//
// - Asks once per phone whether it should be a display, and from then on switches it to accessory mode when it is plugged
//   in. The GUD app starts there and the display driver takes over.
// - Lets the desktop follow when a phone is turned. The driver can only change the signal, not the desktop.
//
// Switching needs the WinUSB driver. With USB debugging Windows gives it to the phone, otherwise Windows uses the phone for
// files and nobody else can reach it. Then this program assigns the driver of GudPhone.inf to that phone, once and with
// administrator rights ("/bind", "/restore"). Commands are only sent to phones the user has chosen, other USB devices could
// misunderstand them. The installer copies this program and starts it with Windows.

#include <windows.h>
#include <initguid.h>
#include <cfgmgr32.h>
#include <commctrl.h>
#include <devpkey.h>
#include <newdev.h>
#include <regstr.h>
#include <setupapi.h>
#include <shellapi.h>
#include <usbiodef.h>
#include <usbioctl.h>
#include <winusb.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "PhoneId.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winusb.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using GudPhone::Candidate;
using std::vector;
using std::wstring;

// Interface class of the Android debug bridge
DEFINE_GUID(GUID_ADB, 0xf72fe0d4, 0xcbcb, 0x407d, 0x88, 0x14, 0x9e, 0xd6, 0x73, 0xd0, 0xdd, 0x6b);

// Phones with our driver, as in GudPhone.inf
DEFINE_GUID(GUID_CHOSEN, 0xb86c04c8, 0x27bf, 0x4c37, 0xa5, 0x56, 0x5a, 0x1b, 0x3d, 0xf2, 0xe2, 0xc2);
// Everything that Windows uses for files: phones without USB debugging, but cameras too
DEFINE_GUID(GUID_FILES, 0x6ac27878, 0xa6fa, 0x4155, 0xba, 0x85, 0xf9, 0x8f, 0x49, 0x1d, 0x4f, 0x33);

// The app's manifest names the first two and the version (index 3)
static const char* const s_Strings[] = { "gud-aoa", "GUD Display", "GUD display over Android accessory", "1",
    "https://github.com/1linux/gud-android/releases/latest", "1" }; // Android offers this address if the app is missing

static const wchar_t s_Class[] = L"GudPhone";
static const wchar_t s_PhonesKey[] = L"Software\\GudUsbDisplay\\Phones"; // name: serial number, value: Choice
static const wchar_t s_NamesKey[] = L"Software\\GudUsbDisplay\\Names";
static const wchar_t s_DriversKey[] = L"Software\\GudUsbDisplay\\Drivers"; // name: instance id with our driver, value: serial number
static constexpr ULONGLONG RETRY_MS = 8000;
static constexpr UINT FIT_INTERVAL_MS = 500;
static constexpr UINT SETTLE_MS = 1500; // the parts of a phone arrive one after the other

enum : UINT { WM_TRAY = WM_APP, WM_ARRIVED, WM_REMOVED, WM_BUSY };
enum : UINT { ID_EXIT = 1, ID_PHONE = 100 };
enum : UINT_PTR { TIMER_FIT = 1, TIMER_ASK };
enum Choice : DWORD { CHOICE_NONE = 0, CHOICE_DISPLAY = 1, CHOICE_LEAVE = 2 };

static HWND s_hWindow;
static std::atomic<bool> s_Installing; // Windows is still busy with the phone, do not switch it

static const wchar_t* Text(const wchar_t* pGerman, const wchar_t* pEnglish)
{
    static const bool German = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    return German ? pGerman : pEnglish;
}

#pragma region Phones

static wstring InstanceId(DEVINST Device)
{
    wchar_t Id[MAX_DEVICE_ID_LEN] = {};
    return CM_Get_Device_IDW(Device, Id, ARRAYSIZE(Id), 0) == CR_SUCCESS ? Id : L"";
}

/// Our interface alone proves nothing: it stays when Windows changes the driver back
static bool HasOurDriver(DEVINST Device)
{
    wchar_t Provider[64] = {};
    ULONG Size = sizeof(Provider) - sizeof(wchar_t);
    DEVPROPTYPE Type;
    return CM_Get_DevNode_PropertyW(Device, &DEVPKEY_Device_DriverProvider, &Type, reinterpret_cast<BYTE*>(Provider), &Size, 0) == CR_SUCCESS && !wcscmp(Provider, L"GUD USB Display");
}

static void FindPhones(const GUID& Interface, vector<Candidate>& Result)
{
    const HDEVINFO Set = SetupDiGetClassDevsW(&Interface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (Set == INVALID_HANDLE_VALUE) { return; }
    SP_DEVICE_INTERFACE_DATA Data = { sizeof(Data) };
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(Set, nullptr, &Interface, i, &Data); i++)
    {
        DWORD Size = 0;
        SetupDiGetDeviceInterfaceDetailW(Set, &Data, nullptr, 0, &Size, nullptr);
        if (Size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) { continue; }
        vector<BYTE> Buffer(Size);
        auto* pDetail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(Buffer.data());
        SP_DEVINFO_DATA Info = { sizeof(Info) };
        pDetail->cbSize = sizeof(*pDetail);
        if (!SetupDiGetDeviceInterfaceDetailW(Set, &Data, pDetail, Size, nullptr, &Info)) { continue; }

        DEVINST Device = Info.DevInst;
        const wstring Id = InstanceId(Device);
        if (GudPhone::IsFunction(Id)) { CM_Get_Parent(&Device, Info.DevInst, 0); }
        const wstring WholeId = InstanceId(Device);
        const wstring Serial = GudPhone::Serial(WholeId);
        if (GudPhone::IsAccessory(WholeId) || Serial.empty() || (Interface == GUID_CHOSEN && !HasOurDriver(Info.DevInst))) { continue; }

        wchar_t Name[128] = {};
        ULONG NameSize = sizeof(Name) - sizeof(wchar_t);
        DEVPROPTYPE Type;
        if (CM_Get_DevNode_PropertyW(Device, &DEVPKEY_Device_BusReportedDeviceDesc, &Type, reinterpret_cast<BYTE*>(Name), &NameSize, 0) != CR_SUCCESS) { Name[0] = 0; }
        const bool Files = Interface == GUID_FILES;
        GudPhone::Add(Result, { Files ? L"" : pDetail->DevicePath, Serial, Name[0] ? Name : L"Android", Files ? Id : L"" });
    }
    SetupDiDestroyDeviceInfoList(Set);
}

/// Phones that are not in accessory mode. Does not open them.
static vector<Candidate> FindPhones()
{
    vector<Candidate> Result;
    for (const GUID* pInterface : { &GUID_CHOSEN, &GUID_ADB, &GUID_FILES }) { FindPhones(*pInterface, Result); }
    return Result;
}

class Phone
{
public:
    explicit Phone(const wstring& Path)
    {
        m_hFile = CreateFileW(Path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (m_hFile == INVALID_HANDLE_VALUE || !WinUsb_Initialize(m_hFile, &m_hUsb)) { m_hUsb = nullptr; }
    }
    ~Phone()
    {
        if (m_hUsb) { WinUsb_Free(m_hUsb); }
        if (m_hFile != INVALID_HANDLE_VALUE) { CloseHandle(m_hFile); }
    }
    Phone(const Phone&) = delete;
    Phone& operator=(const Phone&) = delete;

    bool Open() const { return m_hUsb != nullptr; }

    bool Control(BYTE RequestType, BYTE Request, USHORT Index, void* pData, USHORT Size)
    {
        WINUSB_SETUP_PACKET Packet = { RequestType, Request, 0, Index, Size };
        ULONG Got = 0;
        return WinUsb_ControlTransfer(m_hUsb, Packet, static_cast<BYTE*>(pData), Size, &Got, nullptr) && Got == Size;
    }

private:
    HANDLE m_hFile = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE m_hUsb = nullptr;
};

static bool Switch(const Candidate& c)
{
    Phone p(c.Path);
    USHORT Version = 0;
    if (!p.Open() || !p.Control(0xC0, 51, 0, &Version, sizeof(Version)) || Version < 1) { return false; }
    for (USHORT i = 0; i < ARRAYSIZE(s_Strings); i++)
    {
        std::string s = s_Strings[i]; // WinUSB refuses read-only memory, even for sending
        if (!p.Control(0x40, 52, i, s.data(), (USHORT) (s.size() + 1))) { return false; }
    }
    p.Control(0x40, 53, 0, nullptr, 0); // the phone may be gone before it confirms
    return true;
}

#pragma endregion

/// The phone while it is a display, 0 if it is not
static DEVINST FindAccessory(const wstring& Serial)
{
    for (const wchar_t* pProduct : { L"2D00", L"2D01" })
    {
        DEVINST Device;
        wstring Id = wstring(L"USB\\VID_18D1&PID_") + pProduct + L"\\" + Serial;
        if (CM_Locate_DevNodeW(&Device, Id.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) { return Device; }
    }
    return 0;
}

#pragma region With administrator rights

/// The installer adds GudPhone.inf to the driver store, Windows names the copy oem<number>.inf. Returns the newest.
static wstring FindInf()
{
    wchar_t Folder[MAX_PATH];
    GetWindowsDirectoryW(Folder, MAX_PATH);
    wcscat_s(Folder, L"\\INF\\");
    wstring Result;
    ULONGLONG Newest = 0;
    WIN32_FIND_DATAW Found;
    const HANDLE hFind = FindFirstFileW((wstring(Folder) + L"oem*.inf").c_str(), &Found);
    if (hFind == INVALID_HANDLE_VALUE) { return Result; }
    do
    {
        const wstring Path = wstring(Folder) + Found.cFileName;
        wchar_t Catalog[64];
        GetPrivateProfileStringW(L"Version", L"CatalogFile", L"", Catalog, ARRAYSIZE(Catalog), Path.c_str());
        const ULONGLONG Time = (ULONGLONG) Found.ftCreationTime.dwHighDateTime << 32 | Found.ftCreationTime.dwLowDateTime;
        if (_wcsicmp(Catalog, L"GudPhone.cat") == 0 && Time >= Newest) { Result = Path; Newest = Time; }
    } while (FindNextFileW(hFind, &Found));
    FindClose(hFind);
    return Result;
}

static DWORD LastError() { const DWORD Error = GetLastError(); return Error ? Error : ERROR_GEN_FAILURE; }

/// Gives this one device our driver. Windows keeps it for this device, also when it is plugged in again.
static DWORD Bind(HDEVINFO Set, SP_DEVINFO_DATA& Info)
{
    const wstring Inf = FindInf();
    if (Inf.empty()) { return ERROR_FILE_NOT_FOUND; }
    SP_DEVINSTALL_PARAMS_W Params = { sizeof(Params) };
    if (!SetupDiGetDeviceInstallParamsW(Set, &Info, &Params)) { return LastError(); }
    Params.Flags |= DI_ENUMSINGLEINF;
    Params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    wcscpy_s(Params.DriverPath, Inf.c_str());
    SP_DRVINFO_DATA_W Driver = { sizeof(Driver) };
    BOOL Restart = FALSE;
    // The class list, because the id in our INF matches no device
    if (!SetupDiSetDeviceInstallParamsW(Set, &Info, &Params) || !SetupDiBuildDriverInfoList(Set, &Info, SPDIT_CLASSDRIVER)
        || !SetupDiEnumDriverInfoW(Set, &Info, SPDIT_CLASSDRIVER, 0, &Driver) || !DiInstallDevice(nullptr, Set, &Info, &Driver, 0, &Restart)) { return LastError(); }
    // With this mark, which stays if the phone disappears during the installation, Windows takes its own driver the next time
    DWORD Flags = 0;
    if (SetupDiGetDeviceRegistryPropertyW(Set, &Info, SPDRP_CONFIGFLAGS, nullptr, reinterpret_cast<BYTE*>(&Flags), sizeof(Flags), nullptr) && (Flags & CONFIGFLAG_REINSTALL))
    {
        Flags &= ~CONFIGFLAG_REINSTALL;
        if (!SetupDiSetDeviceRegistryPropertyW(Set, &Info, SPDRP_CONFIGFLAGS, reinterpret_cast<BYTE*>(&Flags), sizeof(Flags))) { return LastError(); }
    }
    return Restart ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
}

/// Forgets the device if it has our driver. Windows then sets it up again as if it was new.
static DWORD Restore(HDEVINFO Set, SP_DEVINFO_DATA& Info)
{
    if (!HasOurDriver(Info.DevInst)) { return ERROR_SUCCESS; }
    BOOL Restart = FALSE;
    if (!DiUninstallDevice(nullptr, Set, &Info, 0, &Restart)) { return LastError(); }
    return Restart ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
}

/// Like pulling the cable for a moment. Only this ends the accessory mode of a phone.
static bool Replug(const wstring& Serial)
{
    const DEVINST Device = FindAccessory(Serial);
    if (!Device) { return true; }
    ULONG Port = 0, Size = sizeof(Port);
    DEVPROPTYPE Type;
    DEVINST Hub;
    wchar_t Path[512] = {};
    if (CM_Get_DevNode_PropertyW(Device, &DEVPKEY_Device_Address, &Type, reinterpret_cast<BYTE*>(&Port), &Size, 0) != CR_SUCCESS || CM_Get_Parent(&Hub, Device, 0) != CR_SUCCESS) { return false; }
    wstring HubId = InstanceId(Hub);
    GUID HubClass = GUID_DEVINTERFACE_USB_HUB;
    if (CM_Get_Device_Interface_ListW(&HubClass, HubId.data(), Path, ARRAYSIZE(Path), CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !Path[0]) { return false; }
    const HANDLE hHub = CreateFileW(Path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hHub == INVALID_HANDLE_VALUE) { return false; }
    USB_CYCLE_PORT_PARAMS Cycle = { Port, 0 };
    DWORD Got = 0;
    const bool Sent = DeviceIoControl(hHub, IOCTL_USB_HUB_CYCLE_PORT, &Cycle, sizeof(Cycle), &Cycle, sizeof(Cycle), &Got, nullptr);
    CloseHandle(hHub);
    for (int i = 0; Sent && i < 30; i++)
    {
        if (!FindAccessory(Serial)) { return true; }
        Sleep(100);
    }
    return false;
}

/// Runs in the second process, started by Elevated
static int RunElevated(bool ToDisplay, int Count, wchar_t** pIds)
{
    DWORD Result = ERROR_SUCCESS;
    const wstring Serial = ToDisplay ? L"" : *pIds; // "/restore" starts with it
    if (!ToDisplay) { Count--; pIds++; }
    for (int i = 0; i < Count; i++)
    {
        if (!GudPhone::MayAssign(pIds[i])) { return ERROR_INVALID_PARAMETER; }
        const HDEVINFO Set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
        if (Set == INVALID_HANDLE_VALUE) { return (int) LastError(); }
        SP_DEVINFO_DATA Info = { sizeof(Info) };
        DWORD Error;
        if (SetupDiOpenDeviceInfoW(Set, pIds[i], nullptr, 0, &Info)) { Error = ToDisplay ? Bind(Set, Info) : Restore(Set, Info); }
        else { Error = ToDisplay ? LastError() : ERROR_SUCCESS; } // already forgotten
        SetupDiDestroyDeviceInfoList(Set);
        if (Error) { Result = Error; }
    }
    DEVINST Root;
    if (!ToDisplay && CM_Locate_DevNodeW(&Root, nullptr, 0) == CR_SUCCESS) { CM_Reenumerate_DevNode(Root, 0); }
    if (!Result && !ToDisplay && !Replug(Serial)) { return ERROR_SUCCESS_REBOOT_REQUIRED; }
    return (int) Result;
}

/// Shows the administrator prompt and waits
static DWORD Elevated(HWND hOwner, const wchar_t* pCommand, const vector<wstring>& Ids)
{
    wchar_t Self[MAX_PATH];
    GetModuleFileNameW(nullptr, Self, MAX_PATH);
    wstring Arguments = pCommand;
    for (const auto& Id : Ids) { Arguments += L" \"" + Id + L"\""; }
    SHELLEXECUTEINFOW Execute = { sizeof(Execute) };
    Execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    Execute.hwnd = hOwner; // must be in front, otherwise the prompt only blinks in the taskbar
    Execute.lpVerb = L"runas";
    Execute.lpFile = Self;
    Execute.lpParameters = Arguments.c_str();
    if (!ShellExecuteExW(&Execute)) { return LastError(); }
    if (!Execute.hProcess) { return ERROR_GEN_FAILURE; }
    DWORD Result = WAIT_TIMEOUT;
    if (WaitForSingleObject(Execute.hProcess, 120000) == WAIT_OBJECT_0) { GetExitCodeProcess(Execute.hProcess, &Result); }
    CloseHandle(Execute.hProcess);
    return Result;
}

#pragma endregion

#pragma region Settings

static DWORD GetChoice(const wstring& Serial)
{
    DWORD Value = CHOICE_NONE, Size = sizeof(Value);
    RegGetValueW(HKEY_CURRENT_USER, s_PhonesKey, Serial.c_str(), RRF_RT_REG_DWORD, nullptr, &Value, &Size);
    return Value;
}

static void SetChoice(const wstring& Serial, const wstring& Name, DWORD Value)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, s_PhonesKey, Serial.c_str(), REG_DWORD, &Value, sizeof(Value));
    if (!Name.empty()) { RegSetKeyValueW(HKEY_CURRENT_USER, s_NamesKey, Serial.c_str(), REG_SZ, Name.c_str(), (DWORD) ((Name.size() + 1) * sizeof(wchar_t))); }
}

static vector<Candidate> KnownPhones()
{
    vector<Candidate> Result;
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, s_PhonesKey, 0, KEY_READ, &hKey)) { return Result; }
    for (DWORD i = 0; i < 50; i++)
    {
        wchar_t Serial[256], Name[128] = L"Android";
        DWORD Length = ARRAYSIZE(Serial), Size = sizeof(Name);
        if (RegEnumValueW(hKey, i, Serial, &Length, nullptr, nullptr, nullptr, nullptr)) { break; }
        RegGetValueW(HKEY_CURRENT_USER, s_NamesKey, Serial, RRF_RT_REG_SZ, nullptr, Name, &Size);
        Result.push_back({ L"", Serial, Name });
    }
    RegCloseKey(hKey);
    return Result;
}

static void RememberDriver(const wstring& Id, const wstring& Serial)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, s_DriversKey, Id.c_str(), REG_SZ, Serial.c_str(), (DWORD) ((Serial.size() + 1) * sizeof(wchar_t)));
}

/// Devices that got our driver. A phone has several if its USB settings were changed.
static vector<wstring> RememberedDrivers(const wstring& Serial)
{
    vector<wstring> Result;
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, s_DriversKey, 0, KEY_READ, &hKey)) { return Result; }
    for (DWORD i = 0; i < 200; i++)
    {
        wchar_t Id[MAX_DEVICE_ID_LEN], Value[256] = {};
        DWORD Length = ARRAYSIZE(Id), Size = sizeof(Value) - sizeof(wchar_t);
        const LSTATUS Status = RegEnumValueW(hKey, i, Id, &Length, nullptr, nullptr, reinterpret_cast<BYTE*>(Value), &Size);
        if (Status == ERROR_NO_MORE_ITEMS) { break; }
        if (!Status && Serial == Value) { Result.push_back(Id); }
    }
    RegCloseKey(hKey);
    return Result;
}

#pragma endregion

#pragma region Notification area

static NOTIFYICONDATAW TrayIcon()
{
    NOTIFYICONDATAW Icon = { sizeof(Icon) };
    Icon.hWnd = s_hWindow;
    Icon.uID = 1;
    return Icon;
}

static void AddIcon()
{
    NOTIFYICONDATAW Icon = TrayIcon();
    Icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    Icon.uCallbackMessage = WM_TRAY;
    SHSTOCKICONINFO Stock = { sizeof(Stock) };
    Icon.hIcon = SUCCEEDED(SHGetStockIconInfo(SIID_DEVICECELLPHONE, SHGSI_ICON | SHGSI_SMALLICON, &Stock)) ? Stock.hIcon : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(Icon.szTip, Text(L"Handy als Bildschirm", L"Phone as a display"));
    Shell_NotifyIconW(NIM_ADD, &Icon);
}

static void Balloon(const wstring& Message)
{
    NOTIFYICONDATAW Icon = TrayIcon();
    Icon.uFlags = NIF_INFO;
    Icon.dwInfoFlags = NIIF_WARNING;
    wcscpy_s(Icon.szInfoTitle, Text(L"Handy als Bildschirm", L"Phone as a display"));
    wcsncpy_s(Icon.szInfo, Message.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &Icon);
}

#pragma endregion

/// Switches all chosen phones. adb wants them too and only one program can have a phone, so this must be quick.
static void SwitchChosen()
{
    static std::atomic<bool> s_Running, s_Again;
    if (s_Installing) { return; }
    s_Again = true;
    if (s_Running.exchange(true)) { return; }
    std::thread([]
    {
        while (s_Again.exchange(false))
        {
            const ULONGLONG Begin = GetTickCount64();
            for (bool Waiting = true; Waiting;)
            {
                Waiting = false;
                for (const auto& c : FindPhones()) { Waiting |= !c.Path.empty() && GetChoice(c.Serial) == CHOICE_DISPLAY && !Switch(c); }
                if (Waiting && GetTickCount64() - Begin > RETRY_MS) { PostMessageW(s_hWindow, WM_BUSY, 0, 0); break; }
                if (Waiting) { Sleep(30); }
            }
        }
        s_Running = false;
        if (s_Again) { SwitchChosen(); }
    }).detach();
}

/// Windows uses the phone for files, so it needs our driver first. False if the user refused the administrator prompt.
static bool AssignDriver(HWND hOwner, const Candidate& c)
{
    s_Installing = true;
    const DWORD Error = Elevated(hOwner, L"/bind", { c.FilesId });
    s_Installing = false;
    if (Error == ERROR_SUCCESS || Error == ERROR_SUCCESS_REBOOT_REQUIRED) { RememberDriver(c.FilesId, c.Serial); }
    if (Error == ERROR_SUCCESS || Error == ERROR_CANCELLED) { return Error == ERROR_SUCCESS; }
    Balloon(Error == ERROR_SUCCESS_REBOOT_REQUIRED ? Text(L"Bitte das Kabel kurz abziehen und wieder anstecken.", L"Please unplug the cable for a moment.")
        : Error == ERROR_FILE_NOT_FOUND ? Text(L"Der Treiber fehlt. Bitte install.cmd noch einmal starten.", L"The driver is missing. Please run install.cmd again.")
        : Text(L"Windows hat den Treiber nicht angenommen. Fehler ", L"Windows refused the driver. Error ") + std::to_wstring(Error));
    return true;
}

static std::set<wstring> s_Later; // asked since the phone was plugged in

static void ForgetUnplugged()
{
    const auto Phones = FindPhones();
    std::erase_if(s_Later, [&](const wstring& Serial) { return std::none_of(Phones.begin(), Phones.end(), [&](const Candidate& c) { return c.Serial == Serial; }); });
}

static void AskForNewPhones()
{
    static bool s_Asking = false;
    if (s_Asking) { return; }
    s_Asking = true;
    for (const auto& c : FindPhones())
    {
        // A chosen phone needs the driver again after a change of its USB settings
        const DWORD Choice = GetChoice(c.Serial);
        const bool NeedsDriver = c.Path.empty();
        if (Choice == CHOICE_LEAVE || (Choice == CHOICE_DISPLAY && !NeedsDriver) || !s_Later.insert(c.Serial).second) { continue; }
        const TASKDIALOG_BUTTON Buttons[] = {
            { CHOICE_DISPLAY + 100, NeedsDriver
                ? Text(L"Als Bildschirm verwenden\nBraucht die App GUD Display. Windows fragt einmal nach Administratorrechten und zeigt die Dateien des Geräts danach nicht mehr an.", L"Use as a display\nNeeds the GUD Display app. Windows asks for administrator rights once and does not show the files of the device any more.")
                : Text(L"Als Bildschirm verwenden\nDie App GUD Display muss auf dem Gerät installiert sein.", L"Use as a display\nNeeds the GUD Display app on the device.") },
            { CHOICE_LEAVE + 100, Text(L"Nicht umschalten\nZum Laden und für Dateien.", L"Leave as it is\nFor charging and files.") } };
        const wstring Content = c.Name + L" (" + c.Serial + L")\n" + Text(L"Die Auswahl gilt auch beim nächsten Anstecken. Ändern: Symbol neben der Uhr.", L"Also applies the next time. Change it with the icon next to the clock.");
        TASKDIALOGCONFIG Dialog = { sizeof(Dialog) };
        Dialog.hwndParent = nullptr;
        Dialog.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
        Dialog.pszWindowTitle = Text(L"Handy als Bildschirm", L"Phone as a display");
        Dialog.pszMainInstruction = Text(L"Handy oder Tablet als Bildschirm?", L"Phone or tablet as a display?");
        Dialog.pszContent = Content.c_str();
        Dialog.pszFooter = Text(L"App für das Gerät: github.com/1linux/gud-android/releases/latest", L"App for the device: github.com/1linux/gud-android/releases/latest");
        Dialog.cButtons = ARRAYSIZE(Buttons);
        Dialog.pButtons = Buttons;
        // A program in the background may not take the focus, but it may stay on top
        Dialog.lpCallbackData = reinterpret_cast<LONG_PTR>(&c);
        Dialog.pfCallback = [](HWND hDialog, UINT Notification, WPARAM wParam, LPARAM, LONG_PTR Data) -> HRESULT
        {
            const auto& Phone = *reinterpret_cast<const Candidate*>(Data);
            if (Notification == TDN_BUTTON_CLICKED && wParam == CHOICE_DISPLAY + 100 && Phone.Path.empty())
            {
                return AssignDriver(hDialog, Phone) ? S_OK : S_FALSE; // S_FALSE keeps the question open
            }
            if (Notification == TDN_CREATED)
            {
                SetWindowPos(hDialog, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
                SetForegroundWindow(hDialog);
                FLASHWINFO Flash = { sizeof(Flash), hDialog, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0 };
                FlashWindowEx(&Flash);
            }
            return S_OK;
        };
        int Button = 0;
        TaskDialogIndirect(&Dialog, &Button, nullptr, nullptr);
        if (Button == CHOICE_DISPLAY + 100 || Button == CHOICE_LEAVE + 100)
        {
            SetChoice(c.Serial, c.Name, (DWORD) Button - 100);
            if (Button == CHOICE_DISPLAY + 100) { SwitchChosen(); }
        }
    }
    s_Asking = false;
}

/// After a phone was turned, the driver offers only the new size, but Windows keeps the desktop and scales it.
static void FitDesktops()
{
    static std::map<wstring, ULONGLONG> s_Tried;
    DISPLAY_DEVICEW Adapter = { sizeof(Adapter) };
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &Adapter, 0); i++)
    {
        if (!(Adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) || wcscmp(Adapter.DeviceString, L"GUD USB Display")) { continue; }
        DEVMODEW Current = {}, Mode = {}, Offered = {};
        Current.dmSize = Mode.dmSize = sizeof(DEVMODEW);
        if (!EnumDisplaySettingsW(Adapter.DeviceName, ENUM_CURRENT_SETTINGS, &Current)) { continue; }
        bool Single = true;
        for (DWORD k = 0; EnumDisplaySettingsW(Adapter.DeviceName, k, &Mode); k++)
        {
            Single &= !Offered.dmPelsWidth || (Offered.dmPelsWidth == Mode.dmPelsWidth && Offered.dmPelsHeight == Mode.dmPelsHeight);
            Offered = Mode;
        }
        // Displays with a choice of sizes are none of our business
        if (!Single || !Offered.dmPelsWidth || (Offered.dmPelsWidth == Current.dmPelsWidth && Offered.dmPelsHeight == Current.dmPelsHeight)) { continue; }
        ULONGLONG& Tried = s_Tried[Adapter.DeviceName];
        if (Tried && GetTickCount64() - Tried < 5000) { continue; }
        Tried = GetTickCount64();
        Offered.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        ChangeDisplaySettingsExW(Adapter.DeviceName, &Offered, nullptr, CDS_UPDATEREGISTRY, nullptr);
    }
}

static void ShowMenu()
{
    const HMENU hMenu = CreatePopupMenu();
    const auto Known = KnownPhones();
    for (UINT i = 0; i < Known.size(); i++)
    {
        const wstring Item = Known[i].Name + L" (" + Known[i].Serial + L") " + Text(L"als Bildschirm", L"as a display");
        AppendMenuW(hMenu, MF_STRING | (GetChoice(Known[i].Serial) == CHOICE_DISPLAY ? MF_CHECKED : 0), ID_PHONE + i, Item.c_str());
    }
    if (Known.empty()) { AppendMenuW(hMenu, MF_STRING | MF_GRAYED, 0, Text(L"Noch kein Gerät angesteckt", L"No device so far")); }
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, ID_EXIT, Text(L"Beenden", L"Exit"));

    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(s_hWindow); // otherwise the menu stays open
    const UINT Id = (UINT) TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, s_hWindow, nullptr);
    DestroyMenu(hMenu);
    if (Id == ID_EXIT) { DestroyWindow(s_hWindow); }
    else if (Id >= ID_PHONE && Id - ID_PHONE < Known.size())
    {
        const wstring& Serial = Known[Id - ID_PHONE].Serial;
        const bool On = GetChoice(Serial) != CHOICE_DISPLAY;
        SetChoice(Serial, L"", On ? CHOICE_DISPLAY : CHOICE_LEAVE); // first, the phone soon arrives again
        if (On) { PostMessageW(s_hWindow, WM_ARRIVED, 0, 0); return; }

        auto Arguments = RememberedDrivers(Serial);
        if (Arguments.empty() && !FindAccessory(Serial)) { return; }
        Arguments.insert(Arguments.begin(), Serial);
        const DWORD Error = Elevated(s_hWindow, L"/restore", Arguments);
        if (Error && Error != ERROR_SUCCESS_REBOOT_REQUIRED)
        {
            SetChoice(Serial, L"", CHOICE_DISPLAY);
            if (Error != ERROR_CANCELLED) { Balloon(Text(L"Windows hat den Treiber nicht entfernt. Fehler ", L"Windows did not remove the driver. Error ") + std::to_wstring(Error)); }
            return;
        }
        for (size_t i = 1; i < Arguments.size(); i++) { RegDeleteKeyValueW(HKEY_CURRENT_USER, s_DriversKey, Arguments[i].c_str()); }
        if (Error) { Balloon(Text(L"Bitte das Kabel kurz abziehen und wieder anstecken.", L"Please unplug the cable for a moment.")); }
    }
}

static LRESULT CALLBACK WindowProc(HWND hWindow, UINT Message, WPARAM wParam, LPARAM lParam)
{
    static UINT s_TaskbarCreated;
    switch (Message)
    {
    case WM_CREATE:
        s_hWindow = hWindow;
        s_TaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        AddIcon();
        SetTimer(hWindow, TIMER_FIT, FIT_INTERVAL_MS, nullptr);
        PostMessageW(hWindow, WM_ARRIVED, 0, 0);
        return 0;
    case WM_ARRIVED:
        SwitchChosen();
        SetTimer(hWindow, TIMER_ASK, SETTLE_MS, nullptr);
        return 0;
    case WM_REMOVED:
        ForgetUnplugged();
        return 0;
    case WM_BUSY:
        Balloon(Text(L"Das Gerät ist von einem anderen Programm belegt, vermutlich adb. Bitte dieses beenden und das Kabel neu anstecken.",
            L"Another program uses the device, probably adb. Please end it and plug in the cable again."));
        return 0;
    case WM_TIMER:
        if (wParam == TIMER_FIT) { FitDesktops(); }
        else { KillTimer(hWindow, TIMER_ASK); AskForNewPhones(); }
        return 0;
    case WM_TRAY:
        if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_LBUTTONUP) { ShowMenu(); }
        return 0;
    case WM_DESTROY:
    {
        NOTIFYICONDATAW Icon = TrayIcon();
        Shell_NotifyIconW(NIM_DELETE, &Icon);
        PostQuitMessage(0);
        return 0;
    }
    }
    if (Message == s_TaskbarCreated && Message) { AddIcon(); return 0; }
    return DefWindowProcW(hWindow, Message, wParam, lParam);
}

static DWORD CALLBACK OnArrival(HCMNOTIFICATION, void*, CM_NOTIFY_ACTION Action, CM_NOTIFY_EVENT_DATA*, DWORD)
{
    if (Action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL)
    {
        SwitchChosen(); // at once, the window may be busy
        PostMessageW(s_hWindow, WM_ARRIVED, 0, 0);
    }
    else if (Action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) { PostMessageW(s_hWindow, WM_REMOVED, 0, 0); }
    return ERROR_SUCCESS;
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
    if (__argc > 2 && !wcscmp(__wargv[1], L"/bind")) { return RunElevated(true, __argc - 2, __wargv + 2); }
    if (__argc > 2 && !wcscmp(__wargv[1], L"/restore")) { return RunElevated(false, __argc - 2, __wargv + 2); }
    CreateMutexW(nullptr, FALSE, L"Local\\GudPhone");
    if (GetLastError() == ERROR_ALREADY_EXISTS) { return 0; }

    WNDCLASSW Class = {};
    Class.lpfnWndProc = WindowProc;
    Class.hInstance = hInstance;
    Class.lpszClassName = s_Class;
    RegisterClassW(&Class);
    if (!CreateWindowExW(0, s_Class, s_Class, 0, 0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr)) { return 1; }

    CM_NOTIFY_FILTER Filter = {};
    Filter.cbSize = sizeof(Filter);
    Filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    HCMNOTIFICATION hNotify[3] = {};
    const GUID* const pInterfaces[] = { &GUID_CHOSEN, &GUID_ADB, &GUID_FILES };
    for (int i = 0; i < 3; i++)
    {
        Filter.u.DeviceInterface.ClassGuid = *pInterfaces[i];
        if (CM_Register_Notification(&Filter, nullptr, OnArrival, &hNotify[i]) != CR_SUCCESS) { return 1; }
    }

    MSG Message;
    while (GetMessageW(&Message, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&Message);
        DispatchMessageW(&Message);
    }
    for (const HCMNOTIFICATION h : hNotify) { CM_Unregister_Notification(h); }
    return 0;
}
