// caihongkeys_daily.cs - daily-use key mapping for OnePlus Pad Pro (OPD2404) on Windows.
//
// Reads the SPMI key events from caihongkeys.sys (device \\.\CaiHongKeys) and turns
// them into everyday Windows actions (unlike the upstream caihongkeys-helper.exe,
// whose ini only knows "typing" tokens like Enter/Tab and is meant as an emergency
// keyboard):
//   VOLUP   press/release -> VK_VOLUME_UP   (0xAF)
//   VOLDOWN press/release -> VK_VOLUME_DOWN (0xAE)
//   PWR     short press   -> LockWorkStation() + monitor off (SC_MONITORPOWER 2)
//   PWR     long (>=600ms, <3000ms) -> ignored for now (configurable)
//   PWR     >3000ms       -> ignored (hardware PMIC may reset on very long hold)
//
// Build (on device, .NET Framework csc):
//   csc.exe /nologo /target:winexe /optimize+ /out:caihongkeys_daily.exe caihongkeys_daily.cs
// Log: C:\caihong\keys\caihongkeys_daily.log
//
// C# 5 syntax only (Framework 4.x csc).
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

static class Program
{
    const string DEV_NAME = @"\\.\CaiHongKeys";
    const uint IOCTL_GET_EVENTS = 0x00222004;
    const uint KEY_POWER = 0x01, KEY_VOLUP = 0x02, KEY_VOLDOWN = 0x04;
    const uint EVT_PRESS = 1, EVT_RELEASE = 2;
    const int MAX_EVENTS = 16;
    const int EVT_SIZE = 16;

    const uint HOLD_MS = 600, MAX_PWR_HOLD_MS = 3000;

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr CreateFileW(string name, uint access, uint share, IntPtr sec, uint disp, uint flags, IntPtr templ);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(IntPtr h, uint code, byte[] inBuf, uint inLen, byte[] outBuf, uint outLen, out uint got, IntPtr ovl);
    [DllImport("kernel32.dll")]
    static extern void Sleep(uint ms);
    [DllImport("kernel32.dll")]
    static extern uint GetLastError();
    [DllImport("kernel32.dll")]
    static extern IntPtr CreateMutexW(IntPtr sec, bool owner, string name);
    [StructLayout(LayoutKind.Sequential)]
    struct KEYBDINPUT { public ushort wVk; public ushort wScan; public uint dwFlags; public uint time; public IntPtr dwExtraInfo; }
    [StructLayout(LayoutKind.Sequential)]
    struct MOUSEINPUT { public int dx; public int dy; public uint mouseData; public uint dwFlags; public uint time; public IntPtr dwExtraInfo; }
    [StructLayout(LayoutKind.Explicit)]
    struct INPUTUNION { [FieldOffset(0)] public MOUSEINPUT mi; [FieldOffset(0)] public KEYBDINPUT ki; }
    [StructLayout(LayoutKind.Sequential)]
    struct INPUT { public uint type; public INPUTUNION u; }
    [DllImport("user32.dll", SetLastError = true)]
    static extern uint SendInput(uint n, INPUT[] inputs, int size);
    [DllImport("user32.dll", SetLastError = true)]
    static extern bool LockWorkStation();
    [DllImport("user32.dll")]
    static extern IntPtr OpenInputDesktop(uint flags, bool inherit, uint access);
    [DllImport("user32.dll")]
    static extern bool CloseDesktop(IntPtr h);
    [DllImport("user32.dll")]
    static extern void mouse_event(uint flags, int dx, int dy, uint data, UIntPtr extra);
    [DllImport("user32.dll")]
    static extern IntPtr SendMessageTimeoutW(IntPtr hwnd, uint msg, IntPtr wparam, IntPtr lparam, uint flags, uint timeout, out IntPtr res);

    static string g_log = @"C:\caihong\keys\caihongkeys_daily.log";
    static bool g_noInput = false;
    static uint g_heldKey = 0;      /* 0=none, KEY_VOLUP, KEY_VOLDOWN */
    static int g_heldSince = 0;
    static int g_lastRepeat = 0;
    const int REPEAT_DELAY_MS = 500, REPEAT_PERIOD_MS = 120;

    static void Log(string s)
    {
        try
        {
            File.AppendAllText(g_log, DateTime.Now.ToString("HH:mm:ss.fff ") + s + "\r\n", Encoding.UTF8);
        }
        catch { }
    }

    static void VolumeTap(bool up)
    {
        ushort vk = (ushort)(up ? 0xAF : 0xAE);
        ushort sc = (ushort)(up ? 0x30 : 0x2E);
        uint rc = 0;
        if (!g_noInput)
        {
            INPUT[] inp = new INPUT[2];
            inp[0].type = 1; /* INPUT_KEYBOARD */
            inp[0].u.ki.wVk = vk; inp[0].u.ki.wScan = sc; inp[0].u.ki.dwFlags = 0x0001; /* EXTENDEDKEY */
            inp[1].type = 1;
            inp[1].u.ki.wVk = vk; inp[1].u.ki.wScan = sc; inp[1].u.ki.dwFlags = 0x0001 | 0x0002;
            rc = SendInput(2, inp, Marshal.SizeOf(typeof(INPUT)));
        }
        Log("action: volume " + (up ? "up" : "down") + (g_noInput ? " (no-input)" : "") + " SendInput=" + rc);
    }

    static bool IsLocked()
    {
        IntPtr h = OpenInputDesktop(0, false, 0x0100 /* DESKTOP_SWITCHDESKTOP */);
        if (h == IntPtr.Zero) return true;
        CloseDesktop(h);
        return false;
    }

    static void MonitorPower(int state)
    {
        IntPtr res;
        IntPtr r = SendMessageTimeoutW((IntPtr)0xFFFF, 0x0112, (IntPtr)0xF170, (IntPtr)state, 2, 1000, out res);
        Log("monitor state=" + state + " SendMessageTimeout ret=" + r + " err=" + Marshal.GetLastWin32Error());
    }

    static void HandlerPower()
    {
        bool locked = IsLocked();
        Log("pwr: IsLocked=" + locked);
        if (locked)
        {
            /* already at lock screen: this press should wake the display, not re-lock */
            if (!g_noInput)
            {
                MonitorPower(-1);                     /* SC_MONITORPOWER ON */
                mouse_event(0x0001, 1, 0, 0, UIntPtr.Zero);   /* MOUSEEVENTF_MOVE: any input wakes the panel */
                mouse_event(0x0001, -1, 0, 0, UIntPtr.Zero);
            }
            Log("pwr: -> wake display");
            return;
        }
        Log("pwr: calling LockWorkStation");
        bool ok = !g_noInput && LockWorkStation();
        Log("pwr: LockWorkStation ret=" + ok + " err=" + Marshal.GetLastWin32Error());
        if (!g_noInput) MonitorPower(2);
        Log("pwr: -> lock + screen off done");
    }

    static int Main(string[] args)
    {
        for (int i = 0; i < args.Length; i++)
            if (args[i] == "--no-input") g_noInput = true;

        // single instance
        IntPtr mtx = CreateMutexW(IntPtr.Zero, true, "Global\\CaiHongKeysDaily");
        if (GetLastError() == 183) { Log("another instance is running - exit"); return 0; }

        Log("=== caihongkeys_daily start ===");

        IntPtr h = new IntPtr(-1);
        for (int t = 0; t < 300; t++)
        {
            h = CreateFileW(DEV_NAME, 0, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
            if (h != new IntPtr(-1)) break;
            if (t % 15 == 0) Log("waiting for device err=" + GetLastError());
            Sleep(1000);
        }
        if (h == new IntPtr(-1)) { Log("device not available after 300 s - exit"); return 1; }
        Log("device opened");

        byte[] buf = new byte[MAX_EVENTS * EVT_SIZE];
        int fails = 0;
        for (;;)
        {
            uint got = 0;
            if (!DeviceIoControl(h, IOCTL_GET_EVENTS, null, 0, buf, (uint)buf.Length, out got, IntPtr.Zero))
            {
                fails++;
                if (fails <= 5) Log("GET_EVENTS failed err=" + GetLastError());
                Sleep(200);
                continue;
            }
            fails = 0;
            int n = (int)(got / EVT_SIZE);
            for (int k = 0; k < n; k++)
            {
                uint key = BitConverter.ToUInt32(buf, k * EVT_SIZE);
                uint type = BitConverter.ToUInt32(buf, k * EVT_SIZE + 4);
                uint dur = BitConverter.ToUInt32(buf, k * EVT_SIZE + 8);
                if (type == EVT_PRESS)
                {
                    Log("ev press key=0x" + key.ToString("X2"));
                    if (key == KEY_VOLUP || key == KEY_VOLDOWN)
                    {
                        /* long-press auto-repeat: fire on press, then repeat while held */
                        VolumeTap(key == KEY_VOLUP);
                        g_heldKey = key;
                        g_heldSince = Environment.TickCount;
                        g_lastRepeat = g_heldSince;
                    }
                }
                else if (type == EVT_RELEASE)
                {
                    if (key == KEY_VOLUP) { Log("ev VOLUP release dur=" + dur); g_heldKey = 0; }
                    else if (key == KEY_VOLDOWN) { Log("ev VOLDOWN release dur=" + dur); g_heldKey = 0; }
                    else if (key == KEY_POWER)
                    {
                        if (dur > MAX_PWR_HOLD_MS) Log("ev PWR release dur=" + dur + " > max, ignored");
                        else if (dur >= HOLD_MS) Log("ev PWR release dur=" + dur + " (long) - ignored");
                        else { Log("ev PWR release dur=" + dur); HandlerPower(); }
                    }
                }
            }
            if (g_heldKey != 0)
            {
                int now = Environment.TickCount;
                if ((now - g_heldSince) >= REPEAT_DELAY_MS && (now - g_lastRepeat) >= REPEAT_PERIOD_MS)
                {
                    VolumeTap(g_heldKey == KEY_VOLUP);
                    g_lastRepeat = now;
                }
            }
            Sleep(10);
        }
    }
}
