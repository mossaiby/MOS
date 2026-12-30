# Boot a file from RAM over fastboot exactly as it is: `download:<size>`, the bytes in small
# pieces, then `boot`. Sony's 2012 bootloader (s1boot, e.g. the Xperia TX LT29i) stalls when
# fastboot.exe sends a larger image in one transfer; this sends it in 16 KiB pieces and does not
# rewrap what it sends. Nothing is written to the phone's storage. For MOS on the LT29i:
#
#   powershell -ExecutionPolicy Bypass -File tools\win-fastboot-raw.ps1 -TimeoutSeconds 3600 build\armv7-debug\lt29i\mos-boot.img
#
# It waits (up to -TimeoutSeconds) for the phone to appear in fastboot mode, so it can be started
# first. Needs the WinUSB fastboot driver (tools/win-fastboot-winusb.ps1) and no adb server running
# (adb opens the same interface). -Command sends one fastboot command instead, e.g. "getvar:version".
param(
    [Parameter(Position = 0)][string]$File,
    [string]$Command,
    [int]$TimeoutSeconds = 600,
    [int]$Chunk = 16384,
    [switch]$WaitGone
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class MosFastboot {
    [StructLayout(LayoutKind.Sequential)]
    struct SP_DEVICE_INTERFACE_DATA { public int cbSize; public Guid InterfaceClassGuid; public int Flags; public IntPtr Reserved; }
    [StructLayout(LayoutKind.Sequential)]
    struct WINUSB_PIPE_INFORMATION { public int PipeType; public byte PipeId; public ushort MaximumPacketSize; public byte Interval; }
    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    struct USB_INTERFACE_DESCRIPTOR { public byte bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting,
        bNumEndpoints, bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface; }

    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiGetClassDevsW(ref Guid g, IntPtr e, IntPtr h, int flags);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiEnumDeviceInterfaces(IntPtr set, IntPtr dev, ref Guid g, int i, ref SP_DEVICE_INTERFACE_DATA d);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiGetDeviceInterfaceDetailW(IntPtr set, ref SP_DEVICE_INTERFACE_DATA d, IntPtr detail, int size, out int need, IntPtr dev);
    [DllImport("setupapi.dll")]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr t);
    [DllImport("winusb.dll", SetLastError = true)]
    static extern bool WinUsb_Initialize(SafeFileHandle h, out IntPtr usb);
    [DllImport("winusb.dll")]
    static extern bool WinUsb_Free(IntPtr usb);
    [DllImport("winusb.dll", SetLastError = true)]
    static extern bool WinUsb_QueryInterfaceSettings(IntPtr usb, byte alt, out USB_INTERFACE_DESCRIPTOR d);
    [DllImport("winusb.dll", SetLastError = true)]
    static extern bool WinUsb_QueryPipe(IntPtr usb, byte alt, byte i, out WINUSB_PIPE_INFORMATION p);
    [DllImport("winusb.dll", SetLastError = true)]
    static extern bool WinUsb_SetPipePolicy(IntPtr usb, byte pipe, uint policy, uint len, ref uint val);
    [DllImport("winusb.dll", SetLastError = true)]
    static extern bool WinUsb_WritePipe(IntPtr usb, byte pipe, byte[] buf, int len, out int done, IntPtr ov);
    [DllImport("winusb.dll", SetLastError = true)]
    static extern bool WinUsb_ReadPipe(IntPtr usb, byte pipe, byte[] buf, int len, out int done, IntPtr ov);

    static Guid AdbGuid = new Guid("F72FE0D4-CBCB-407d-8814-9ED673D0DD6B");
    static SafeFileHandle file; static IntPtr usb; static byte pin, pout;

    public static string Open() {
        IntPtr set = SetupDiGetClassDevsW(ref AdbGuid, IntPtr.Zero, IntPtr.Zero, 0x12);  // PRESENT | DEVICEINTERFACE
        try {
            var d = new SP_DEVICE_INTERFACE_DATA(); d.cbSize = Marshal.SizeOf(d);
            for (int i = 0; SetupDiEnumDeviceInterfaces(set, IntPtr.Zero, ref AdbGuid, i, ref d); i++) {
                int need; SetupDiGetDeviceInterfaceDetailW(set, ref d, IntPtr.Zero, 0, out need, IntPtr.Zero);
                IntPtr buf = Marshal.AllocHGlobal(need);
                try {
                    Marshal.WriteInt32(buf, IntPtr.Size == 8 ? 8 : 6);
                    if (!SetupDiGetDeviceInterfaceDetailW(set, ref d, buf, need, out need, IntPtr.Zero)) continue;
                    string path = Marshal.PtrToStringUni(buf + 4);
                    if (path.IndexOf("vid_0fce&pid_0dde", StringComparison.OrdinalIgnoreCase) < 0) continue;
                    file = CreateFileW(path, 0xC0000000, 3, IntPtr.Zero, 3, 0x40000000, IntPtr.Zero);
                    if (file.IsInvalid) throw new Exception("CreateFile failed (" + Marshal.GetLastWin32Error() + "); is an adb server or fastboot.exe running?");
                    if (!WinUsb_Initialize(file, out usb)) throw new Exception("WinUsb_Initialize failed (" + Marshal.GetLastWin32Error() + ")");
                    USB_INTERFACE_DESCRIPTOR id; WinUsb_QueryInterfaceSettings(usb, 0, out id);
                    for (byte e = 0; e < id.bNumEndpoints; e++) {
                        WINUSB_PIPE_INFORMATION p; WinUsb_QueryPipe(usb, 0, e, out p);
                        if (p.PipeType != 2) continue;                       // bulk
                        if ((p.PipeId & 0x80) != 0) pin = p.PipeId; else pout = p.PipeId;
                    }
                    if (pin == 0 || pout == 0) throw new Exception("no bulk pipes");
                    return path;
                } finally { Marshal.FreeHGlobal(buf); }
            }
        } finally { SetupDiDestroyDeviceInfoList(set); }
        return null;
    }

    public static void Timeouts(uint ms) {
        WinUsb_SetPipePolicy(usb, pin, 3, 4, ref ms);    // PIPE_TRANSFER_TIMEOUT
        WinUsb_SetPipePolicy(usb, pout, 3, 4, ref ms);
        uint one = 1;
        WinUsb_SetPipePolicy(usb, pout, 1, 1, ref one);  // SHORT_PACKET_TERMINATE: a zero-length packet
    }                                                    // ends a transfer of whole packets

    public static void Write(byte[] b, int len) {
        int done;
        if (!WinUsb_WritePipe(usb, pout, b, len, out done, IntPtr.Zero) || done != len)
            throw new Exception("USB write failed (" + Marshal.GetLastWin32Error() + ")");
    }

    // one 64-byte fastboot reply: OKAY..., FAIL..., DATAxxxxxxxx or INFO...
    public static string Read() {
        byte[] b = new byte[256]; int done;
        if (!WinUsb_ReadPipe(usb, pin, b, b.Length, out done, IntPtr.Zero))
            throw new Exception("USB read failed (" + Marshal.GetLastWin32Error() + ")");
        return Encoding.ASCII.GetString(b, 0, done);
    }

    public static void Close() { if (usb != IntPtr.Zero) WinUsb_Free(usb); if (file != null) file.Dispose(); }
}
'@

function Send-Cmd([string]$c) {
    $b = [Text.Encoding]::ASCII.GetBytes($c)
    [MosFastboot]::Write($b, $b.Length)
    while ($true) {
        $r = [MosFastboot]::Read()
        if ($r.StartsWith('INFO')) { Write-Host "(bootloader) $($r.Substring(4))"; continue }
        return $r
    }
}

if (-not $File -and -not $Command) { throw 'give a file to boot, or -Command' }
if ($File) { $data = [IO.File]::ReadAllBytes((Resolve-Path $File)) }
if (Get-Process adb -ErrorAction SilentlyContinue) { Write-Warning 'an adb server is running; it may hold the phone (adb kill-server)' }

if ($WaitGone) {
    Write-Host '< waiting for the phone to leave fastboot >'
    while (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\VID_0FCE&PID_0DDE*' }) { Start-Sleep -Milliseconds 300 }
}
Write-Host '< waiting for the fastboot device (0FCE:0DDE) >'
$deadline = (Get-Date).AddSeconds($TimeoutSeconds)
while (-not ($path = [MosFastboot]::Open())) {
    if ((Get-Date) -gt $deadline) { throw 'no fastboot device found' }
    Start-Sleep -Milliseconds 200
}
try {
    [MosFastboot]::Timeouts(5000)
    if ($Command) {
        Write-Host "$Command -> $(Send-Cmd $Command)"
    } else {
        $r = Send-Cmd ('download:{0:x8}' -f $data.Length)
        if (-not $r.StartsWith('DATA')) { throw "download refused: $r" }
        Write-Host "sending $($data.Length) bytes in $Chunk-byte pieces"
        $buf = New-Object byte[] $Chunk
        for ($off = 0; $off -lt $data.Length; $off += $Chunk) {
            $n = [Math]::Min($Chunk, $data.Length - $off)
            [Array]::Copy($data, $off, $buf, 0, $n)
            try { [MosFastboot]::Write($buf, $n) } catch { throw "stalled at byte $off of $($data.Length): $_" }
            if (($off / $Chunk) % 10 -eq 0) { Write-Host "  $off" }
        }
        $r = [MosFastboot]::Read()
        while ($r.StartsWith('INFO')) { Write-Host "(bootloader) $($r.Substring(4))"; $r = [MosFastboot]::Read() }
        Write-Host "download -> $r"
        if (-not $r.StartsWith('OKAY')) { throw 'download failed' }
        Write-Host "boot -> $(Send-Cmd 'boot')"
    }
} finally { [MosFastboot]::Close() }
