# win-fastboot-winusb.ps1 - give a fastboot device Windows' built-in WinUSB
# "ADB Device" driver the moment it appears, then optionally run fastboot.
#
# Some bootloaders (Sony s1boot on the Xperia TX, USB ID 0FCE:0DDE) are not
# listed in any signed fastboot driver, and leave fastboot mode after about
# 16 seconds if nothing talks to them, which is too short to pick a driver by
# hand in Device Manager. Windows' own winusb.inf has an "ADB Device" model
# that registers the Android USB interface GUID that fastboot.exe looks for.
# This script waits for the device and installs that signed in-box driver on
# it through SetupAPI, the same thing Device Manager's "Have Disk" does.
#
# Run it in an administrator PowerShell:
#   powershell -ExecutionPolicy Bypass -File tools\win-fastboot-winusb.ps1 `
#       -FastbootArgs 'boot','build\armv7-debug\lt29i\probe.elf'
# then put the phone in fastboot mode. Windows remembers the driver for this
# device afterwards, so later runs of fastboot need no script.
#
# -DryRun lists the driver it would pick for any present device matching
# -HardwareId without installing anything (no administrator rights needed).
# -SelfTest checks that the driver model is found, with no device present.

param(
    [string]$HardwareId = 'VID_0FCE&PID_0DDE',
    [string[]]$FastbootArgs = @(),
    [string]$Fastboot = "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Google.PlatformTools_Microsoft.Winget.Source_8wekyb3d8bbwe\platform-tools\fastboot.exe",
    [int]$TimeoutSeconds = 600,
    [switch]$DryRun,
    [switch]$SelfTest
)

$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class MosWinUsb {
    [StructLayout(LayoutKind.Sequential)]
    public struct SP_DEVINFO_DATA {
        public uint cbSize; public Guid ClassGuid; public uint DevInst; public IntPtr Reserved;
    }
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct SP_DEVINSTALL_PARAMS {
        public uint cbSize; public uint Flags; public uint FlagsEx;
        public IntPtr hwndParent; public IntPtr InstallMsgHandler; public IntPtr InstallMsgHandlerContext;
        public IntPtr FileQueue; public UIntPtr ClassInstallReserved; public uint Reserved;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string DriverPath;
    }
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct SP_DRVINFO_DATA {
        public uint cbSize; public uint DriverType; public UIntPtr Reserved;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Description;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string MfgName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string ProviderName;
        public long DriverDate; public ulong DriverVersion;
    }

    const uint DIGCF_PRESENT = 0x2, DIGCF_ALLCLASSES = 0x4;
    const uint SPDRP_HARDWAREID = 0x1, SPDRP_CLASSGUID = 0x8;
    static readonly Guid GUID_USBDEVICE = new Guid("88BAE032-5A81-49f0-BC3D-A4FF138216D6");
    const uint SPDIT_CLASSDRIVER = 0x1;
    const uint DI_ENUMSINGLEINF = 0x00010000;
    const uint DI_FLAGSEX_ALLOWEXCLUDEDDRVS = 0x00000800;
    const uint DIIDFLAG_NOFINISHINSTALLUI = 0x2;

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr SetupDiGetClassDevsW(IntPtr guid, string enumerator, IntPtr hwnd, uint flags);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiEnumDeviceInfo(IntPtr set, uint index, ref SP_DEVINFO_DATA did);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceRegistryPropertyW(IntPtr set, ref SP_DEVINFO_DATA did, uint prop,
        out uint type, byte[] buf, uint size, out uint need);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref SP_DEVINFO_DATA did, uint prop,
        byte[] buf, uint size);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid guid, IntPtr hwnd);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiCreateDeviceInfoW(IntPtr set, string name, ref Guid guid, string desc,
        IntPtr hwnd, uint flags, ref SP_DEVINFO_DATA did);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceInstanceIdW(IntPtr set, ref SP_DEVINFO_DATA did,
        StringBuilder id, int size, out int need);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceInstallParamsW(IntPtr set, ref SP_DEVINFO_DATA did, ref SP_DEVINSTALL_PARAMS p);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiSetDeviceInstallParamsW(IntPtr set, ref SP_DEVINFO_DATA did, ref SP_DEVINSTALL_PARAMS p);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiBuildDriverInfoList(IntPtr set, ref SP_DEVINFO_DATA did, uint type);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiEnumDriverInfoW(IntPtr set, ref SP_DEVINFO_DATA did, uint type, uint index, ref SP_DRVINFO_DATA d);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiSetSelectedDriverW(IntPtr set, ref SP_DEVINFO_DATA did, ref SP_DRVINFO_DATA d);
    [DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool DiInstallDevice(IntPtr hwnd, IntPtr set, ref SP_DEVINFO_DATA did, ref SP_DRVINFO_DATA d,
        uint flags, out bool reboot);

    static string HardwareIds(IntPtr set, ref SP_DEVINFO_DATA did) {
        byte[] buf = new byte[4096]; uint type, need;
        if (!SetupDiGetDeviceRegistryPropertyW(set, ref did, SPDRP_HARDWAREID, out type, buf, (uint)buf.Length, out need))
            return "";
        return Encoding.Unicode.GetString(buf, 0, (int)Math.Min(need, (uint)buf.Length)).Replace('\0', ' ');
    }

    static SP_DRVINFO_DATA Pick(IntPtr set, ref SP_DEVINFO_DATA did, string inf, string model) {
        SP_DEVINSTALL_PARAMS p = new SP_DEVINSTALL_PARAMS();
        p.cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVINSTALL_PARAMS));
        if (!SetupDiGetDeviceInstallParamsW(set, ref did, ref p))
            throw new Exception("SetupDiGetDeviceInstallParams failed: " + Marshal.GetLastWin32Error());
        p.Flags |= DI_ENUMSINGLEINF;
        p.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
        p.DriverPath = inf;
        if (!SetupDiSetDeviceInstallParamsW(set, ref did, ref p))
            throw new Exception("SetupDiSetDeviceInstallParams failed: " + Marshal.GetLastWin32Error());
        if (!SetupDiBuildDriverInfoList(set, ref did, SPDIT_CLASSDRIVER))
            throw new Exception("SetupDiBuildDriverInfoList failed: " + Marshal.GetLastWin32Error());

        SP_DRVINFO_DATA d = new SP_DRVINFO_DATA();
        d.cbSize = (uint)Marshal.SizeOf(typeof(SP_DRVINFO_DATA));
        bool found = false;
        StringBuilder seen = new StringBuilder();
        for (uint j = 0; SetupDiEnumDriverInfoW(set, ref did, SPDIT_CLASSDRIVER, j, ref d); j++) {
            seen.Append("[" + d.Description + "] ");
            if (d.Description == model) { found = true; break; }
        }
        if (!found) throw new Exception("model '" + model + "' not in " + inf + "; saw " + seen);
        return d;
    }

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceInstallParamsW(IntPtr set, IntPtr did, ref SP_DEVINSTALL_PARAMS p);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiSetDeviceInstallParamsW(IntPtr set, IntPtr did, ref SP_DEVINSTALL_PARAMS p);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiBuildDriverInfoList(IntPtr set, IntPtr did, uint type);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiEnumDriverInfoW(IntPtr set, IntPtr did, uint type, uint index, ref SP_DRVINFO_DATA d);

    // Checks, with no device and no administrator rights, that winusb.inf's
    // model is found in the USBDevice class driver list.
    public static string SelfTest(string inf, string model) {
        Guid g = GUID_USBDEVICE;
        IntPtr set = SetupDiCreateDeviceInfoList(ref g, IntPtr.Zero);
        if (set == new IntPtr(-1)) throw new Exception("SetupDiCreateDeviceInfoList failed: " + Marshal.GetLastWin32Error());
        try {
            SP_DEVINSTALL_PARAMS p = new SP_DEVINSTALL_PARAMS();
            p.cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVINSTALL_PARAMS));
            if (!SetupDiGetDeviceInstallParamsW(set, IntPtr.Zero, ref p))
                throw new Exception("SetupDiGetDeviceInstallParams failed: " + Marshal.GetLastWin32Error());
            p.Flags |= DI_ENUMSINGLEINF;
            p.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
            p.DriverPath = inf;
            if (!SetupDiSetDeviceInstallParamsW(set, IntPtr.Zero, ref p))
                throw new Exception("SetupDiSetDeviceInstallParams failed: " + Marshal.GetLastWin32Error());
            if (!SetupDiBuildDriverInfoList(set, IntPtr.Zero, SPDIT_CLASSDRIVER))
                throw new Exception("SetupDiBuildDriverInfoList failed: " + Marshal.GetLastWin32Error());
            SP_DRVINFO_DATA d = new SP_DRVINFO_DATA();
            d.cbSize = (uint)Marshal.SizeOf(typeof(SP_DRVINFO_DATA));
            StringBuilder seen = new StringBuilder();
            for (uint j = 0; SetupDiEnumDriverInfoW(set, IntPtr.Zero, SPDIT_CLASSDRIVER, j, ref d); j++) {
                seen.Append("[" + d.Description + "] ");
                if (d.Description == model)
                    return "self-test: found '" + d.Description + "' (" + d.ProviderName + ") in " + inf;
            }
            throw new Exception("model '" + model + "' not found; saw " + seen + " (error " + Marshal.GetLastWin32Error() + ")");
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }

    // Returns null if no present device matches; otherwise a status line.
    // install=false only reports what would be picked.
    public static string Run(string hwid, string inf, string model, bool install) {
        IntPtr set = SetupDiGetClassDevsW(IntPtr.Zero, "USB", IntPtr.Zero, DIGCF_PRESENT | DIGCF_ALLCLASSES);
        if (set == new IntPtr(-1)) throw new Exception("SetupDiGetClassDevs failed: " + Marshal.GetLastWin32Error());
        try {
            for (uint i = 0; ; i++) {
                SP_DEVINFO_DATA did = new SP_DEVINFO_DATA();
                did.cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
                if (!SetupDiEnumDeviceInfo(set, i, ref did)) return null;
                if (HardwareIds(set, ref did).IndexOf(hwid, StringComparison.OrdinalIgnoreCase) < 0) continue;

                StringBuilder id = new StringBuilder(512); int need;
                SetupDiGetDeviceInstanceIdW(set, ref did, id, id.Capacity, out need);

                if (did.ClassGuid == Guid.Empty && install) {
                    // A device with no driver has no setup class; give it WinUSB's
                    // (USBDevice) so the class driver list below includes winusb.inf.
                    byte[] g = Encoding.Unicode.GetBytes(GUID_USBDEVICE.ToString("B") + "\0");
                    if (!SetupDiSetDeviceRegistryPropertyW(set, ref did, SPDRP_CLASSGUID, g, (uint)g.Length))
                        throw new Exception("setting the device class failed: " + Marshal.GetLastWin32Error());
                }
                SP_DRVINFO_DATA d = Pick(set, ref did, inf, model);
                if (!install) return "would install '" + d.Description + "' (" + d.ProviderName + ") on " + id;

                if (!SetupDiSetSelectedDriverW(set, ref did, ref d))
                    throw new Exception("SetupDiSetSelectedDriver failed: " + Marshal.GetLastWin32Error());
                bool reboot;
                if (!DiInstallDevice(IntPtr.Zero, set, ref did, ref d, DIIDFLAG_NOFINISHINSTALLUI, out reboot))
                    throw new Exception("DiInstallDevice failed: " + Marshal.GetLastWin32Error());
                return "installed '" + d.Description + "' on " + id + (reboot ? " (Windows asks for a reboot)" : "");
            }
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@

$inf = Join-Path $env:windir 'INF\winusb.inf'
$model = 'ADB Device'

if ($SelfTest) { [MosWinUsb]::SelfTest($inf, $model); return }

if ($DryRun) {
    $r = [MosWinUsb]::Run($HardwareId, $inf, $model, $false)
    if ($r) { $r } else { "no present USB device matches $HardwareId" }
    return
}

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw 'Run this in an administrator PowerShell (installing a driver needs it).' }

Write-Host "Waiting for $HardwareId (put the phone in fastboot mode now)..."
$deadline = (Get-Date).AddSeconds($TimeoutSeconds)
$result = $null
while (-not $result) {
    if ((Get-Date) -gt $deadline) { throw "Timed out after $TimeoutSeconds s." }
    try { $result = [MosWinUsb]::Run($HardwareId, $inf, $model, $true) }
    catch { Write-Host "  attempt failed: $($_.Exception.Message)"; Start-Sleep -Milliseconds 500 }
    if (-not $result) { Start-Sleep -Milliseconds 150 }
}
Write-Host $result

# "powershell -File" from cmd.exe passes 'a','b' as one string: split it.
if ($FastbootArgs.Count -eq 1 -and $FastbootArgs[0] -match ',') {
    $FastbootArgs = @($FastbootArgs[0] -split ',' | ForEach-Object { $_.Trim().Trim("'").Trim('"') })
}
if ($FastbootArgs.Count -gt 0) {
    Write-Host "fastboot $($FastbootArgs -join ' ')"
    & $Fastboot @FastbootArgs
}
