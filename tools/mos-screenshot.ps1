# Take a screenshot of MOS on the Sony Xperia TX over its USB cable and save it as a PNG, as
# `adb exec-out screencap` would on Android. No login is needed: the script sends an escape
# sequence on the phone's USB serial port and MOS's kernel answers with the screen (the format
# is described in kernel/arch/armv7/lt29i_usb.cpp). Close any terminal program that has the
# port open first.
#
#   powershell -ExecutionPolicy Bypass -File tools\mos-screenshot.ps1 shot.png [-Port COM5]
#
# Without -Port it uses the COM port of the MOS USB gadget (USB VID 1209, PID 0001).
param(
    [Parameter(Position = 0)][string]$Out = "mos-screenshot.png",
    [string]$Port,
    [int]$TimeoutSeconds = 60
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

if (-not $Port) {
    $dev = Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_1209&PID_0001' } | Select-Object -First 1
    if (-not $dev -or $dev.FriendlyName -notmatch '\((COM\d+)\)') { throw 'no MOS USB serial port found; give -Port' }
    $Port = $Matches[1]
}

Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.IO;
using System.IO.Ports;
using System.Text;

public static class MosShot {
    static SerialPort sp;
    static DateTime deadline;

    static int ReadByte() {
        while (true) {
            if (DateTime.Now > deadline) throw new TimeoutException("the phone stopped answering");
            try { return sp.ReadByte(); } catch (TimeoutException) { }
        }
    }

    static uint Crc32(uint c, byte[] p, int n) {
        c = ~c;
        for (int i = 0; i < n; i++) {
            c ^= p[i];
            for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        return ~c;
    }

    public static System.Drawing.Bitmap Take(string port, int timeoutSeconds) {
        sp = new SerialPort(port, 115200);
        sp.DtrEnable = true;
        sp.ReadTimeout = 500;
        sp.ReadBufferSize = 1 << 20;
        sp.Open();
        try {
            sp.DiscardInBuffer();
            byte[] req = Encoding.ASCII.GetBytes("\x1b[mos:screenshot]");
            sp.Write(req, 0, req.Length);
            deadline = DateTime.Now.AddSeconds(timeoutSeconds);

            // Skip kernel log text up to the header line.
            var line = new StringBuilder();
            int w = 0, h = 0;
            while (true) {
                int b = ReadByte();
                if (b == '\n') {
                    string s = line.ToString().Trim();
                    line.Clear();
                    if (s.StartsWith("MOS-SCREENSHOT ")) {
                        string[] f = s.Split(' ');
                        w = int.Parse(f[1]); h = int.Parse(f[2]);
                        break;
                    }
                } else if (line.Length < 200) line.Append((char)b);
            }

            var data = new MemoryStream();
            uint crc = 0;
            byte[] chunk = new byte[65536];
            while (true) {
                int n = ReadByte() | ReadByte() << 8;
                if (n == 0) break;
                for (int i = 0; i < n; i++) chunk[i] = (byte)ReadByte();
                crc = Crc32(crc, chunk, n);
                data.Write(chunk, 0, n);
            }
            uint want = (uint)(ReadByte() | ReadByte() << 8 | ReadByte() << 16 | ReadByte() << 24);
            if (want != crc) throw new InvalidDataException("the picture arrived damaged (CRC); try again");

            byte[] d = data.ToArray();
            int[] px = new int[w * h];
            int o = 0, p = 0;
            while (o < d.Length && p < px.Length) {
                int c = d[o++];
                if (c < 128) {
                    for (int k = 0; k <= c && p < px.Length; k++, o += 3) px[p++] = d[o] << 16 | d[o + 1] << 8 | d[o + 2];
                } else {
                    int v = d[o] << 16 | d[o + 1] << 8 | d[o + 2];
                    o += 3;
                    for (int k = 0; k < c - 125 && p < px.Length; k++) px[p++] = v;
                }
            }
            if (p != px.Length) throw new InvalidDataException("got " + p + " of " + px.Length + " pixels");
            var bmp = new System.Drawing.Bitmap(w, h, System.Drawing.Imaging.PixelFormat.Format32bppRgb);
            var bd = bmp.LockBits(new System.Drawing.Rectangle(0, 0, w, h),
                System.Drawing.Imaging.ImageLockMode.WriteOnly, bmp.PixelFormat);
            for (int y = 0; y < h; y++)
                System.Runtime.InteropServices.Marshal.Copy(px, y * w, bd.Scan0 + y * bd.Stride, w);
            bmp.UnlockBits(bd);
            return bmp;
        } finally { sp.Close(); }
    }
}
'@

$bmp = [MosShot]::Take($Port, $TimeoutSeconds)
$path = [IO.Path]::GetFullPath((Join-Path (Get-Location) $Out))
$bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
"saved $path ($($bmp.Width)x$($bmp.Height))"
$bmp.Dispose()
