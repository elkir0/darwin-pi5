// Native.cs: the calls into the system libraries of Windows that the shell needs and Windows
// Forms does not give: where the libraries are looked for, a job that ends the engine and its
// children when the shell is gone, the PC kept awake while the work goes on, a reason given for
// the window at the shutdown of Windows, one window at a time, and the browser opened on a page.
// Every call says where its library is: the folder of the system alone.
// SPDX-License-Identifier: MIT
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;

namespace DarwinPi5.Installer
{
    internal static class Native
    {
        // ---- where the libraries are looked for -------------------------------------------------

        /// <summary>Of <c>SetDefaultDllDirectories</c>: the folder of the system, and those that
        /// <c>AddDllDirectory</c> named (which is how WebView2 finds its loader).</summary>
        public const uint LoadLibrarySearchSystem32 = 0x00000800;

        public const uint LoadLibrarySearchUserDirs = 0x00000400;

        /// <summary>The first call of the program. From then on, a library is looked for in the
        /// folder of the system and in those named since, never in the folder of the program nor
        /// in the path: a file put beside the program cannot take the place of one of the system.
        /// Windows 8 and later: the shell wants Windows 10.</summary>
        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool SetDefaultDllDirectories(uint flags);

        /// <summary><c>SetDefaultDllDirectories</c>, said when it is refused.</summary>
        public static void LookForLibrariesInSystem()
        {
            if (!SetDefaultDllDirectories(LoadLibrarySearchSystem32 | LoadLibrarySearchUserDirs))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }
        }

        // ---- a job for the engine ----------------------------------------------------------------

        /// <summary>Of <c>JOBOBJECT_EXTENDED_LIMIT_INFORMATION</c>: the job ends all its processes
        /// when its last handle is closed.</summary>
        private const uint JobObjectLimitKillOnJobClose = 0x00002000;

        /// <summary>Of <c>SetInformationJobObject</c>.</summary>
        private const int JobObjectExtendedLimitInformation = 9;

        [StructLayout(LayoutKind.Sequential)]
        private struct JOBOBJECT_BASIC_LIMIT_INFORMATION
        {
            public long PerProcessUserTimeLimit;
            public long PerJobUserTimeLimit;
            public uint LimitFlags;
            public UIntPtr MinimumWorkingSetSize;
            public UIntPtr MaximumWorkingSetSize;
            public uint ActiveProcessLimit;
            public UIntPtr Affinity;
            public uint PriorityClass;
            public uint SchedulingClass;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct IO_COUNTERS
        {
            public ulong ReadOperationCount;
            public ulong WriteOperationCount;
            public ulong OtherOperationCount;
            public ulong ReadTransferCount;
            public ulong WriteTransferCount;
            public ulong OtherTransferCount;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        {
            public JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
            public IO_COUNTERS IoInfo;
            public UIntPtr ProcessMemoryLimit;
            public UIntPtr JobMemoryLimit;
            public UIntPtr PeakProcessMemoryUsed;
            public UIntPtr PeakJobMemoryUsed;
        }

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        private static extern IntPtr CreateJobObject(IntPtr attributes, string? name);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool SetInformationJobObject(
            IntPtr job,
            int informationClass,
            ref JOBOBJECT_EXTENDED_LIMIT_INFORMATION information,
            uint length);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool TerminateJobObject(IntPtr job, uint exitCode);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool CloseHandle(IntPtr handle);

        /// <summary>A job whose processes end when the shell is gone, even if it is killed: its
        /// handle is held by the shell alone, and Windows closes it at its end.</summary>
        public sealed class EngineJob : IEngineEnd
        {
            // A thread of the link may end the job while the window lets it go: a handle that is
            // closed may be, an instant later, the one of the job of the next engine.
            private readonly object gate = new object();
            private IntPtr handle;

            public EngineJob()
            {
                // No name: another program cannot open it and keep the engine alive.
                handle = CreateJobObject(IntPtr.Zero, null);
                if (handle == IntPtr.Zero)
                {
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                }
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = new JOBOBJECT_EXTENDED_LIMIT_INFORMATION();
                limits.BasicLimitInformation.LimitFlags = JobObjectLimitKillOnJobClose;
                if (!SetInformationJobObject(handle, JobObjectExtendedLimitInformation, ref limits, (uint)Marshal.SizeOf(typeof(JOBOBJECT_EXTENDED_LIMIT_INFORMATION))))
                {
                    int error = Marshal.GetLastWin32Error();
                    CloseHandle(handle);
                    handle = IntPtr.Zero;
                    throw new Win32Exception(error);
                }
            }

            /// <summary>The engine goes in the job. A child it starts afterwards is in the job
            /// from its birth; one started before is not, and the ordered end of the shell is
            /// what reaches it.</summary>
            public void Keep(Process process)
            {
                if (handle == IntPtr.Zero || process == null || process.HasExited)
                {
                    return; // gone already: there is nothing to keep
                }
                if (!AssignProcessToJobObject(handle, process.Handle))
                {
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                }
            }

            /// <summary>All the processes of the job are ended now, whatever they were doing.</summary>
            public void End()
            {
                lock (gate)
                {
                    if (handle != IntPtr.Zero)
                    {
                        TerminateJobObject(handle, 1);
                    }
                }
            }

            public void Dispose()
            {
                lock (gate)
                {
                    if (handle != IntPtr.Zero)
                    {
                        // The job is closed: all that is in it ends (KILL_ON_JOB_CLOSE).
                        CloseHandle(handle);
                        handle = IntPtr.Zero;
                    }
                }
            }
        }

        // ---- the PC does not sleep, and the shutdown has its reason -----------------------------

        /// <summary>Of <c>SetThreadExecutionState</c>.</summary>
        private const uint EsContinuous = 0x80000000;

        private const uint EsSystemRequired = 0x00000001;

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern uint SetThreadExecutionState(uint flags);

        /// <summary>While it is held, the PC does not go to sleep by itself. The display may go
        /// off: the work does not need it.</summary>
        public sealed class Awake : IDisposable
        {
            private bool held;

            public Awake()
            {
                held = SetThreadExecutionState(EsContinuous | EsSystemRequired) != 0;
            }

            /// <summary>Whether Windows took the request: it is refused on a system that does not
            /// sleep.</summary>
            public bool Held
            {
                get { return held; }
            }

            public void Dispose()
            {
                if (held)
                {
                    SetThreadExecutionState(EsContinuous);
                    held = false;
                }
            }
        }

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool ShutdownBlockReasonCreate(IntPtr window, string reason);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool ShutdownBlockReasonDestroy(IntPtr window);

        /// <summary>While the work goes on, a shutdown of Windows asks first: the window is told
        /// (WM_ENDSESSION), and its reason is shown. Returns whether it was taken.</summary>
        public static bool TellShutdownWhy(IntPtr window, string reason)
        {
            return window != IntPtr.Zero && ShutdownBlockReasonCreate(window, reason);
        }

        public static void UntellShutdown(IntPtr window)
        {
            if (window != IntPtr.Zero)
            {
                ShutdownBlockReasonDestroy(window);
            }
        }

        // ---- one window at a time ----------------------------------------------------------------

        /// <summary>Of <c>CreateMutex</c>, by <c>GetLastError</c>: a mutex of that name is there
        /// already.</summary>
        private const int ErrorAlreadyExists = 183;

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        private static extern IntPtr CreateMutex(IntPtr attributes, bool initialOwner, string name);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool ReleaseMutex(IntPtr mutex);

        /// <summary>
        /// A mutex of a name, for the session of this user (<c>Local\\</c>: another user's session
        /// has its own). The first start makes it; a second one finds it there. It is not
        /// inherited: the engine never holds it.
        /// </summary>
        public sealed class NamedMutex : IDisposable
        {
            private IntPtr handle;

            /// <param name="name">The name, without <c>Local\\</c>.</param>
            public NamedMutex(string name)
            {
                handle = CreateMutex(IntPtr.Zero, false, @"Local\" + name);
                if (handle == IntPtr.Zero)
                {
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                }
                ThereAlready = Marshal.GetLastWin32Error() == ErrorAlreadyExists;
            }

            /// <summary>Whether another program of this name is open already.</summary>
            public bool ThereAlready { get; private set; }

            public void Dispose()
            {
                if (handle != IntPtr.Zero)
                {
                    CloseHandle(handle);
                    handle = IntPtr.Zero;
                }
            }
        }

        // ---- the first window is brought forward --------------------------------------------------------

        /// <summary>Of <c>PostMessage</c> and the like: every top-level window.</summary>
        public static readonly IntPtr Broadcast = new IntPtr(0xffff);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        private static extern uint RegisterWindowMessage(string message);

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool PostMessage(IntPtr window, uint message, IntPtr word, IntPtr length);

        /// <summary>
        /// A message that says "another start of the program wants the window in front". It has
        /// the same number in every program of the session: a second start posts it to every
        /// window, and only ours knows it.
        /// </summary>
        public static uint Message(string name)
        {
            uint message = RegisterWindowMessage(name);
            if (message == 0)
            {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }
            return message;
        }

        /// <summary>
        /// What the message carries, so that it is not mistaken for another: a number of that
        /// range (0xC000 to 0xFFFF) may be one a control of Windows uses on its own.
        /// </summary>
        public static readonly IntPtr ShowMagic = new IntPtr(0x44503549); // "DPI5"

        /// <summary>Tell the window of the first start, wherever it is, to come in front.</summary>
        public static void AskToShow(uint message)
        {
            PostMessage(Broadcast, message, IntPtr.Zero, ShowMagic);
        }

        // ---- the browser --------------------------------------------------------------------------------

        /// <summary>Of <c>ShellExecute</c>: the window is shown as it is.</summary>
        private const int SwShowNormal = 1;

        /// <summary>What <c>ShellExecute</c> answers when it cannot: 32 or less.</summary>
        private const int SeErrSuccess = 32;

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("shell32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        private static extern IntPtr ShellExecute(IntPtr window, string? verb, string file, string? parameters, string? directory, int show);

        /// <summary>
        /// An address in the browser the user chose, as a link is opened. Nothing is downloaded by
        /// the program: the browser does what it does with a page. Returns whether it was taken.
        /// </summary>
        public static bool OpenInBrowser(IntPtr window, string address)
        {
            IntPtr answer = ShellExecute(window, null, address, null, null, SwShowNormal);
            return answer.ToInt64() > SeErrSuccess;
        }
    }
}
