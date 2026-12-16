# Jarvis Overtake Procedure - transient helper transferred and verified by the attached XIAO.

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$MaxCallCharacters = 65536
$MaxResultBytes = 8 * 1024 * 1024
$MaxCommandCharacters = 8192
$OverviewMaxDimension = 1280
$MaxBatchActions = 12
$MaxTypeCharacters = 4096
$ClickDelayMs = 65
$InputSettleMs = 25

if ($Host.Name -eq 'ConsoleHost') {
    $Host.UI.RawUI.WindowTitle = 'Jarvis Overtake Procedure - unplug the XIAO or press Ctrl+C to end'
}
Write-Host 'Jarvis Overtake Procedure is starting.'
Write-Host 'This visible session can view and control the desktop until the XIAO is unplugged.'

Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
Add-Type -TypeDefinition @'
using System;
using System.Collections;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Net.WebSockets;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using System.Windows.Forms;

public static class OvertakeNative
{
    const uint MouseType = 0;
    const uint KeyboardType = 1;
    const uint LeftDown = 0x0002, LeftUp = 0x0004;
    const uint RightDown = 0x0008, RightUp = 0x0010;
    const uint MiddleDown = 0x0020, MiddleUp = 0x0040;
    internal const uint Wheel = 0x0800, HorizontalWheel = 0x1000;
    const uint Extended = 0x0001, KeyUp = 0x0002, Unicode = 0x0004;
    const ushort Shift = 0x10, Control = 0x11, Alt = 0x12, Return = 0x0D, Tab = 0x09, Win = 0x5B;
    const ushort PageUp = 0x21, PageDown = 0x22, End = 0x23, Home = 0x24;
    const ushort Left = 0x25, Up = 0x26, Right = 0x27, Down = 0x28;
    const ushort F1 = 0x70, F2 = 0x71, F10 = 0x79, F11 = 0x7A, F12 = 0x7B;
    const int ClickDelayMs = 65;
    const int OutputLimit = 256 * 1024;
    static readonly int InputSize = Marshal.SizeOf(typeof(Input));
    static byte[] PreviousScreen;
    static int PreviousWidth, PreviousHeight;
    static uint PreviousFrameCrc;
    static readonly byte[] WebPaletteChannels = BuildWebPaletteChannels();
    static readonly uint[] Crc32Table = BuildCrc32Table();
    static readonly Dictionary<string, ushort[]> Shortcuts =
        new Dictionary<string, ushort[]>(StringComparer.OrdinalIgnoreCase)
        {
            { "backspace", new ushort[] { 0x08 } }, { "delete", new ushort[] { 0x2E } },
            { "end", new ushort[] { End } }, { "enter", new ushort[] { Return } },
            { "esc", new ushort[] { 0x1B } }, { "home", new ushort[] { Home } },
            { "left", new ushort[] { Left } }, { "right", new ushort[] { Right } },
            { "down", new ushort[] { Down } }, { "up", new ushort[] { Up } },
            { "tab", new ushort[] { Tab } }, { "shift+tab", new ushort[] { Shift, Tab } },
            { "ctrl+0", new ushort[] { Control, (ushort)'0' } },
            { "ctrl+a", new ushort[] { Control, (ushort)'A' } },
            { "ctrl+c", new ushort[] { Control, (ushort)'C' } },
            { "ctrl+n", new ushort[] { Control, (ushort)'N' } },
            { "ctrl+v", new ushort[] { Control, (ushort)'V' } },
            { "ctrl+x", new ushort[] { Control, (ushort)'X' } },
            { "ctrl+y", new ushort[] { Control, (ushort)'Y' } },
            { "ctrl+z", new ushort[] { Control, (ushort)'Z' } },
            { "win+d", new ushort[] { Win, (ushort)'D' } },
            { "ctrl+s", new ushort[] { Control, (ushort)'S' } },
            { "f12", new ushort[] { F12 } }, { "f2", new ushort[] { F2 } },
            { "ctrl+g", new ushort[] { Control, (ushort)'G' } },
            { "ctrl+l", new ushort[] { Control, (ushort)'L' } },
            { "ctrl+t", new ushort[] { Control, (ushort)'T' } },
            { "ctrl+f", new ushort[] { Control, (ushort)'F' } },
            { "ctrl+o", new ushort[] { Control, (ushort)'O' } },
            { "pgup", new ushort[] { PageUp } }, { "pgdn", new ushort[] { PageDown } },
            { "ctrl+pgup", new ushort[] { Control, PageUp } },
            { "ctrl+pgdn", new ushort[] { Control, PageDown } },
            { "shift+f11", new ushort[] { Shift, F11 } }, { "f11", new ushort[] { F11 } },
            { "alt+f1", new ushort[] { Alt, F1 } },
            { "ctrl+home", new ushort[] { Control, Home } },
            { "ctrl+end", new ushort[] { Control, End } },
            { "shift+home", new ushort[] { Shift, Home } },
            { "shift+end", new ushort[] { Shift, End } },
            { "ctrl+shift+home", new ushort[] { Control, Shift, Home } },
            { "ctrl+shift+end", new ushort[] { Control, Shift, End } },
            { "ctrl+left", new ushort[] { Control, Left } },
            { "ctrl+right", new ushort[] { Control, Right } },
            { "ctrl+up", new ushort[] { Control, Up } },
            { "ctrl+down", new ushort[] { Control, Down } },
            { "shift+left", new ushort[] { Shift, Left } },
            { "shift+right", new ushort[] { Shift, Right } },
            { "shift+up", new ushort[] { Shift, Up } },
            { "shift+down", new ushort[] { Shift, Down } },
            { "ctrl+shift+left", new ushort[] { Control, Shift, Left } },
            { "ctrl+shift+right", new ushort[] { Control, Shift, Right } },
            { "ctrl+shift+up", new ushort[] { Control, Shift, Up } },
            { "ctrl+shift+down", new ushort[] { Control, Shift, Down } },
            { "ctrl+1", new ushort[] { Control, (ushort)'1' } },
            { "ctrl+b", new ushort[] { Control, (ushort)'B' } },
            { "ctrl+i", new ushort[] { Control, (ushort)'I' } },
            { "ctrl+u", new ushort[] { Control, (ushort)'U' } },
            { "shift+f10", new ushort[] { Shift, F10 } },
        };

    [StructLayout(LayoutKind.Sequential)] internal struct Input { public uint Type; public InputData Data; }
    [StructLayout(LayoutKind.Explicit)] internal struct InputData
    {
        [FieldOffset(0)] public MouseInput Mouse;
        [FieldOffset(0)] public KeyboardInput Key;
    }
    [StructLayout(LayoutKind.Sequential)] internal struct MouseInput
    {
        public int X, Y; public uint Movement, Flags, Time; public UIntPtr ExtraInfo;
    }
    [StructLayout(LayoutKind.Sequential)] internal struct KeyboardInput
    {
        public ushort VirtualKey, ScanCode; public uint Flags, Time; public UIntPtr ExtraInfo;
    }

    [DllImport("user32.dll", SetLastError = true)]
    static extern uint SendInput(uint count, [In] Input[] inputs, int size);
    [DllImport("user32.dll", SetLastError = true)] static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] static extern bool SetProcessDpiAwarenessContext(IntPtr context);
    [DllImport("user32.dll")] static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern IntPtr GetAncestor(IntPtr hwnd, uint flags);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern int GetClassName(IntPtr hwnd, StringBuilder text, int maxCount);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern int GetWindowText(IntPtr hwnd, StringBuilder text, int maxCount);
    [DllImport("kernel32.dll")] static extern IntPtr GetConsoleWindow();
    const uint GaRootOwner = 3;
    const string OwnConsoleTitlePrefix = "Jarvis Overtake Procedure";
    const string WindowsTerminalClass = "CASCADIA_HOSTING_WINDOW_CLASS";

    public static void EnableDpiAwareness()
    {
        try { if (SetProcessDpiAwarenessContext(new IntPtr(-4))) return; }
        catch (EntryPointNotFoundException) { }
        SetProcessDPIAware();
    }

    static Exception InputError(int error, string message = "Windows did not accept the desktop input.")
    {
        return error == 0 ? (Exception)new InvalidOperationException(message) : new Win32Exception(error, message);
    }

    internal static Input MouseEvent(uint flags, int movement = 0)
    {
        return new Input { Type = MouseType, Data = new InputData {
            Mouse = new MouseInput { Flags = flags, Movement = unchecked((uint)movement) } } };
    }

    internal static Input KeyEvent(ushort key, bool release, char character = '\0')
    {
        uint flags = release ? KeyUp : 0;
        if (key == 0) flags |= Unicode;
        else if ((key >= PageUp && key <= Down) || key == 0x2D || key == 0x2E || key == Win) flags |= Extended;
        return new Input { Type = KeyboardType, Data = new InputData {
            Key = new KeyboardInput { Flags = flags, VirtualKey = key, ScanCode = character } } };
    }

    internal static bool ReleaseInputs(Input[] releases)
    {
        if (releases.Length == 0) return true;
        uint sent = SendInput((uint)releases.Length, releases, InputSize);
        bool released = true;
        for (int n = (int)sent; n < releases.Length; n++)
            if (SendInput(1, new[] { releases[n] }, InputSize) != 1) released = false;
        return released;
    }

    internal static void Inject(params Input[] inputs)
    {
        if (inputs.Length == 0) return;
        uint sent = SendInput((uint)inputs.Length, inputs, InputSize);
        if (sent == inputs.Length) return;
        int error = Marshal.GetLastWin32Error();
        if (sent != 0)
        {
            var releases = new List<Input>();
            for (int n = 0; n < sent; n++)
            {
                Input input = inputs[n];
                if (input.Type == KeyboardType)
                {
                    if ((input.Data.Key.Flags & KeyUp) == 0)
                    {
                        input.Data.Key.Flags |= KeyUp;
                        releases.Add(input);
                    }
                    else if (releases.Count != 0)
                    {
                        for (int pending = releases.Count - 1; pending >= 0; pending--)
                        {
                            Input release = releases[pending];
                            KeyboardInput key = release.Data.Key;
                            if (release.Type == KeyboardType &&
                                key.VirtualKey == input.Data.Key.VirtualKey && key.ScanCode == input.Data.Key.ScanCode)
                            {
                                releases.RemoveAt(pending);
                                break;
                            }
                        }
                    }
                }
                else if (input.Data.Mouse.Flags == LeftDown) releases.Add(MouseEvent(LeftUp));
                else if (input.Data.Mouse.Flags == RightDown) releases.Add(MouseEvent(RightUp));
                else if (input.Data.Mouse.Flags == MiddleDown) releases.Add(MouseEvent(MiddleUp));
                else releases.RemoveAll(release =>
                    release.Type == MouseType && release.Data.Mouse.Flags == input.Data.Mouse.Flags);
            }
            bool released = true;
            if (releases.Count != 0)
            {
                releases.Reverse();
                released = ReleaseInputs(releases.ToArray());
            }
            string detail = released
                ? "Windows partially accepted desktop input; held keys and mouse buttons were released."
                : "Windows partially accepted desktop input and failed to release held keys or mouse buttons (modifiers may remain pressed).";
            throw InputError(error, detail);
        }
        throw InputError(error);
    }

    public static void Move(int x, int y)
    {
        if (!SetCursorPos(x, y)) throw InputError(Marshal.GetLastWin32Error());
    }

    internal static void ButtonFlags(string button, out uint down, out uint up)
    {
        if (button == "left") { down = LeftDown; up = LeftUp; }
        else if (button == "right") { down = RightDown; up = RightUp; }
        else if (button == "middle") { down = MiddleDown; up = MiddleUp; }
        else throw new ArgumentException("Expected a left, right, or middle mouse button.");
    }

    public static void Drag(int x, int y, int toX, int toY, string button)
    {
        uint down, up;
        ButtonFlags(button, out down, out up);
        Move(x, y);
        Inject(MouseEvent(down));
        try { Move(toX, toY); }
        finally
        {
            if (!ReleaseInputs(new[] { MouseEvent(up) }))
                throw InputError(Marshal.GetLastWin32Error(), "Windows failed to release the drag button.");
        }
    }

    internal static void ClickAt(int? x, int? y, string button, int count, IList<ushort> modifiers, int delayMs)
    {
        if (count < 1 || count > 3) throw new ArgumentException("Click count must be from one through three.");
        uint down, up;
        ButtonFlags(button, out down, out up);
        if (x.HasValue && y.HasValue) Move(x.Value, y.Value);
        var presses = new List<Input>();
        var releases = new List<Input>();
        foreach (ushort key in modifiers) presses.Add(KeyEvent(key, false));
        for (int n = modifiers.Count - 1; n >= 0; n--) releases.Add(KeyEvent(modifiers[n], true));
        Input[] click = { MouseEvent(down), MouseEvent(up) };
        if (count == 1)
        {
            presses.AddRange(click);
            presses.AddRange(releases);
            Inject(presses.ToArray());
            return;
        }

        Input[] releaseInputs = releases.ToArray();
        Inject(presses.ToArray());
        try
        {
            for (int n = 0; n < count; n++)
            {
                if (n != 0) Thread.Sleep(delayMs);
                Inject(click);
            }
        }
        finally
        {
            if (!ReleaseInputs(releaseInputs))
                throw InputError(Marshal.GetLastWin32Error(), "Windows failed to release held click modifiers (modifiers may remain pressed).");
        }
    }

    public static void Click(int x, int y, string button, int count, bool control, bool shift)
    {
        var modifiers = new List<ushort>();
        if (control) modifiers.Add(Control);
        if (shift) modifiers.Add(Shift);
        ClickAt(x, y, button, count, modifiers, ClickDelayMs);
    }

    public static void AssertNotOwnConsole()
    {
        IntPtr foreground = GetForegroundWindow();
        if (foreground == IntPtr.Zero)
            throw new InvalidOperationException("No foreground window is focused for typing.");
        IntPtr console = GetConsoleWindow();
        if (console != IntPtr.Zero)
        {
            IntPtr fgOwner = GetAncestor(foreground, GaRootOwner);
            IntPtr consoleOwner = GetAncestor(console, GaRootOwner);
            if (foreground == console || (fgOwner != IntPtr.Zero && fgOwner == consoleOwner))
                throw new InvalidOperationException("Refusing to type into the Jarvis Overtake Procedure console.");
        }
        var classBuf = new StringBuilder(64);
        if (GetClassName(foreground, classBuf, classBuf.Capacity) > 0 &&
            string.Equals(classBuf.ToString(), WindowsTerminalClass, StringComparison.Ordinal))
        {
            var titleBuf = new StringBuilder(128);
            if (GetWindowText(foreground, titleBuf, titleBuf.Capacity) > 0 &&
                titleBuf.ToString().StartsWith(OwnConsoleTitlePrefix, StringComparison.OrdinalIgnoreCase))
            {
                throw new InvalidOperationException("Refusing to type into the Jarvis Overtake Procedure console.");
            }
        }
    }

    public static void TypeText(string text)
    {
        if (text == null) throw new ArgumentException("Expected text.");
        var inputs = new List<Input>(text.Length * 2);
        foreach (char character in text)
        {
            if (character == '\r') continue;
            ushort key = character == '\n' ? Return : character == '\t' ? Tab : (ushort)0;
            inputs.Add(KeyEvent(key, false, key == 0 ? character : '\0'));
            inputs.Add(KeyEvent(key, true, key == 0 ? character : '\0'));
        }
        AssertNotOwnConsole();
        Inject(inputs.ToArray());
    }

    public static bool SupportsShortcut(string name)
    {
        return name != null && Shortcuts.ContainsKey(name);
    }

    public static void Shortcut(string name)
    {
        ushort[] keys;
        if (name == null || !Shortcuts.TryGetValue(name, out keys))
            throw new ArgumentException("That shortcut is outside the supported desktop controls.");
        var inputs = new Input[keys.Length * 2];
        for (int n = 0; n < keys.Length; n++)
        {
            inputs[n] = KeyEvent(keys[n], false);
            inputs[inputs.Length - 1 - n] = KeyEvent(keys[n], true);
        }
        Inject(inputs);
    }

    public static void Scroll(int x, int y, bool move, string direction, int steps)
    {
        if (steps < 1 || steps > 50) throw new ArgumentException("Wheel steps must be from one through fifty.");
        if (move) Move(x, y);
        int delta = 120 * steps;
        if (direction == "up") Inject(MouseEvent(Wheel, delta));
        else if (direction == "down") Inject(MouseEvent(Wheel, -delta));
        else if (direction == "right") Inject(MouseEvent(HorizontalWheel, delta));
        else if (direction == "left") Inject(MouseEvent(HorizontalWheel, -delta));
        else throw new ArgumentException("Expected one of up, down, left, or right.");
    }

    internal static Rectangle PrimaryScreenBounds()
    {
        Screen screen = Screen.PrimaryScreen;
        if (screen == null || screen.Bounds.Width < 1 || screen.Bounds.Height < 1)
            throw new InvalidOperationException("No interactive primary screen is available.");
        return screen.Bounds;
    }

    public static Size OverviewSize(Size screen, int maxDimension = 1280)
    {
        double scale = Math.Min(1.0, (double)maxDimension / Math.Max(screen.Width, screen.Height));
        return new Size(Math.Max(1, (int)Math.Round(screen.Width * scale)),
                        Math.Max(1, (int)Math.Round(screen.Height * scale)));
    }

    static byte[] BuildWebPaletteChannels()
    {
        var channels = new byte[256];
        for (int value = 0; value < channels.Length; value++)
            channels[value] = (byte)((value * 5 + 127) / 255);
        return channels;
    }

    static byte[] QuantizeWebPalette(Bitmap source)
    {
        int width = source.Width, height = source.Height;
        var pixels = new byte[width * height];
        var area = new Rectangle(0, 0, width, height);
        BitmapData data = source.LockBits(area, ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        try
        {
            byte[] row = new byte[width * 3];
            for (int y = 0; y < height; y++)
            {
                Marshal.Copy(IntPtr.Add(data.Scan0, y * data.Stride), row, 0, row.Length);
                int target = y * width;
                for (int x = 0, pixel = 0; x < width; x++, pixel += 3)
                {
                    int blue = WebPaletteChannels[row[pixel]];
                    int green = WebPaletteChannels[row[pixel + 1]];
                    int red = WebPaletteChannels[row[pixel + 2]];
                    pixels[target + x] = (byte)(red * 36 + green * 6 + blue);
                }
            }
            return pixels;
        }
        finally { source.UnlockBits(data); }
    }

    public sealed class ScreenUpdate
    {
        public byte Kind;
        public ushort Width, Height, X, Y, PatchWidth, PatchHeight;
        public uint BaseCrc, PayloadCrc, FrameCrc;
        public byte[] Payload;
    }

    static uint[] BuildCrc32Table()
    {
        var table = new uint[256];
        for (uint value = 0; value < table.Length; value++)
        {
            uint crc = value;
            for (int bit = 0; bit < 8; bit++)
                crc = (crc >> 1) ^ ((crc & 1) == 0 ? 0 : 0xedb88320);
            table[value] = crc;
        }
        return table;
    }

    static uint Crc32(byte[] data)
    {
        uint crc = 0xffffffff;
        for (int offset = 0; offset < data.Length; offset++)
            crc = (crc >> 8) ^ Crc32Table[(crc ^ data[offset]) & 0xff];
        return ~crc;
    }

    static byte[] Compress(byte[] data)
    {
        using (var output = new MemoryStream())
        {
            using (var compressed = new DeflateStream(output, CompressionLevel.Optimal, true))
                compressed.Write(data, 0, data.Length);
            return output.ToArray();
        }
    }

    static ScreenUpdate EncodeScreen(byte[] current, int width, int height, bool forceKeyframe)
    {
        byte kind = 0;
        int left = 0, top = 0, patchWidth = width, patchHeight = height;
        uint baseCrc = 0;
        byte[] raw = current;
        byte[] full = null;
        if (!forceKeyframe && PreviousScreen != null && PreviousWidth == width && PreviousHeight == height)
        {
            baseCrc = PreviousFrameCrc;
            int right = -1, bottom = -1;
            left = width;
            top = height;
            for (int y = 0; y < height; y++)
                for (int x = 0; x < width; x++)
                {
                    int offset = y * width + x;
                    if (PreviousScreen[offset] == current[offset]) continue;
                    if (x < left) left = x;
                    if (x > right) right = x;
                    if (y < top) top = y;
                    if (y > bottom) bottom = y;
                }
            if (right < 0)
            {
                kind = 2;
                left = top = patchWidth = patchHeight = 0;
                raw = new byte[0];
            }
            else
            {
                kind = 1;
                patchWidth = right - left + 1;
                patchHeight = bottom - top + 1;
                raw = new byte[patchWidth * patchHeight];
                for (int y = 0; y < patchHeight; y++)
                    for (int x = 0; x < patchWidth; x++)
                    {
                        int screenOffset = (top + y) * width + left + x;
                        raw[y * patchWidth + x] = (byte)(PreviousScreen[screenOffset] ^ current[screenOffset]);
                    }
            }
        }
        byte[] payload = kind == 2 ? raw : Compress(raw);
        if (kind == 1 && raw.Length * 4 >= current.Length * 3)
        {
            full = Compress(current);
            if (full.Length <= payload.Length)
            {
                kind = 0;
                baseCrc = 0;
                left = top = 0;
                patchWidth = width;
                patchHeight = height;
                payload = full;
            }
        }
        PreviousScreen = current;
        PreviousWidth = width;
        PreviousHeight = height;
        PreviousFrameCrc = kind == 2 ? baseCrc : Crc32(current);
        return new ScreenUpdate {
            Kind = kind, Width = checked((ushort)width), Height = checked((ushort)height),
            X = checked((ushort)left), Y = checked((ushort)top),
            PatchWidth = checked((ushort)patchWidth), PatchHeight = checked((ushort)patchHeight),
            BaseCrc = baseCrc, PayloadCrc = Crc32(payload), FrameCrc = PreviousFrameCrc, Payload = payload,
        };
    }

    public static ScreenUpdate Screenshot(int x, int y, int width, int height, bool region, bool forceKeyframe)
    {
        Rectangle bounds = PrimaryScreenBounds();
        Rectangle capture = bounds;
        Size output = OverviewSize(bounds.Size);
        if (region)
        {
            capture = new Rectangle(bounds.X + x, bounds.Y + y, width, height);
            if (capture.Width <= 0 || capture.Height <= 0 || !bounds.Contains(capture))
                throw new ArgumentException("The screenshot region must be inside the primary screen.");
            output = capture.Size;
        }
        using (var bitmap = new Bitmap(capture.Width, capture.Height, PixelFormat.Format24bppRgb))
        using (var scaled = output == capture.Size ? null : new Bitmap(output.Width, output.Height, PixelFormat.Format24bppRgb))
        {
            using (var pixels = Graphics.FromImage(bitmap))
                pixels.CopyFromScreen(capture.Location, Point.Empty, capture.Size, CopyPixelOperation.SourceCopy);
            if (scaled != null)
            {
                using (var pixels = Graphics.FromImage(scaled))
                {
                    pixels.InterpolationMode = InterpolationMode.HighQualityBilinear;
                    pixels.DrawImage(bitmap, new Rectangle(Point.Empty, output));
                }
            }
            return EncodeScreen(QuantizeWebPalette(scaled ?? bitmap), output.Width, output.Height, forceKeyframe || region);
        }
    }

    static void AppendBounded(StringBuilder target, string line, ref bool truncated)
    {
        if (line == null || truncated) return;
        lock (target)
        {
            int available = OutputLimit - target.Length;
            if (available <= 0) { truncated = true; return; }
            if (line.Length + 1 > available)
            {
                target.Append(line, 0, Math.Max(0, available));
                truncated = true;
                return;
            }
            target.AppendLine(line);
        }
    }

    public static Dictionary<string, object> RunPowerShell(string command, int timeoutMs)
    {
        return RunPowerShell(command, timeoutMs, CancellationToken.None);
    }

    internal static Dictionary<string, object> RunPowerShell(string command, int timeoutMs, CancellationToken stop)
    {
        if (String.IsNullOrEmpty(command) || command.Length > 8192)
            throw new ArgumentException("Provide a PowerShell command of 1 through 8192 characters.");
        if (timeoutMs < 1000 || timeoutMs > 30000)
            throw new ArgumentException("PowerShell timeout must be from 1000 through 30000 milliseconds.");

        string source = "[Console]::OutputEncoding=New-Object Text.UTF8Encoding($false);" + command;
        string encoded = Convert.ToBase64String(Encoding.Unicode.GetBytes(source));
        var start = new ProcessStartInfo(
            Environment.ExpandEnvironmentVariables(@"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"),
            "-NoLogo -NoProfile -NonInteractive -EncodedCommand " + encoded)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = new UTF8Encoding(false, false),
            StandardErrorEncoding = new UTF8Encoding(false, false),
        };
        var stdout = new StringBuilder();
        var stderr = new StringBuilder();
        bool stdoutTruncated = false, stderrTruncated = false, timedOut = false;
        using (var process = new Process { StartInfo = start })
        {
            process.OutputDataReceived += delegate(object sender, DataReceivedEventArgs e) {
                AppendBounded(stdout, e.Data, ref stdoutTruncated);
            };
            process.ErrorDataReceived += delegate(object sender, DataReceivedEventArgs e) {
                AppendBounded(stderr, e.Data, ref stderrTruncated);
            };
            stop.ThrowIfCancellationRequested();
            if (!process.Start()) throw new InvalidOperationException("Windows did not start PowerShell.");
            using (stop.Register(() => { try { process.Kill(); } catch { } }))
            {
                process.BeginOutputReadLine();
                process.BeginErrorReadLine();
                if (!process.WaitForExit(timeoutMs))
                {
                    timedOut = true;
                    try { process.Kill(); } catch { }
                    process.WaitForExit(Int32.MaxValue);
                }
                stop.ThrowIfCancellationRequested();
                process.WaitForExit();
            }
            if (stdoutTruncated) stdout.Append("\n[output truncated]");
            if (stderrTruncated) stderr.Append("\n[output truncated]");
            return new Dictionary<string, object> {
                { "exit_code", timedOut ? null : (object)process.ExitCode },
                { "stdout", stdout.ToString() }, { "stderr", stderr.ToString() },
                { "timed_out", timedOut },
            };
        }
    }
}

public static class OvertakeFastPlane
{
    const int StartupMs = 5000, ProxyAttemptMs = 2200, StopMs = 500;
    const int FastClickDelayMs = 45;
    const int MinQuality = 65, SlowSendMs = 100, KeepaliveMs = 1000;
    const int FrameHeaderSize = 22, MessageLimit = 8 * 1024 * 1024;
    static readonly byte[] FrameMagic = Encoding.ASCII.GetBytes("JFV1");
    static readonly double TickToUs = 1000000.0 / Stopwatch.Frequency;
    static readonly object Lifecycle = new object();
    static Session current;

    public static Dictionary<string, object> Start(string baseUrl, int fps, int maxDim, int quality)
    {
        Uri uri;
        if (!Uri.TryCreate(baseUrl, UriKind.Absolute, out uri) ||
            (uri.Scheme != "wss" && !(uri.Scheme == "ws" && uri.IsLoopback)) ||
            uri.Query.Length != 0 || uri.Fragment.Length != 0 || uri.UserInfo.Length != 0)
            throw new ArgumentException("Expected a wss base URL (ws is supported on loopback).");
        if (fps < 1 || fps > 30 || maxDim < 320 || maxDim > 1920 || quality < 50 || quality > 95)
            throw new ArgumentOutOfRangeException("config", "Expected fps 1-30, max_dim 320-1920 and quality 50-95.");

        lock (Lifecycle)
        {
            StopCurrent();
            var session = new Session();
            current = session;
            session.Worker = Task.Run(() => session.Run(uri.AbsoluteUri.TrimEnd('/'), fps, maxDim, quality));
            try
            {
                if (Task.WhenAny(session.Ready.Task, Task.Delay(StartupMs)).GetAwaiter().GetResult() != session.Ready.Task)
                {
                    session.Ready.TrySetCanceled();
                    throw new TimeoutException("Timed out connecting to the fast relay.");
                }
                return session.Ready.Task.GetAwaiter().GetResult();
            }
            catch
            {
                StopCurrent();
                throw;
            }
        }
    }

    public static void Stop()
    {
        lock (Lifecycle) StopCurrent();
    }

    static void StopCurrent()
    {
        Session session = current;
        current = null;
        if (session == null) return;
        session.Cancel();
        ((IAsyncResult)session.Worker).AsyncWaitHandle.WaitOne(StopMs);
    }

    static async Task<ClientWebSocket> Connect(Uri uri, bool proxy, CancellationToken stop)
    {
        var socket = new ClientWebSocket();
        try
        {
            socket.Options.UseDefaultCredentials = proxy;
            socket.Options.Proxy = proxy ? WebRequest.GetSystemWebProxy() : null;
            if (socket.Options.Proxy != null)
                socket.Options.Proxy.Credentials = CredentialCache.DefaultCredentials;
            using (var deadline = CancellationTokenSource.CreateLinkedTokenSource(stop))
            {
                if (proxy) deadline.CancelAfter(ProxyAttemptMs);
                await socket.ConnectAsync(uri, deadline.Token).ConfigureAwait(false);
            }
            return socket;
        }
        catch
        {
            socket.Dispose();
            throw;
        }
    }

    static async Task<ClientWebSocket> Connect(Uri uri, CancellationToken stop)
    {
        try { return await Connect(uri, true, stop).ConfigureAwait(false); }
        catch (WebSocketException) { }
        catch (WebException) { }
        catch (OperationCanceledException) { }
        stop.ThrowIfCancellationRequested();
        return await Connect(uri, false, stop).ConfigureAwait(false);
    }

    static Task AcknowledgeClose(ClientWebSocket socket, CancellationToken stop)
    {
        if (socket.State != WebSocketState.CloseReceived) return Task.FromResult(0);
        return socket.CloseOutputAsync(WebSocketCloseStatus.NormalClosure, "", stop);
    }

    static string GetStr(Dictionary<string, object> request, string key, string fallback = null)
    {
        object value;
        return request.TryGetValue(key, out value) && value != null ? Convert.ToString(value) : fallback;
    }

    static int GetInt(Dictionary<string, object> request, string key, int fallback = 0)
    {
        object value;
        return request.TryGetValue(key, out value) && value != null ? Convert.ToInt32(value) : fallback;
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern short VkKeyScan(char ch);
    static readonly Dictionary<string, ushort> Keys = new Dictionary<string, ushort>(StringComparer.OrdinalIgnoreCase)
    {
        { "backspace", 0x08 }, { "tab", 0x09 }, { "enter", 0x0D }, { "return", 0x0D },
        { "shift", 0x10 }, { "ctrl", 0x11 }, { "control", 0x11 }, { "alt", 0x12 },
        { "pause", 0x13 }, { "capslock", 0x14 }, { "esc", 0x1B }, { "escape", 0x1B },
        { "space", 0x20 }, { "pageup", 0x21 }, { "pgup", 0x21 }, { "pagedown", 0x22 }, { "pgdn", 0x22 },
        { "end", 0x23 }, { "home", 0x24 }, { "left", 0x25 }, { "up", 0x26 }, { "right", 0x27 }, { "down", 0x28 },
        { "insert", 0x2D }, { "delete", 0x2E }, { "del", 0x2E },
        { "win", 0x5B }, { "super", 0x5B }, { "windows", 0x5B }, { "meta", 0x5B },
    };

    static ushort Key(string name)
    {
        if (String.IsNullOrEmpty(name)) throw new ArgumentException("Expected a key.");
        ushort key;
        if (Keys.TryGetValue(name.Trim(), out key)) return key;
        int n;
        if (name.Length > 1 && (name[0] == 'f' || name[0] == 'F') &&
            Int32.TryParse(name.Substring(1), out n) && n >= 1 && n <= 12)
            return (ushort)(0x6F + n);
        if (name.Length == 1)
        {
            char c = Char.ToUpperInvariant(name[0]);
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
            short scan = VkKeyScan(name[0]);
            if (scan != -1) return (ushort)(scan & 0xFF);
        }
        throw new ArgumentException("Unknown key: " + name);
    }

    sealed class Session
    {
        readonly CancellationTokenSource lifetime = new CancellationTokenSource();
        readonly object cancellationGate = new object(), inputGate = new object();
        readonly HashSet<ushort> heldKeys = new HashSet<ushort>();
        readonly HashSet<string> heldButtons = new HashSet<string>();
        readonly CancellationToken stop;
        readonly JavaScriptSerializer json = new JavaScriptSerializer { MaxJsonLength = MessageLimit };
        bool disposed;
        public readonly TaskCompletionSource<Dictionary<string, object>> Ready =
            new TaskCompletionSource<Dictionary<string, object>>(TaskCreationOptions.RunContinuationsAsynchronously);
        public Task Worker;

        public Session() { stop = lifetime.Token; }

        public void Cancel()
        {
            lock (cancellationGate)
                if (!disposed && !stop.IsCancellationRequested) lifetime.Cancel();
        }

        public async Task Run(string baseUrl, int fps, int maxDim, int quality)
        {
            Task<ClientWebSocket>[] connections = null;
            Task[] loops = null;
            VideoPump video = null;
            try
            {
                ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12 | (SecurityProtocolType)12288;
                connections = new[] { Connect(new Uri(baseUrl + "/ctrl"), stop), Connect(new Uri(baseUrl + "/video"), stop) };
                ClientWebSocket[] sockets = await Task.WhenAll(connections).ConfigureAwait(false);
                stop.ThrowIfCancellationRequested();
                video = new VideoPump(fps, maxDim, quality);
                var hello = video.Configure(new Dictionary<string, object>());
                hello["type"] = "hello";
                await SendJson(sockets[0], hello).ConfigureAwait(false);
                Ready.TrySetResult(hello);
                loops = new[] {
                    ControlLoop(sockets[0], video),
                    Task.Run(() => video.CaptureLoop(stop)),
                    video.SendLoop(sockets[1], stop),
                    video.WaitForClose(sockets[1], stop),
                };
                await Task.WhenAny(loops).ConfigureAwait(false);
            }
            catch (Exception ex)
            {
                Ready.TrySetException(connections != null && video == null && !stop.IsCancellationRequested
                    ? new InvalidOperationException("Could not start the fast relay session.") : ex);
            }
            finally
            {
                Cancel();
                lock (inputGate)
                {
                    try { ReleaseAll(); } catch { }
                }
                if (connections != null)
                    foreach (Task<ClientWebSocket> connection in connections)
                        if (connection.Status == TaskStatus.RanToCompletion) connection.Result.Dispose();
            }
            if (loops != null)
            {
                try { await Task.WhenAll(loops).ConfigureAwait(false); }
                catch (Exception) { }
            }
            if (video != null) video.Dispose();
            lock (cancellationGate)
            {
                disposed = true;
                lifetime.Dispose();
            }
        }

        void ReleaseAll()
        {
            var releases = new List<OvertakeNative.Input>();
            foreach (string button in heldButtons)
            {
                uint down, up;
                OvertakeNative.ButtonFlags(button, out down, out up);
                releases.Add(OvertakeNative.MouseEvent(up));
            }
            foreach (ushort key in heldKeys) releases.Add(OvertakeNative.KeyEvent(key, true));
            if (!OvertakeNative.ReleaseInputs(releases.ToArray()))
                throw new InvalidOperationException("Windows could not release held desktop input.");
            heldButtons.Clear();
            heldKeys.Clear();
        }

        void ExecuteInput(Dictionary<string, object> act, Dictionary<string, object> reply, ref bool inputChanged)
        {
            string op = (GetStr(act, "op") ?? GetStr(act, "type") ?? "").ToLowerInvariant();
            if (op == "wait")
            {
                stop.WaitHandle.WaitOne(Math.Max(0, Math.Min(5000, GetInt(act, "ms"))));
                stop.ThrowIfCancellationRequested();
            }
            else lock (inputGate)
            {
                stop.ThrowIfCancellationRequested();
                int? x = null, y = null;
                if (act.ContainsKey("x") && act.ContainsKey("y"))
                {
                    x = GetInt(act, "x");
                    y = GetInt(act, "y");
                }
                string button = GetStr(act, "button", "left").ToLowerInvariant();
                bool previouslyChanged = inputChanged;
                inputChanged = true;
                switch (op)
                {
                    case "move":
                        OvertakeNative.Move(GetInt(act, "x"), GetInt(act, "y"));
                        break;
                    case "click":
                    case "double_click":
                    case "triple_click":
                        int count = op == "double_click" ? 2 : op == "triple_click" ? 3 : GetInt(act, "clicks", GetInt(act, "count", 1));
                        var modifiers = new List<ushort>();
                        object values;
                        if (act.TryGetValue("modifiers", out values) && values is IEnumerable)
                            foreach (object value in (IEnumerable)values)
                            {
                                ushort key = Key(Convert.ToString(value));
                                if (!heldKeys.Contains(key) && !modifiers.Contains(key)) modifiers.Add(key);
                            }
                        OvertakeNative.ClickAt(x, y, button, count, modifiers, FastClickDelayMs);
                        break;
                    case "mouse_down":
                    case "mouse_up":
                        bool pressing = op == "mouse_down";
                        if (pressing && x.HasValue) OvertakeNative.Move(x.Value, y.Value);
                        uint down, up;
                        OvertakeNative.ButtonFlags(button, out down, out up);
                        OvertakeNative.Inject(OvertakeNative.MouseEvent(pressing ? down : up));
                        if (pressing) heldButtons.Add(button);
                        else heldButtons.Remove(button);
                        break;
                    case "key_down":
                    case "key_up":
                        ushort vk = Key(GetStr(act, "key"));
                        bool release = op == "key_up";
                        OvertakeNative.Inject(OvertakeNative.KeyEvent(vk, release));
                        if (release) heldKeys.Remove(vk);
                        else heldKeys.Add(vk);
                        break;
                    case "key_press":
                        string name = GetStr(act, "key");
                        string character = GetStr(act, "character", "");
                        if (!String.IsNullOrEmpty(name) || (character.Length != 0 && heldKeys.Count != 0))
                            PressKeys(new[] { Key(String.IsNullOrEmpty(name) ? character : name) });
                        else OvertakeNative.TypeText(character);
                        break;
                    case "shortcut":
                    case "keypress":
                        object keys;
                        if (!act.TryGetValue("keys", out keys) || !(keys is IEnumerable) || keys is string)
                            keys = GetStr(act, "shortcut", "").Split('+');
                        var combo = new List<ushort>();
                        foreach (object value in (IEnumerable)keys)
                            if (!String.IsNullOrWhiteSpace(Convert.ToString(value))) combo.Add(Key(Convert.ToString(value)));
                        PressKeys(combo);
                        break;
                    case "release_all":
                        ReleaseAll();
                        break;
                    case "type":
                        if (x.HasValue)
                        {
                            OvertakeNative.ClickAt(x, y, "left", 1, new ushort[0], FastClickDelayMs);
                            Thread.Sleep(40);
                        }
                        OvertakeNative.TypeText(GetStr(act, "text", ""));
                        break;
                    case "scroll":
                        if (x.HasValue) OvertakeNative.Move(x.Value, y.Value);
                        string direction = GetStr(act, "direction");
                        if (!String.IsNullOrEmpty(direction))
                        {
                            int steps = GetInt(act, "amount", GetInt(act, "wheel_times", 3));
                            OvertakeNative.Scroll(0, 0, false, direction, Math.Max(1, Math.Min(50, steps)));
                        }
                        else
                        {
                            ScrollDelta(OvertakeNative.Wheel, GetInt(act, "dy"));
                            ScrollDelta(OvertakeNative.HorizontalWheel, GetInt(act, "dx"));
                        }
                        break;
                    default:
                        inputChanged = previouslyChanged;
                        throw new ArgumentException("Unsupported op: " + op);
                }
            }
            reply["executed"] = GetInt(reply, "executed") + 1;
        }

        void PressKeys(IList<ushort> keys)
        {
            var inputs = new List<OvertakeNative.Input>();
            foreach (ushort key in keys) inputs.Add(OvertakeNative.KeyEvent(key, false));
            for (int n = keys.Count - 1; n >= 0; n--)
                if (!heldKeys.Contains(keys[n])) inputs.Add(OvertakeNative.KeyEvent(keys[n], true));
            OvertakeNative.Inject(inputs.ToArray());
        }

        static void ScrollDelta(uint wheel, int pixels)
        {
            if (pixels == 0) return;
            int delta = (int)Math.Round(pixels * 1.2);
            if (Math.Abs(delta) < 120) delta = pixels > 0 ? 120 : -120;
            OvertakeNative.Inject(OvertakeNative.MouseEvent(wheel, delta));
        }

        async Task ExecuteSingleInput(Dictionary<string, object> request, VideoPump video, Dictionary<string, object> reply)
        {
            bool inputChanged = false;
            Exception error = null;
            try { ExecuteInput(request, reply, ref inputChanged); }
            catch (Exception ex) { error = ex; }
            if (inputChanged) reply["frame_seq"] = await video.ForceFrame(true, stop).ConfigureAwait(false);
            if (error != null) System.Runtime.ExceptionServices.ExceptionDispatchInfo.Capture(error).Throw();
        }

        void FailRequest(Dictionary<string, object> reply, Exception error, bool releaseInput)
        {
            bool firstError = (bool)reply["ok"];
            reply["ok"] = false;
            reply["error"] = firstError ? error.Message : GetStr(reply, "error") + " " + error.Message;
            if (firstError && releaseInput)
                lock (inputGate)
                {
                    try { ReleaseAll(); }
                    catch (Exception releaseError) { reply["error"] = error.Message + " " + releaseError.Message; }
                }
        }

        async Task ControlLoop(ClientWebSocket socket, VideoPump video)
        {
            var buffer = new ArraySegment<byte>(new byte[8192]);
            Task<string> receive = null;
            Task<Dictionary<string, object>> powerShell = null;
            CancellationTokenSource commandStop = null;
            try
            {
                while (true)
                {
                    if (receive == null) receive = ReceiveText(socket, buffer);
                    if (powerShell != null &&
                        await Task.WhenAny(powerShell, receive).ConfigureAwait(false) == powerShell)
                    {
                        await SendJson(socket, await powerShell.ConfigureAwait(false)).ConfigureAwait(false);
                        powerShell = null;
                        commandStop.Dispose();
                        commandStop = null;
                        continue;
                    }
                    string raw = await receive.ConfigureAwait(false);
                    receive = null;
                    if (raw == null)
                    {
                        await AcknowledgeClose(socket, stop).ConfigureAwait(false);
                        return;
                    }
                    var request = json.Deserialize<Dictionary<string, object>>(raw);
                    string op = GetStr(request, "op", "").ToLowerInvariant();
                    var reply = new Dictionary<string, object> {
                        { "type", "res" }, { "id", GetStr(request, "id", "") }, { "ok", true }
                    };
                    try
                    {
                        if (powerShell != null)
                        {
                            if (op != "cancel_cmd" && op != "release_all")
                                throw new InvalidOperationException("A PowerShell command is still running.");
                            commandStop.Cancel();
                            await powerShell.ConfigureAwait(false);
                        }
                        switch (op)
                        {
                            case "ping":
                            case "quit":
                            case "cancel_cmd":
                                break;
                            case "powershell":
                                int timeout = GetInt(request, "timeout_ms", 15000);
                                string command = GetStr(request, "command", "");
                                commandStop = CancellationTokenSource.CreateLinkedTokenSource(stop);
                                CancellationToken token = commandStop.Token;
                                powerShell = Task.Run(() => {
                                    try
                                    {
                                        reply["result"] = OvertakeNative.RunPowerShell(
                                            command, Math.Max(1000, Math.Min(30000, timeout)), token);
                                    }
                                    catch (Exception ex)
                                    {
                                        reply["ok"] = false;
                                        reply["error"] = token.IsCancellationRequested ? "PowerShell command cancelled." : ex.Message;
                                    }
                                    return reply;
                                });
                                continue;
                            case "config":
                                reply["result"] = video.Configure(request);
                                break;
                            case "capture_now":
                                reply["frame_seq"] = await video.ForceFrame(false, stop).ConfigureAwait(false);
                                break;
                            case "batch":
                                reply["executed"] = 0;
                                bool batchChanged = false;
                                bool awaitFrame = !request.ContainsKey("await_frame") || request["await_frame"] == null
                                    || Convert.ToBoolean(request["await_frame"]);
                                var execTimer = Stopwatch.StartNew();
                                try
                                {
                                    foreach (object action in (IEnumerable)request["actions"])
                                        ExecuteInput((Dictionary<string, object>)action, reply, ref batchChanged);
                                }
                                catch (Exception ex) { FailRequest(reply, ex, releaseInput: true); }
                                execTimer.Stop();
                                reply["exec_ms"] = Math.Round(execTimer.Elapsed.TotalMilliseconds, 1);
                                if (batchChanged)
                                {
                                    if (awaitFrame) reply["frame_seq"] = await video.ForceFrame(true, stop).ConfigureAwait(false);
                                    else video.RequestFrame(true);
                                }
                                break;
                            default:
                                await ExecuteSingleInput(request, video, reply).ConfigureAwait(false);
                                break;
                        }
                    }
                    catch (Exception ex)
                    {
                        FailRequest(reply, ex, releaseInput: op == "batch" && reply.ContainsKey("executed"));
                    }
                    await SendJson(socket, reply).ConfigureAwait(false);
                    if (op == "quit" && (bool)reply["ok"])
                    {
                        await socket.CloseOutputAsync(WebSocketCloseStatus.NormalClosure, "", stop).ConfigureAwait(false);
                        return;
                    }
                }
            }
            finally
            {
                if (commandStop != null)
                {
                    commandStop.Cancel();
                    try { powerShell.GetAwaiter().GetResult(); }
                    finally { commandStop.Dispose(); }
                }
            }
        }

        Task SendJson(ClientWebSocket socket, Dictionary<string, object> value)
        {
            byte[] data = Encoding.UTF8.GetBytes(json.Serialize(value));
            return socket.SendAsync(new ArraySegment<byte>(data), WebSocketMessageType.Text, true, stop);
        }

        async Task<string> ReceiveText(ClientWebSocket socket, ArraySegment<byte> buffer)
        {
            using (var message = new MemoryStream())
            {
                WebSocketReceiveResult part;
                do
                {
                    part = await socket.ReceiveAsync(buffer, stop).ConfigureAwait(false);
                    if (part.MessageType == WebSocketMessageType.Close) return null;
                    if (part.MessageType != WebSocketMessageType.Text || message.Length + part.Count > MessageLimit)
                        throw new InvalidDataException("Expected a control JSON text message.");
                    message.Write(buffer.Array, 0, part.Count);
                }
                while (!part.EndOfMessage);
                return Encoding.UTF8.GetString(message.GetBuffer(), 0, (int)message.Length);
            }
        }
    }

    private const int CURSOR_SHOWING = 0x00000001;
    private const uint DI_NORMAL = 0x0003;
    [StructLayout(LayoutKind.Sequential)]
    private struct POINT { public int X, Y; }

    [StructLayout(LayoutKind.Sequential)]
    private struct CURSORINFO { public int cbSize; public int flags; public IntPtr hCursor; public POINT ptScreenPos; }

    [StructLayout(LayoutKind.Sequential)]
    private struct ICONINFO { public int fIcon; public int xHotspot; public int yHotspot; public IntPtr hbmMask; public IntPtr hbmColor; }
    [DllImport("user32.dll")]
    private static extern bool GetCursorInfo(ref CURSORINFO pci);

    [DllImport("user32.dll")]
    private static extern bool GetIconInfo(IntPtr hIcon, out ICONINFO piconinfo);

    [DllImport("user32.dll")]
    private static extern bool DrawIconEx(IntPtr hdc, int xLeft, int yTop, IntPtr hIcon, int cxWidth, int cyHeight, int istep, IntPtr hbr, uint diFlags);

    [DllImport("gdi32.dll")]
    private static extern bool DeleteObject(IntPtr hObject);

    private static ImageCodecInfo FindJpegEncoder()
    {
        foreach (var c in ImageCodecInfo.GetImageEncoders())
            if (c.MimeType == "image/jpeg") return c;
        throw new InvalidOperationException("No JPEG encoder found");
    }

    private static void DrawSystemCursor(Graphics g, Rectangle bounds)
    {
        var ci = new CURSORINFO { cbSize = Marshal.SizeOf(typeof(CURSORINFO)) };
        if (!GetCursorInfo(ref ci) || (ci.flags & CURSOR_SHOWING) == 0 || ci.hCursor == IntPtr.Zero)
            return;
        int x = ci.ptScreenPos.X - bounds.X;
        int y = ci.ptScreenPos.Y - bounds.Y;
        ICONINFO ii;
        if (GetIconInfo(ci.hCursor, out ii))
        {
            x -= ii.xHotspot;
            y -= ii.yHotspot;
            if (ii.hbmMask != IntPtr.Zero) DeleteObject(ii.hbmMask);
            if (ii.hbmColor != IntPtr.Zero) DeleteObject(ii.hbmColor);
        }
        IntPtr hdc = g.GetHdc();
        try { DrawIconEx(hdc, x, y, ci.hCursor, 0, 0, 0, IntPtr.Zero, DI_NORMAL); }
        finally { g.ReleaseHdc(hdc); }
    }

    private sealed class Packet
    {
        public ArraySegment<byte> Data;
        public uint Seq;
        public TaskCompletionSource<uint> Sent;
    }

    private sealed class VideoPump : IDisposable
    {
        private readonly Rectangle bounds = OvertakeNative.PrimaryScreenBounds();
        private readonly ImageCodecInfo jpeg = FindJpegEncoder();
        private readonly Bitmap desktop;
        private readonly Graphics desktopGraphics;
        private readonly object captureGate = new object();
        private readonly object queueGate = new object();
        private readonly SemaphoreSlim ready = new SemaphoreSlim(0, 1);
        private readonly SemaphoreSlim trigger = new SemaphoreSlim(0, 1);
        private readonly SemaphoreSlim videoWrite = new SemaphoreSlim(1, 1);
        private readonly Stopwatch clock = Stopwatch.StartNew();
        private int pendingPostAction;
        private Bitmap output;
        private Graphics outputGraphics;
        private byte[] sampleRow;
        private Packet pending;
        private volatile int fps;
        private int maxDim, requestedQuality, quality;
        private bool dirtySkip = true;
        private uint seq, previousHash;
        private long lastFrameMs = -KeepaliveMs;

        public VideoPump(int fps, int maxDim, int quality)
        {
            desktop = new Bitmap(bounds.Width, bounds.Height, PixelFormat.Format24bppRgb);
            desktopGraphics = Graphics.FromImage(desktop);
            Configure(new Dictionary<string, object>
            {
                { "fps", fps }, { "max_dim", maxDim }, { "quality", quality }
            });
        }

        public Dictionary<string, object> Configure(Dictionary<string, object> request)
        {
            lock (captureGate)
            {
                int newFps = GetInt(request, "fps", fps);
                int newDim = GetInt(request, "max_dim", maxDim);
                int newQuality = GetInt(request, "quality", requestedQuality);
                object skip;
                bool newDirtySkip = request.TryGetValue("dirty_skip", out skip) ? Convert.ToBoolean(skip) : dirtySkip;
                if (newFps < 1 || newFps > 60 || newDim < 1 || newDim > 4096 ||
                    newQuality < 50 || newQuality > 100)
                    throw new ArgumentOutOfRangeException("config", "Expected fps 1-60, max_dim 1-4096 and quality 50-100.");

                if (newDim != maxDim)
                {
                    Size size = OvertakeNative.OverviewSize(bounds.Size, newDim);
                    if (outputGraphics != null) outputGraphics.Dispose();
                    if (output != null) output.Dispose();
                    output = new Bitmap(size.Width, size.Height, PixelFormat.Format24bppRgb);
                    outputGraphics = Graphics.FromImage(output);
                    outputGraphics.InterpolationMode = InterpolationMode.Bilinear;
                    sampleRow = new byte[size.Width * 3];
                    lastFrameMs = -KeepaliveMs;
                }
                if (request.ContainsKey("quality")) quality = newQuality;
                fps = newFps;
                maxDim = newDim;
                requestedQuality = newQuality;
                dirtySkip = newDirtySkip;

                return new Dictionary<string, object>
                {
                    { "screen_w", bounds.Width }, { "screen_h", bounds.Height },
                    { "out_w", output.Width }, { "out_h", output.Height },
                    { "scale_x", (double)bounds.Width / output.Width },
                    { "scale_y", (double)bounds.Height / output.Height },
                    { "label", Environment.MachineName }, { "fps", fps },
                    { "max_dim", maxDim }, { "quality", quality }, { "dirty_skip", dirtySkip }
                };
            }
        }

        private uint SampleHash()
        {
            const int step = 8;
            var area = new Rectangle(Point.Empty, output.Size);
            BitmapData bits = output.LockBits(area, ImageLockMode.ReadOnly, output.PixelFormat);
            try
            {
                unchecked
                {
                    uint hash = 2166136261;
                    for (int y = 0; y < area.Height; y += step)
                    {
                        Marshal.Copy(IntPtr.Add(bits.Scan0, y * bits.Stride), sampleRow, 0, sampleRow.Length);
                        for (int x = 0; x < sampleRow.Length; x += step * 3)
                        {
                            int pixel = sampleRow[x] | (sampleRow[x + 1] << 8) | (sampleRow[x + 2] << 16);
                            hash = (hash ^ (uint)pixel) * 16777619;
                        }
                    }
                    return hash;
                }
            }
            finally { output.UnlockBits(bits); }
        }

        private Packet Capture(bool required, bool postAction, bool awaitSend = true)
        {
            lock (captureGate)
            {
                ulong captureUs = (ulong)(Stopwatch.GetTimestamp() * TickToUs);
                desktopGraphics.CopyFromScreen(bounds.Location, Point.Empty, bounds.Size, CopyPixelOperation.SourceCopy);
                // Composite before scaling so the cursor and its hotspot follow desktop coordinates.
                DrawSystemCursor(desktopGraphics, bounds);
                outputGraphics.DrawImage(desktop, new Rectangle(Point.Empty, output.Size),
                    new Rectangle(Point.Empty, desktop.Size), GraphicsUnit.Pixel);
                outputGraphics.Flush();

                long now = clock.ElapsedMilliseconds;
                uint hash = SampleHash();
                if (!required && dirtySkip && hash == previousHash && now - lastFrameMs < KeepaliveMs)
                    return null;

                var packet = new Packet { Seq = ++seq };
                if (required && awaitSend) packet.Sent = new TaskCompletionSource<uint>(TaskCreationOptions.RunContinuationsAsynchronously);
                using (var jpegBytes = new MemoryStream())
                using (var encoder = new EncoderParameters(1))
                {
                    encoder.Param[0] = new EncoderParameter(System.Drawing.Imaging.Encoder.Quality, (long)quality);
                    output.Save(jpegBytes, jpeg, encoder);
                    int jpegLength = (int)jpegBytes.Length;
                    int length = FrameHeaderSize + jpegLength;
                    if (length > MessageLimit) throw new InvalidOperationException("JPEG exceeds the relay message limit.");
                    byte[] data = new byte[length];
                    using (var writer = new BinaryWriter(new MemoryStream(data)))
                    {
                        writer.Write(FrameMagic);
                        writer.Write(packet.Seq);
                        writer.Write(captureUs);
                        writer.Write((ushort)output.Width);
                        writer.Write((ushort)output.Height);
                        writer.Write((byte)1); // JPEG
                        writer.Write((byte)(postAction ? 1 : 0));
                    }
                    Buffer.BlockCopy(jpegBytes.GetBuffer(), 0, data, FrameHeaderSize, jpegLength);
                    packet.Data = new ArraySegment<byte>(data);
                }
                lock (queueGate)
                {
                    // Periodic frames replace older waiting frames. An RPC frame
                    // retains the slot until the sender takes it.
                    if (pending != null && pending.Sent != null) return null;
                    bool signal = pending == null;
                    pending = packet;
                    if (signal) ready.Release();
                }
                previousHash = hash;
                lastFrameMs = now;
                return packet;
            }
        }

        public async Task CaptureLoop(CancellationToken stop)
        {
            const int MaxCaptureFailures = 10, CaptureRetryMs = 100;
            int failures = 0;
            while (!stop.IsCancellationRequested)
            {
                long start = clock.ElapsedMilliseconds;
                bool requested = Interlocked.Exchange(ref pendingPostAction, 0) != 0;
                bool retry = false;
                try
                {
                    Capture(requested, requested, awaitSend: false);
                    failures = 0;
                }
                catch (ExternalException)
                {
                    stop.ThrowIfCancellationRequested();
                    if (++failures >= MaxCaptureFailures) throw;
                    if (requested) Interlocked.Exchange(ref pendingPostAction, 1);
                    retry = true;
                }
                if (retry)
                {
                    await Task.Delay(CaptureRetryMs, stop).ConfigureAwait(false);
                    continue;
                }
                if (Volatile.Read(ref pendingPostAction) != 0) continue;
                int delay = Math.Max(1, KeepaliveMs / fps - (int)(clock.ElapsedMilliseconds - start));
                await trigger.WaitAsync(delay, stop).ConfigureAwait(false);
            }
        }

        public async Task<uint> ForceFrame(bool postAction, CancellationToken stop)
        {
            stop.ThrowIfCancellationRequested();
            Packet packet = Capture(true, postAction, awaitSend: true);
            using (stop.Register(() => packet.Sent.TrySetCanceled()))
                return await packet.Sent.Task.ConfigureAwait(false);
        }

        public void RequestFrame(bool postAction)
        {
            if (postAction) Interlocked.Exchange(ref pendingPostAction, 1);
            if (trigger.CurrentCount == 0)
            {
                try { trigger.Release(); }
                catch (SemaphoreFullException) { }
                catch (ObjectDisposedException) { }
            }
        }

        public async Task SendLoop(ClientWebSocket socket, CancellationToken stop)
        {
            while (true)
            {
                await ready.WaitAsync(stop).ConfigureAwait(false);
                Packet packet;
                lock (queueGate)
                {
                    packet = pending;
                    pending = null;
                }
                await videoWrite.WaitAsync(stop).ConfigureAwait(false);
                long start = clock.ElapsedMilliseconds;
                try
                {
                    if (socket.State != WebSocketState.Open) return;
                    await socket.SendAsync(packet.Data, WebSocketMessageType.Binary, true, stop).ConfigureAwait(false);
                }
                finally { videoWrite.Release(); }
                long elapsed = clock.ElapsedMilliseconds - start;
                if (elapsed > SlowSendMs)
                {
                    lock (captureGate)
                        if (quality > MinQuality) quality = Math.Max(MinQuality, quality - 5);
                }
                if (packet.Sent != null) packet.Sent.TrySetResult(packet.Seq);
            }
        }

        public async Task WaitForClose(ClientWebSocket socket, CancellationToken stop)
        {
            var buffer = new ArraySegment<byte>(new byte[1024]);
            while (!stop.IsCancellationRequested)
            {
                var message = await socket.ReceiveAsync(buffer, stop).ConfigureAwait(false);
                if (message.MessageType != WebSocketMessageType.Close) continue;
                await videoWrite.WaitAsync(stop).ConfigureAwait(false);
                try { await AcknowledgeClose(socket, stop).ConfigureAwait(false); }
                finally { videoWrite.Release(); }
                return;
            }
        }

        public void Dispose()
        {
            ready.Dispose();
            trigger.Dispose();
            videoWrite.Dispose();
            outputGraphics.Dispose();
            output.Dispose();
            desktopGraphics.Dispose();
            desktop.Dispose();
        }
    }

}
'@ -ReferencedAssemblies 'System.dll', 'System.Drawing.dll', 'System.Windows.Forms.dll', 'System.Web.Extensions.dll'

[OvertakeNative]::EnableDpiAwareness()

function Get-Integer($Value, [int]$Minimum, [int]$Maximum, [string]$Name) {
    if (($Value -isnot [int] -and $Value -isnot [long]) -or $Value -lt $Minimum -or $Value -gt $Maximum) {
        throw "$Name must be an integer from $Minimum through $Maximum."
    }
    return [int]$Value
}

function Get-ScreenInfo {
    $bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    if ($bounds.Width -lt 1 -or $bounds.Height -lt 1) { throw 'No interactive primary screen is available.' }
    $size = [OvertakeNative]::OverviewSize($bounds.Size, $OverviewMaxDimension)
    return @{
        Bounds = $bounds
        Width = $size.Width
        Height = $size.Height
    }
}

function Get-ScreenPoint($Location) {
    if ($Location -isnot [array] -or $Location.Count -ne 2) { throw 'Expected two integer screen coordinates.' }
    $screen = Get-ScreenInfo
    $x = Get-Integer $Location[0] 0 ($screen.Width - 1) 'X coordinate'
    $y = Get-Integer $Location[1] 0 ($screen.Height - 1) 'Y coordinate'
    $mappedX = $screen.Bounds.X + [Math]::Min(
        [int][Math]::Round($x * $screen.Bounds.Width / [double]$screen.Width),
        $screen.Bounds.Width - 1
    )
    $mappedY = $screen.Bounds.Y + [Math]::Min(
        [int][Math]::Round($y * $screen.Bounds.Height / [double]$screen.Height),
        $screen.Bounds.Height - 1
    )
    return @([int]$mappedX, [int]$mappedY)
}

function New-TextBlock([string]$Text) {
    return @{ type = 'text'; text = $Text }
}

function Invoke-ScreenCapture($Arguments) {
    $screen = Get-ScreenInfo
    $left = 0
    $top = 0
    $width = 0
    $height = 0
    $region = $false
    $forceKeyframe = $Arguments.force_keyframe -eq $true
    if ($null -ne $Arguments.region) {
        if ($Arguments.region.Count -ne 4) { throw 'Expected four integer screenshot coordinates.' }
        $left = Get-Integer $Arguments.region[0] 0 ($screen.Bounds.Width - 1) 'Region x'
        $top = Get-Integer $Arguments.region[1] 0 ($screen.Bounds.Height - 1) 'Region y'
        $width = Get-Integer $Arguments.region[2] 1 $screen.Bounds.Width 'Region width'
        $height = Get-Integer $Arguments.region[3] 1 $screen.Bounds.Height 'Region height'
        $region = $true
    }
    return [OvertakeNative]::Screenshot($left, $top, $width, $height, $region, $forceKeyframe)
}

function ConvertTo-OvertakeAction([string]$Tool, $Arguments) {
    $action = @{ Tool = $Tool }
    switch ($Tool) {
        'Move' { $action.Point = Get-ScreenPoint $Arguments.loc }
        { $_ -in @('Click', 'Drag') } {
            $action.Point = Get-ScreenPoint $Arguments.loc
            $action.Button = $Arguments.button
            if ($null -eq $action.Button) { $action.Button = 'left' }
            if ($action.Button -isnot [string] -or $action.Button -cnotin @('left', 'right', 'middle')) {
                throw 'Expected a left, right, or middle mouse button.'
            }
            if ($Tool -eq 'Drag') {
                $action.End = Get-ScreenPoint $Arguments.to
                break
            }
            $action.Clicks = if ($null -eq $Arguments.clicks) { 1 } else { Get-Integer $Arguments.clicks 1 3 'Click count' }
            $action.Control = $false
            $action.Shift = $false
            if ($null -ne $Arguments.PSObject.Properties['modifiers']) {
                if ($Arguments.modifiers -isnot [array]) { throw 'Expected a click modifiers array.' }
                foreach ($modifier in $Arguments.modifiers) {
                    if ($modifier -isnot [string] -or $modifier -notin @('ctrl', 'shift')) {
                        throw 'Expected only ctrl and/or shift click modifiers.'
                    }
                    if ($modifier -eq 'ctrl') { $action.Control = $true }
                    else { $action.Shift = $true }
                }
            }
        }
        'Type' {
            $action.Text = $Arguments.text
            if ($action.Text -isnot [string] -or $action.Text.Length -gt $MaxTypeCharacters) {
                throw "Expected text up to $MaxTypeCharacters UTF-16 code units."
            }
            if ($null -ne $Arguments.loc) { $action.Point = Get-ScreenPoint $Arguments.loc }
        }
        'Shortcut' {
            $action.Shortcut = $Arguments.shortcut
            if ($action.Shortcut -isnot [string] -or -not [OvertakeNative]::SupportsShortcut($action.Shortcut)) {
                throw 'That shortcut is outside the supported desktop controls.'
            }
        }
        'Scroll' {
            $action.Direction = $Arguments.direction
            if ($action.Direction -isnot [string] -or $action.Direction -cnotin @('up', 'down', 'left', 'right')) {
                throw 'Expected one of up, down, left, or right.'
            }
            $action.Steps = if ($null -eq $Arguments.wheel_times) { 1 } else { Get-Integer $Arguments.wheel_times 1 50 'Wheel steps' }
            $action.Move = $null -ne $Arguments.loc
            $action.Point = if ($action.Move) { Get-ScreenPoint $Arguments.loc } else { @(0, 0) }
        }
        default { throw 'Expected one of Click, Type, Shortcut, Scroll, Move, or Drag.' }
    }
    return $action
}

function Invoke-OvertakeAction($Action) {
    $point = $Action.Point
    switch ($Action.Tool) {
        'Move' {
            [OvertakeNative]::Move($point[0], $point[1])
            return New-TextBlock 'Moved the pointer.'
        }
        'Drag' {
            $end = $Action.End
            [OvertakeNative]::Drag($point[0], $point[1], $end[0], $end[1], $Action.Button)
            return New-TextBlock 'Dragged the pointer.'
        }
        'Click' {
            [OvertakeNative]::Click($point[0], $point[1], $Action.Button, $Action.Clicks, $Action.Control, $Action.Shift)
            return New-TextBlock 'Clicked the screen.'
        }
        'Type' {
            if ($null -ne $point) {
                [OvertakeNative]::Click($point[0], $point[1], 'left', 1, $false, $false)
                Start-Sleep -Milliseconds $ClickDelayMs
            }
            [OvertakeNative]::TypeText($Action.Text)
            return New-TextBlock 'Typed the requested text.'
        }
        'Shortcut' {
            [OvertakeNative]::Shortcut($Action.Shortcut)
            return New-TextBlock 'Pressed the requested shortcut.'
        }
        'Scroll' {
            [OvertakeNative]::Scroll($point[0], $point[1], $Action.Move, $Action.Direction, $Action.Steps)
            return New-TextBlock 'Scrolled the screen.'
        }
    }
}

function Invoke-OvertakeTool([string]$Tool, $Arguments) {
    switch ($Tool) {
        'FastPlane' {
            switch ($Arguments.action) {
                'start' {
                    if ($Arguments.base_url -isnot [string] -or [string]::IsNullOrWhiteSpace($Arguments.base_url)) {
                        throw 'Expected a fast relay base_url.'
                    }
                    $fps = if ($null -eq $Arguments.fps) { 15 } else { Get-Integer $Arguments.fps 1 30 'Fast-plane fps' }
                    $maxDim = if ($null -eq $Arguments.max_dim) { $OverviewMaxDimension } else { Get-Integer $Arguments.max_dim 320 1920 'Fast-plane max_dim' }
                    $quality = if ($null -eq $Arguments.quality) { 80 } else { Get-Integer $Arguments.quality 50 95 'Fast-plane quality' }
                    $screen = [OvertakeFastPlane]::Start($Arguments.base_url, $fps, $maxDim, $quality)
                    return New-TextBlock (@{
                        connected = $true
                        screen_w = $screen['screen_w']; screen_h = $screen['screen_h']
                        out_w = $screen['out_w']; out_h = $screen['out_h']
                    } | ConvertTo-Json -Compress)
                }
                'stop' {
                    [OvertakeFastPlane]::Stop()
                    return New-TextBlock (@{ stopped = $true } | ConvertTo-Json -Compress)
                }
                default { throw 'Expected a FastPlane action of start or stop.' }
            }
        }
        'Screenshot' { return Invoke-ScreenCapture $Arguments }
        'App' {
            if ($Arguments.name -ne 'notepad' -or ($null -ne $Arguments.mode -and $Arguments.mode -ne 'launch')) {
                throw 'Only launching Notepad is enabled in this overtake procedure session.'
            }
            $process = Start-Process -FilePath (Join-Path $env:SystemRoot 'System32\notepad.exe') -PassThru
            return New-TextBlock "Opened Notepad (PID $($process.Id))."
        }
        { $_ -in @('Click', 'Type', 'Shortcut', 'Scroll', 'Move', 'Drag') } {
            return Invoke-OvertakeAction (ConvertTo-OvertakeAction $Tool $Arguments)
        }
        'Act' {
            $actions = $Arguments.actions
            if ($actions -isnot [array] -or $actions.Count -lt 1 -or $actions.Count -gt $MaxBatchActions) {
                throw "Expected an array of 1 through $MaxBatchActions actions (0 executed)."
            }
            $validated = @(
                for ($i = 0; $i -lt $actions.Count; $i++) {
                    $action = $actions[$i]
                    try {
                        if ($action -isnot [pscustomobject] -or $action.type -isnot [string]) {
                            throw 'Expected an action object with a type.'
                        }
                        ConvertTo-OvertakeAction $action.type $action
                    } catch {
                        throw "Action $($i + 1) invalid (0 executed): $($_.Exception.GetBaseException().Message)"
                    }
                }
            )
            for ($i = 0; $i -lt $validated.Count; $i++) {
                try {
                    $null = Invoke-OvertakeAction $validated[$i]
                } catch {
                    throw "Action $($i + 1) failed after $i completed: $($_.Exception.GetBaseException().Message)"
                }
                if ($i + 1 -lt $validated.Count) {
                    switch ($validated[$i].Tool) {
                        'Click' { Start-Sleep -Milliseconds $ClickDelayMs }
                        { $_ -in @('Shortcut', 'Scroll') } { Start-Sleep -Milliseconds $InputSettleMs }
                    }
                }
            }
            return New-TextBlock (@{ executed = $validated.Count } | ConvertTo-Json -Compress)
        }
        'PowerShell' {
            $command = $Arguments.command
            if ($command -isnot [string] -or $command.Length -lt 1 -or $command.Length -gt $MaxCommandCharacters) {
                throw "Provide a PowerShell command of 1 through $MaxCommandCharacters characters."
            }
            $timeout = if ($null -eq $Arguments.timeout_ms) { 15000 } else { Get-Integer $Arguments.timeout_ms 1000 30000 'PowerShell timeout' }
            $result = [OvertakeNative]::RunPowerShell($command, $timeout)
            return New-TextBlock ($result | ConvertTo-Json -Compress)
        }
        default { throw 'That tool is outside the supported desktop controls.' }
    }
}

if ($script:OvertakeNonce -notmatch '^[a-f0-9]{32}$') { throw 'The XIAO did not provide a valid overtake procedure session.' }
if ($null -eq $script:OvertakeSerial -or -not $script:OvertakeSerial.IsOpen) { throw 'The XIAO serial link is not open.' }

$Nonce = $script:OvertakeNonce
$serial = $script:OvertakeSerial
$encoding = [System.Text.UTF8Encoding]::new($false, $true)
$stream = $serial.BaseStream

function Read-ExactBytes([System.IO.Stream]$Source, [int]$Count, [bool]$AllowEof = $false) {
    $bytes = New-Object byte[] $Count
    $offset = 0
    while ($offset -lt $Count) {
        $read = $Source.Read($bytes, $offset, $Count - $offset)
        if ($read -eq 0) {
            if ($AllowEof -and $offset -eq 0) { return $null }
            throw 'The XIAO serial link ended mid-frame.'
        }
        $offset += $read
    }
    return ,$bytes
}

function Read-OvertakeFrame {
    $header = Read-ExactBytes $stream 4 $true
    if ($null -eq $header) { return $null }
    $length = [BitConverter]::ToUInt32($header, 0)
    if ($length -lt 2 -or $length -gt $MaxCallCharacters) { throw 'The XIAO sent an invalid or oversized request.' }
    return $encoding.GetString((Read-ExactBytes $stream ([int]$length)))
}

function Write-OvertakeFrame($Value) {
    $json = $Value | ConvertTo-Json -Compress -Depth 8
    $payload = $encoding.GetBytes($json)
    if ($payload.Length -gt $MaxResultBytes) { throw 'The desktop response exceeds the overtake procedure message limit.' }
    $header = [BitConverter]::GetBytes([uint32]$payload.Length)
    $stream.Write($header, 0, $header.Length)
    $stream.Write($payload, 0, $payload.Length)
    $stream.Flush()
}

function Write-ScreenshotFrame([string]$Id, [OvertakeNative+ScreenUpdate]$Update) {
    $idBytes = $encoding.GetBytes($Id)
    if ($idBytes.Length -lt 1 -or $idBytes.Length -gt 128) { throw 'The screenshot request ID is invalid.' }
    $body = New-Object IO.MemoryStream
    $writer = New-Object IO.BinaryWriter($body, $encoding, $true)
    try {
        $writer.Write([byte[]](74, 82, 83, 50))
        $writer.Write([byte]1)
        $writer.Write([byte]$Update.Kind)
        $writer.Write([uint16]0)
        $writer.Write([uint16]$idBytes.Length)
        $writer.Write([uint16]$Update.Width)
        $writer.Write([uint16]$Update.Height)
        $writer.Write([uint16]$Update.X)
        $writer.Write([uint16]$Update.Y)
        $writer.Write([uint16]$Update.PatchWidth)
        $writer.Write([uint16]$Update.PatchHeight)
        $writer.Write([uint32]$Update.Payload.Length)
        $writer.Write([uint32]$Update.BaseCrc)
        $writer.Write([uint32]$Update.PayloadCrc)
        $writer.Write([uint32]$Update.FrameCrc)
        $writer.Write($idBytes)
        $writer.Write([byte[]]$Update.Payload)
        $writer.Flush()
        if ($body.Length -gt $MaxResultBytes) { throw 'The desktop response exceeds the overtake procedure message limit.' }
        $header = [BitConverter]::GetBytes([uint32]$body.Length)
        $stream.Write($header, 0, $header.Length)
        $body.Position = 0
        $body.CopyTo($stream)
        $stream.Flush()
    } finally {
        $writer.Dispose()
        $body.Dispose()
    }
}

function New-HelperHello([string]$SessionNonce, [string]$RawLabel) {
    $caps = @('act_v1', 'focused_type_v1', 'office_keys_v1', 'click_modifiers_v1', 'fast_plane_v1', 'pointer_actions_v1', 'overview_1280_v1')
    $label = if ([string]::IsNullOrWhiteSpace($RawLabel)) { 'Windows PC' } else { $RawLabel.Trim() }
    if ($label.Length -gt 128) { $label = $label.Substring(0, 128) }
    $hello = @{ type = 'helper'; version = 2; nonce = $SessionNonce; label = $label; capabilities = $caps }
    if ($encoding.GetByteCount(($hello | ConvertTo-Json -Compress)) -ge 512) {
        $hello.label = 'Windows PC'
    }
    return $hello
}

try {
    Write-OvertakeFrame (New-HelperHello $Nonce $env:COMPUTERNAME)
    Write-Host 'Connected to Jarvis. Screen sharing and desktop control are active.'
    Write-Host 'Unplug the XIAO or press Ctrl+C to end the overtake procedure.'

    try {
        while ($serial.IsOpen) {
            $line = Read-OvertakeFrame
            if ($null -eq $line) { break }
            $call = $line | ConvertFrom-Json
            if ($call.type -eq 'end') { break }
            if ($call.type -eq 'ping') {
                Write-OvertakeFrame @{ type = 'pong' }
                continue
            }
            if ($call.type -ne 'call' -or $call.id -isnot [string] -or $call.tool -isnot [string] -or $null -eq $call.arguments) {
                throw 'The XIAO sent an invalid request.'
            }
            $response = @{ type = 'result'; id = $call.id }
            $screenResult = $null
            try {
                $result = Invoke-OvertakeTool $call.tool $call.arguments
                if ($call.tool -eq 'Screenshot') {
                    $screenResult = $result
                } else {
                    $response.content = @($result)
                    Write-Host "$($call.tool) completed"
                }
            } catch {
                $message = $_.Exception.GetBaseException().Message
                $response.error = if ($message.Length -gt 500) { $message.Substring(0, 500) } else { $message }
            }
            if ($null -ne $screenResult) {
                Write-ScreenshotFrame $call.id $screenResult
                continue
            }
            Write-OvertakeFrame $response
        }
    } catch {
        Write-Host "Overtake procedure transport error: $($_.Exception.GetBaseException().Message)"
        try { $serial.Close() } catch { }
    }
} finally {
    try { [OvertakeFastPlane]::Stop() } catch { }
    Write-Host 'Overtake procedure ended. This PC is disconnected.'
}
