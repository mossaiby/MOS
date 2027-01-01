# Copy files between the PC and MOS on the Sony Xperia TX over its USB cable, as `adb pull` and
# `adb push` would on Android. No login is needed: the script sends an escape sequence on the
# phone's USB serial port and MOS's kernel answers (the format is described in
# kernel/arch/armv7/lt29i_usb.cpp). Files are read and written as root; the phone's eMMC stays
# read-only, and the RAM disk root forgets what is copied there at restart (the SD card keeps
# it). Close any terminal program that has the port open first.
#
#   powershell -ExecutionPolicy Bypass -File tools\mos-file.ps1 get /etc/motd [motd.txt]
#   powershell -ExecutionPolicy Bypass -File tools\mos-file.ps1 put notes.txt /tmp/notes.txt
#
# Without -Port it uses the COM port of the MOS USB gadget (USB VID 1209, PID 0001).
param(
    [Parameter(Position = 0, Mandatory = $true)][ValidateSet('get', 'put')][string]$Op,
    [Parameter(Position = 1, Mandatory = $true)][string]$From,
    [Parameter(Position = 2)][string]$To,
    [string]$Port,
    [int]$TimeoutSeconds = 30
)
$ErrorActionPreference = 'Stop'

if (-not $Port) {
    $dev = Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_1209&PID_0001' } | Select-Object -First 1
    if (-not $dev -or $dev.FriendlyName -notmatch '\((COM\d+)\)') { throw 'no MOS USB serial port found; give -Port' }
    $Port = $Matches[1]
}

Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.IO.Ports;
using System.Text;

public static class MosFile {
    static SerialPort sp;
    static DateTime deadline;
    static int timeout;

    static byte[] rbuf = new byte[65536];
    static int rpos, rlen;

    static int ReadByte() {                 // buffered: SerialPort.ReadByte is slow
        while (rpos == rlen) {
            if (DateTime.Now > deadline) throw new TimeoutException("the phone stopped answering");
            try { rlen = sp.Read(rbuf, 0, rbuf.Length); rpos = 0; deadline = DateTime.Now.AddSeconds(timeout); }
            catch (TimeoutException) { }
        }
        return rbuf[rpos++];
    }

    static uint Crc32(uint c, byte[] p, int n) {
        c = ~c;
        for (int i = 0; i < n; i++) {
            c ^= p[i];
            for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        return ~c;
    }

    static void Open(string port, int seconds) {
        timeout = seconds;
        sp = new SerialPort(port, 115200);
        sp.DtrEnable = true;
        sp.ReadTimeout = 500;
        sp.WriteTimeout = seconds * 1000;
        sp.ReadBufferSize = 1 << 20;
        sp.Open();
        sp.DiscardInBuffer();
    }

    static void Send(string cmd) {
        byte[] b = Encoding.UTF8.GetBytes("\x1b[mos:" + cmd + "]");
        if (b.Length >= 320) throw new ArgumentException("the path is too long");
        sp.Write(b, 0, b.Length);
        deadline = DateTime.Now.AddSeconds(timeout);
    }

    // Skip kernel log text up to a line starting with one of the answers; that line's words.
    static string[] Answer(params string[] want) {
        var line = new StringBuilder();
        while (true) {
            int b = ReadByte();
            if (b == '\n') {
                string s = line.ToString().Trim();
                line.Clear();
                if (s.StartsWith("MOS-FILE-ERR ")) throw new IOException("MOS: error " + s.Substring(13) + ErrName(s.Substring(13)));
                foreach (string w in want)
                    if (s == w || s.StartsWith(w + " ")) return s.Split(' ');
            } else if (line.Length < 200) line.Append((char)b);
        }
    }

    static string ErrName(string e) {
        switch (e) {
            case "2": return " (no such file or directory)";
            case "13": return " (permission denied)";
            case "20": return " (a part of the path is not a directory)";
            case "21": return " (is a directory)";
            case "28": return " (no space left)";
            case "30": return " (read-only file system)";
            default: return "";
        }
    }

    public static long Get(string port, int seconds, string remote, string local) {
        Open(port, seconds);
        try {
            Send("get " + remote);
            long size = long.Parse(Answer("MOS-FILE")[1]);
            uint crc = 0;
            long got = 0;
            byte[] chunk = new byte[65536];
            string tmp = local + ".part";
            using (var f = File.Create(tmp)) {
                while (true) {
                    int n = ReadByte() | ReadByte() << 8;
                    if (n == 0) break;
                    for (int i = 0; i < n; i++) chunk[i] = (byte)ReadByte();
                    crc = Crc32(crc, chunk, n);
                    f.Write(chunk, 0, n);
                    got += n;
                }
            }
            uint want = (uint)(ReadByte() | ReadByte() << 8 | ReadByte() << 16 | ReadByte() << 24);
            if (want != crc || got != size) {
                File.Delete(tmp);
                throw new InvalidDataException(got != size ? "got " + got + " of " + size + " bytes" : "the file arrived damaged (CRC)");
            }
            if (File.Exists(local)) File.Delete(local);
            File.Move(tmp, local);
            return size;
        } finally { sp.Close(); }
    }

    public static long Put(string port, int seconds, string local, string remote) {
        byte[] data = File.ReadAllBytes(local);
        Open(port, seconds);
        try {
            Send("put " + data.Length + " " + remote);
            Answer("MOS-PUT-READY");
            for (int o = 0; o < data.Length; o += 4096) sp.Write(data, o, Math.Min(4096, data.Length - o));
            deadline = DateTime.Now.AddSeconds(timeout);
            string[] done = Answer("MOS-PUT-DONE");
            uint crc = Crc32(0, data, data.Length);
            if (long.Parse(done[1]) != data.Length || Convert.ToUInt32(done[2], 16) != crc)
                throw new InvalidDataException("the file arrived damaged (CRC)");
            return data.Length;
        } finally { sp.Close(); }
    }
}
'@

if ($Op -eq 'get') {
    if (-not $To) { $To = ($From -split '/')[-1] }
    $path = [IO.Path]::GetFullPath([IO.Path]::Combine((Get-Location).Path, $To))
    $n = [MosFile]::Get($Port, $TimeoutSeconds, $From, $path)
    "got $From -> $path ($n bytes)"
} else {
    $path = (Resolve-Path $From).Path
    if (-not $To) { $To = '/tmp/' + (Split-Path $path -Leaf) }
    elseif ($To.EndsWith('/')) { $To += (Split-Path $path -Leaf) }
    $n = [MosFile]::Put($Port, $TimeoutSeconds, $path, $To)
    "put $path -> $To ($n bytes)"
}
