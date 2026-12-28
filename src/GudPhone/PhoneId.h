#pragma once

// Decides by the PnP instance id which phone a USB device is. Tested in ..\GudTest.

#include <cwctype>
#include <string>
#include <vector>

namespace GudPhone
{
    inline std::wstring Upper(std::wstring s)
    {
        for (wchar_t& c : s) { c = (wchar_t) towupper(c); }
        return s;
    }

    /// Function of a composite device. The serial number is then in the id of its parent.
    inline bool IsFunction(const std::wstring& InstanceId) { return Upper(InstanceId).find(L"&MI_") != std::wstring::npos; }

    /// Already switched. Doing it again would never end.
    inline bool IsAccessory(const std::wstring& InstanceId) { return Upper(InstanceId).rfind(L"USB\\VID_18D1&PID_2D0", 0) == 0; }

    /// USB\VID_05F9&PID_0422\A1B2C3D4 -> A1B2C3D4. Empty if Windows made up the last part because there is no serial number.
    inline std::wstring Serial(const std::wstring& InstanceId)
    {
        const size_t First = InstanceId.find(L'\\');
        const size_t Last = InstanceId.rfind(L'\\');
        if (Upper(InstanceId).rfind(L"USB\\VID_", 0) != 0 || Last == First || IsFunction(InstanceId)) { return {}; }
        const std::wstring Result = Upper(InstanceId.substr(Last + 1));
        return Result.find(L'&') == std::wstring::npos ? Result : std::wstring();
    }

    struct Candidate
    {
        std::wstring Path;   // to switch it, empty as long as Windows uses it for files
        std::wstring Serial, Name;
        std::wstring FilesId; // instance id of the part that Windows uses for files
    };

    /// A phone with USB debugging shows up twice, for files and for debugging. The latter is enough to switch it.
    inline void Add(std::vector<Candidate>& List, const Candidate& New)
    {
        for (auto& c : List)
        {
            if (c.Serial != New.Serial) { continue; }
            if (c.Path.empty()) { c.Path = New.Path; }
            if (c.FilesId.empty()) { c.FilesId = New.FilesId; }
            return;
        }
        List.push_back(New);
    }

    /// Only a plain USB device or function may get another driver. Checked again with administrator rights.
    inline bool MayAssign(const std::wstring& InstanceId)
    {
        return Upper(InstanceId).rfind(L"USB\\VID_", 0) == 0 && !IsAccessory(InstanceId) && InstanceId.find(L'"') == std::wstring::npos;
    }
}
