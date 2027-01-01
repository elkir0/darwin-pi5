// Core.cs: what the shell works out without a window nor WebView2: the lines of the engine cut
// whole out of the pieces that the pipe gives, whether its work is going on, how it is started
// and whether it may be again, what it sees of the environment, the quoting of the arguments
// Windows asks for, and the words of the shell itself. Nothing of
// Windows.Forms nor of Windows: the host test of the shell (tests/WindowHost.cs) compiles
// this file and EngineLink.cs for the .NET that is installed, and runs the link on a child.
// SPDX-License-Identifier: MIT
#nullable enable
using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text;

namespace DarwinPi5.Installer
{
    /// <summary>
    /// Cuts the lines out of the pieces that the pipe gives: a line comes whole or it waits.
    /// One over <c>longest</c> bytes is thrown away up to its end: the engine promises none
    /// over 1 MiB. One thread at a time.
    /// </summary>
    public sealed class LineSplitter
    {
        /// <summary>The longest line the engine promises.</summary>
        public const int Megabyte = 1 << 20;

        private byte[] waiting = new byte[0];
        private bool discarding;
        private readonly int longest;

        public LineSplitter(int longest = Megabyte)
        {
            this.longest = longest;
        }

        /// <summary>The bytes of the line that is not ended yet.</summary>
        public int Waiting
        {
            get { return waiting.Length; }
        }

        /// <summary>
        /// The lines that end in these bytes, without their ends of line. An end of
        /// <c>\r\n</c> loses its <c>\r</c>.
        /// </summary>
        public List<string> Feed(byte[] data)
        {
            return Feed(data, 0, data.Length);
        }

        public List<string> Feed(byte[] data, int offset, int count)
        {
            List<string> lines = new List<string>();
            int at = offset;
            int end = offset + count;
            while (at < end)
            {
                int found = Array.IndexOf(data, (byte)0x0a, at, end - at);
                if (found < 0)
                {
                    break;
                }
                if (!discarding && waiting.Length + (found - at) <= longest)
                {
                    // What was waited for, then the end of the line.
                    byte[] line = new byte[waiting.Length + (found - at)];
                    Buffer.BlockCopy(waiting, 0, line, 0, waiting.Length);
                    Buffer.BlockCopy(data, at, line, waiting.Length, found - at);
                    lines.Add(Text(line));
                }
                discarding = false;
                waiting = new byte[0];
                at = found + 1;
            }
            Keep(data, at, end - at);
            return lines;
        }

        /// <summary>The last line, when the pipe ends without an end of line after it.</summary>
        public List<string> Finish()
        {
            List<string> lines = new List<string>();
            if (!discarding && waiting.Length > 0)
            {
                lines.Add(Text(waiting));
            }
            waiting = new byte[0];
            discarding = false;
            return lines;
        }

        /// <summary>What is left without an end of line goes with what was waited for, or is
        /// thrown away when the line is too long already.</summary>
        private void Keep(byte[] data, int offset, int count)
        {
            if (discarding || waiting.Length + count > longest)
            {
                discarding = true;
                waiting = new byte[0];
                return;
            }
            if (count == 0)
            {
                return;
            }
            byte[] kept = new byte[waiting.Length + count];
            Buffer.BlockCopy(waiting, 0, kept, 0, waiting.Length);
            Buffer.BlockCopy(data, offset, kept, waiting.Length, count);
            waiting = kept;
        }

        /// <summary>The bytes of one whole line as text, with the <c>\r</c> of a <c>\r\n</c>
        /// that ends it dropped. A byte that is not UTF-8 becomes U+FFFD.</summary>
        private static string Text(byte[] line)
        {
            int count = line.Length;
            if (count > 0 && line[count - 1] == 0x0d)
            {
                count--;
            }
            return new UTF8Encoding(false, false).GetString(line, 0, count);
        }
    }

    /// <summary>
    /// Says whether the work of the engine is going on, from the lines that pass: from the
    /// answer that accepts a <c>start</c> to the <c>finished</c> that ends it. The window is
    /// closed with a question then. One thread at a time.
    /// </summary>
    public sealed class EngineWatcher
    {
        private readonly HashSet<long> starting = new HashSet<long>();

        public bool Working { get; private set; }

        /// <summary>A line on its way to the engine. Says whether <c>Working</c> changed.</summary>
        public bool Sent(IDictionary<string, object>? request)
        {
            long id;
            if (request != null && Text(request, "do") == "start" && Number(request, out id))
            {
                starting.Add(id);
            }
            return false;
        }

        /// <summary>A line from the engine. Says whether <c>Working</c> changed.</summary>
        public bool Received(IDictionary<string, object>? line)
        {
            if (line == null)
            {
                return false; // nothing to read
            }
            if (Text(line, "event") == "finished" && Working)
            {
                Working = false;
                return true;
            }
            long id;
            if (IsTrue(line, "ok") && Number(line, out id) && starting.Remove(id))
            {
                Working = true;
                return true;
            }
            return false;
        }

        /// <summary>The engine ended: nothing goes on any more. Says whether <c>Working</c>
        /// changed.</summary>
        public bool Ended()
        {
            starting.Clear();
            if (!Working)
            {
                return false;
            }
            Working = false;
            return true;
        }

        /// <summary>The <c>id</c> when it is a whole number, as JSON gives it: an <c>int</c>, a
        /// <c>long</c>, a <c>decimal</c> or a <c>double</c> (3.0 and 3 are the same).</summary>
        internal static bool Number(IDictionary<string, object>? line, out long id)
        {
            id = 0;
            if (line == null || !line.TryGetValue("id", out object? value) || value == null)
            {
                return false;
            }
            if (value is int)
            {
                id = (int)value;
                return true;
            }
            if (value is long)
            {
                id = (long)value;
                return true;
            }
            if (value is decimal)
            {
                id = (long)(decimal)value;
                return (decimal)id == (decimal)value;
            }
            if (value is double)
            {
                id = (long)(double)value;
                return (double)id == (double)value && !double.IsInfinity((double)value);
            }
            return false;
        }

        private static bool IsTrue(IDictionary<string, object>? line, string key)
        {
            return line != null && line.TryGetValue(key, out object? value) && value is bool && (bool)value;
        }

        private static string? Text(IDictionary<string, object>? line, string key)
        {
            return line != null && line.TryGetValue(key, out object? value) ? value as string : null;
        }
    }

    /// <summary>How the engine is started.</summary>
    public sealed class EnginePlan
    {
        public enum Missing
        {
            None,
            Kit,
            Python
        }

        public readonly string Executable;
        public readonly string[] Arguments;

        private EnginePlan(string executable, string[] arguments)
        {
            Executable = executable;
            Arguments = arguments;
        }

        /// <summary>The program of the kit, under the folder of the application.</summary>
        public const string Program = @"app\kit\darwin-pi5-install";

        public const string Command = "serve";

        /// <summary>The Python of the application, under the folder of the application.</summary>
        public const string Python = @"app\python\python.exe";

        /// <summary>
        /// Nothing of the user's own Python (<c>-I</c>: no PYTHONPATH, no site of theirs), no
        /// file written in the application (<c>-B</c>), each line as it is written, in UTF-8.
        /// </summary>
        public static readonly string[] Options = { "-I", "-B", "-u", "-X", "utf8" };

        /// <summary>
        /// The plan for the folder of the application. <c>replacement</c> replaces the engine
        /// when it names a file that is there: the fake one, for a window under test, run with
        /// the Python of the application. What is missing is said, the kit first.
        /// </summary>
        public static EnginePlan? Make(string folder, string? replacement, out Missing missing)
        {
            string python = Path.Combine(folder, Python);
            string given = (replacement ?? "").Trim();
            // The replacement is the engine when its file is there; else it is as if none was given.
            bool replaced = given.Length != 0 && File.Exists(given);
            string program = replaced ? given : Path.Combine(folder, Program);
            if (!replaced && !File.Exists(program))
            {
                missing = Missing.Kit;
                return null;
            }
            if (!File.Exists(python))
            {
                missing = Missing.Python;
                return null;
            }
            missing = Missing.None;
            return new EnginePlan(python, With(Options, program, Command));
        }

        private static string[] With(string[] first, string second, string last)
        {
            string[] all = new string[first.Length + 2];
            first.CopyTo(all, 0);
            all[first.Length] = second;
            all[first.Length + 1] = last;
            return all;
        }

        /// <summary>
        /// The arguments of a program of Windows as one line, as <c>CommandLineToArgvW</c> and
        /// the C runtime cut it back: an argument with a space, a quote or nothing at all is
        /// between quotes; a backslash is doubled before a quote.
        /// </summary>
        public static string Quote(string argument)
        {
            if (argument.Length > 0 && argument.IndexOfAny(new[] { ' ', '\t', '\n', '\v', '"' }) < 0)
            {
                return argument;
            }
            StringBuilder made = new StringBuilder();
            made.Append('"');
            int backslashes = 0;
            foreach (char c in argument)
            {
                if (c == '\\')
                {
                    backslashes++;
                    continue;
                }
                if (c == '"')
                {
                    made.Append('\\', backslashes * 2 + 1);
                    made.Append('"');
                }
                else
                {
                    made.Append('\\', backslashes);
                    made.Append(c);
                }
                backslashes = 0;
            }
            made.Append('\\', backslashes * 2);
            made.Append('"');
            return made.ToString();
        }
    }

    /// <summary>
    /// Whether an engine that ended may be started again: not once it ended within <c>Quick</c>
    /// of its start <c>Most</c> times in a row, for it would end again. The time is given, from
    /// a clock that only goes forward. One thread at a time.
    /// </summary>
    public sealed class EngineStarts
    {
        public const int Most = 3;

        public static readonly TimeSpan Quick = TimeSpan.FromSeconds(10);

        private TimeSpan startedAt;
        private int quickEnds; // in a row

        public bool MayStart
        {
            get { return quickEnds < Most; }
        }

        public void Started(TimeSpan now)
        {
            startedAt = now;
        }

        public void Ended(TimeSpan now)
        {
            quickEnds = now - startedAt <= Quick ? quickEnds + 1 : 0;
        }
    }

    /// <summary>
    /// What the engine sees of the environment. The shell runs as administrator, and a program
    /// that does not may set a variable of the user for good (HKCU\Environment): one of them
    /// makes OpenSSL load a library, another replaces the tools of the installer. So only the
    /// names below pass, and what says where Windows is comes from Windows itself.
    /// </summary>
    public static class EngineEnvironment
    {
        /// <summary>The variables that are passed on as they are, whatever their case.</summary>
        public static readonly string[] Kept =
        {
            "COMPUTERNAME", "USERNAME", "USERPROFILE", "HOMEDRIVE", "HOMEPATH", "LOCALAPPDATA", "APPDATA",
            "ProgramData", "PUBLIC", "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE", "PROCESSOR_IDENTIFIER",
            "OS", "PATHEXT", "TEMP", "TMP", "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY", "ALL_PROXY",
        };

        /// <summary>What begins the names of the variables that WebView2 obeys: another browser,
        /// its arguments, the folder of its data.</summary>
        public const string OfWebView2 = "WEBVIEW2_";

        /// <param name="given">The environment of the shell.</param>
        /// <param name="windows">The folder of Windows, as Windows gives it: <c>C:\Windows</c>.</param>
        /// <param name="system">The folder of its system: <c>C:\Windows\System32</c>.</param>
        public static Dictionary<string, string> Of(IDictionary<string, string> given, string windows, string system)
        {
            Dictionary<string, string> made = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            foreach (KeyValuePair<string, string> pair in given)
            {
                if (Array.Exists(Kept, name => string.Equals(name, pair.Key, StringComparison.OrdinalIgnoreCase)))
                {
                    made[pair.Key] = pair.Value;
                }
            }
            made["SystemRoot"] = windows;
            made["windir"] = windows;
            made["SystemDrive"] = windows.Substring(0, windows.IndexOf(':') + 1);
            made["PATH"] = system + ";" + windows;
            return made;
        }

        /// <summary>The environment of this process.</summary>
        public static Dictionary<string, string> OfThisProcess()
        {
            Dictionary<string, string> own = new Dictionary<string, string>();
            foreach (DictionaryEntry pair in Environment.GetEnvironmentVariables())
            {
                own[(string)pair.Key] = pair.Value as string ?? "";
            }
            return own;
        }

        /// <summary>Takes away from this process every variable that WebView2 obeys: its loader
        /// reads them here, and its browser would run as administrator with them.</summary>
        public static void ForgetWebView2()
        {
            foreach (string name in OfThisProcess().Keys)
            {
                if (name.StartsWith(OfWebView2, StringComparison.OrdinalIgnoreCase))
                {
                    Environment.SetEnvironmentVariable(name, null);
                }
            }
        }
    }

    /// <summary>The page of the window: where it may be navigated to, and who may speak to the
    /// shell. The folder of the window is mapped to a host of its own, so that nothing of the
    /// network is ever asked.</summary>
    public static class PageRule
    {
        /// <summary>The host of the window: a name that is nobody's on the network.</summary>
        public const string Host = "installer.invalid";

        public const string Address = "https://" + Host + "/index.html";

        public const string Missing = "https://" + Host + "/missing.html";

        /// <summary>
        /// Whether the window may be navigated there: only the page of the application, and its
        /// page of the missing parts with what the shell adds after the question mark.
        /// </summary>
        public static bool Allowed(string? uri)
        {
            return uri == Address || (uri != null && uri.StartsWith(Missing + "?", StringComparison.Ordinal));
        }

        /// <summary>
        /// Whether an address is that of one of the two pages, exactly: not a host that begins
        /// the same, nor a page whose name only starts like theirs.
        /// </summary>
        public static bool IsOurPage(string? uri)
        {
            return uri == Address || uri == Missing || (uri != null && uri.StartsWith(Missing + "?", StringComparison.Ordinal));
        }
    }

    /// <summary>
    /// The text of JSON read as an object, as <c>JavaScriptSerializer</c> gives it on .NET
    /// Framework: the keys are names, the numbers <c>int</c>, <c>long</c>, <c>decimal</c> or
    /// <c>double</c>, the nested objects the same dictionaries. <c>null</c> when it is not one.
    /// </summary>
    public delegate IDictionary<string, object>? Reader(string json);

    /// <summary>
    /// An object as the text of JSON, on one line: the requests of the shell itself, and the
    /// events of its log. Never by hand: a text is quoted as JSON wants.
    /// </summary>
    public delegate string Maker(IDictionary<string, object> line);

    /// <summary>
    /// What ends the engine, and the children it starts, when the shell ends. On Windows it is a
    /// job of the system (<c>Native.EngineJob</c>); the host test gives one of its own, so that
    /// the link is run on another system with a real child.
    /// </summary>
    public interface IEngineEnd : IDisposable
    {
        /// <summary>The engine is started: from here nothing it starts outlives the shell.</summary>
        void Keep(Process process);

        /// <summary>The engine, and all it started, are ended now, whatever they were doing.</summary>
        void End();
    }

    /// <summary>
    /// The words of the shell itself (its question before the end), from the words of the
    /// window: <c>ui/words/fr.json</c> and <c>en.json</c>. The language is the one Windows
    /// chose for this user.
    /// </summary>
    public sealed class Words
    {
        public static readonly string[] Languages = { "fr", "en" };

        private readonly Dictionary<string, IDictionary<string, object>> tables =
            new Dictionary<string, IDictionary<string, object>>(StringComparer.Ordinal);

        /// <param name="ui">The folder of the window, where <c>words</c> is.</param>
        /// <param name="read">How the text of a file of words is read as an object.</param>
        public Words(string ui, Reader read)
        {
            foreach (string language in Languages)
            {
                string file = Path.Combine(ui, "words", language + ".json");
                try
                {
                    // Only a file that is not there, or not ours to read, is passed over: any
                    // other fault is a fault of this program, and is said.
                    IDictionary<string, object>? table = read(File.ReadAllText(file, Encoding.UTF8));
                    if (table != null)
                    {
                        tables[language] = table;
                    }
                }
                catch (FileNotFoundException)
                {
                    // not there: the other language is read
                }
                catch (DirectoryNotFoundException)
                {
                    // not there: the other language is read
                }
                catch (UnauthorizedAccessException)
                {
                    // not ours to read: the other language is read
                }
            }
        }

        /// <summary>French for a culture that starts with <c>fr</c>, else English.</summary>
        public static string LanguageOf(CultureInfo? culture)
        {
            string name = culture?.Name ?? "";
            return name.Length >= 2 && name.Substring(0, 2).ToLowerInvariant() == "fr" ? "fr" : "en";
        }

        /// <summary>The language of this user.</summary>
        public string Language
        {
            get { return LanguageOf(CultureInfo.CurrentUICulture); }
        }

        /// <summary>The words of a key, in the language of this user, else in English, else the
        /// key itself.</summary>
        public string Text(string key)
        {
            return Text(key, Language);
        }

        public string Text(string key, string language)
        {
            // The language of this user, then English, then the key itself.
            foreach (string tried in new[] { language, "en" })
            {
                if (tables.TryGetValue(tried, out IDictionary<string, object>? table)
                    && table.TryGetValue(key, out object? value)
                    && value is string)
                {
                    return (string)value;
                }
            }
            return key;
        }

        /// <summary>The word of a request of the page: <c>do</c>, <c>name</c>, <c>what</c>.</summary>
        public static string? Field(IDictionary<string, object>? line, string key)
        {
            return line != null && line.TryGetValue(key, out object? value) ? value as string : null;
        }
    }
}
