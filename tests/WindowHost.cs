// WindowHost.cs: host-side unit tests for the shell of the window on Windows
// (tools/window/windows/Core.cs): the lines of the engine cut whole, whether its work is going
// on, how it is started, and again, what it sees of the environment, the quoting of the arguments Windows asks for, and the words of the
// shell. Compiled with Core.cs alone, for the .NET that is installed: no window, no WebView2,
// nothing of Windows. tests/test_window_windows.py compiles and runs it.
//
//     dotnet build tests/WindowHost.csproj -o OUT && OUT/WindowHost [SRC]
//
// A failure prints "window_host: FAILED: ..." and ends with 1.
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.CompilerServices;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Threading;
using System.Text.Json;
using System.Text;
using DarwinPi5.Installer;

internal sealed class TestFailure : Exception
{
    public TestFailure(string message) : base(message)
    {
    }
}

internal static class WindowHost
{
    private static void Check(bool condition, string message, [CallerLineNumber] int line = 0)
    {
        if (!condition)
        {
            throw new TestFailure("line " + line + ": " + message);
        }
    }

    private static void Same<T>(T got, T wanted, string what, [CallerLineNumber] int line = 0)
    {
        if (!EqualityComparer<T>.Default.Equals(got, wanted))
        {
            throw new TestFailure("line " + line + ": " + what + ": got " + Show(got) + ", wanted " + Show(wanted));
        }
    }

    private static void Same(string got, string wanted, string what, [CallerLineNumber] int line = 0)
    {
        if (!string.Equals(got, wanted, StringComparison.Ordinal))
        {
            throw new TestFailure("line " + line + ": " + what + ": got " + Show(got) + ", wanted " + Show(wanted));
        }
    }

    private static void Same(int got, int wanted, string what, [CallerLineNumber] int line = 0)
    {
        Same((long)got, (long)wanted, what, line);
    }

    private static void Same(string[] got, string[] wanted, string what, [CallerLineNumber] int line = 0)
    {
        Same(String.Join("\u0001", got ?? new string[0]), String.Join("\u0001", wanted ?? new string[0]), what, line);
    }

    private static void Same(List<string> got, string[] wanted, string what, [CallerLineNumber] int line = 0)
    {
        Same(got.ToArray(), wanted, what, line);
    }

    private static string Show<T>(T value)
    {
        return value == null ? "nil" : "\"" + value + "\"";
    }

    private static byte[] Bytes(string text)
    {
        return Encoding.UTF8.GetBytes(text);
    }

    private static byte[] Cut(byte[] bytes, int start, int count)
    {
        byte[] part = new byte[count];
        Buffer.BlockCopy(bytes, start, part, 0, count);
        return part;
    }

    // ---- the lines ---------------------------------------------------------------------------

    private static void TestLineSplitter()
    {
        // A line comes in pieces: it is given whole, or it waits.
        LineSplitter splitter = new LineSplitter();
        Same(splitter.Feed(Bytes("{\"id\":1")), new string[0], "a piece without an end");
        Same(splitter.Feed(Bytes("}\n{\"id\":2")), new[] { "{\"id\":1}" }, "the first line, whole");
        Same(splitter.Feed(Bytes("}\r\n")), new[] { "{\"id\":2}" }, "a line, its \\r dropped");
        Same(splitter.Feed(Bytes("last")), new string[0], "the last line waits");
        Same(splitter.Finish(), new[] { "last" }, "the last line at the end of the pipe");
        Same(splitter.Finish(), new string[0], "nothing more");

        // A character of two bytes cut in two: the text is still right.
        LineSplitter cut = new LineSplitter();
        byte[] bytes = Bytes("\u00e9\n");
        Same(cut.Feed(Cut(bytes, 0, 2)), new string[0], "the first byte of the character");
        Same(cut.Feed(Cut(bytes, 2, 1)), new[] { "\u00e9" }, "the second byte, and the end");

        // A \r\n cut between its two bytes: the \r is dropped all the same, the \n ends the line.
        LineSplitter crlf = new LineSplitter();
        Same(crlf.Feed(Bytes("one\r")), new string[0], "the \\r waits for its \\n");
        Same(crlf.Feed(Bytes("\ntwo\r")), new[] { "one" }, "the \\n of the first ends it, the second \\r waits");
        Same(crlf.Feed(Bytes("\n")), new[] { "two" }, "the second, without its \\r");
        Same(crlf.Finish(), new string[0], "nothing is left");
        // A \r alone before the end is not an end of line.
        Same(crlf.Feed(Bytes("a\rb\n")), new[] { "a\rb" }, "a \\r in the middle stays");

        // Nothing, then empty lines.
        LineSplitter empty = new LineSplitter();
        Same(empty.Feed(new byte[0]), new string[0], "nothing");
        Same(empty.Feed(Bytes("\n\n")), new[] { "", "" }, "two empty lines");
        Same(empty.Finish(), new string[0], "nothing at the end");

        // A line over the longest is thrown away up to its end; the next one is kept.
        LineSplitter tooLong = new LineSplitter(8);
        Same(tooLong.Feed(Bytes("0123456789")), new string[0], "too long already: thrown away");
        Same(tooLong.Feed(Bytes("abc\nok\n")), new[] { "ok" }, "its end is skipped, the next line is kept");
        // Too long with its end in the same piece.
        LineSplitter closed = new LineSplitter(4);
        Same(closed.Feed(Bytes("012345\nx\n")), new[] { "x" }, "a whole line that is too long");
        // The last line, too long: nothing.
        LineSplitter tail = new LineSplitter(4);
        Same(tail.Feed(Bytes("0123456789")), new string[0], "a last line too long");
        Same(tail.Finish(), new string[0], "nothing");
        // A line of exactly the longest is kept, with its end in a later piece.
        LineSplitter exact = new LineSplitter(4);
        Same(exact.Feed(Bytes("abcd")), new string[0], "four bytes wait");
        Same(exact.Feed(Bytes("\n")), new[] { "abcd" }, "and are a line");
        // A line that is too long, split in pieces: thrown away from the first byte over.
        LineSplitter pieces = new LineSplitter(4);
        Same(pieces.Feed(Bytes("abc")), new string[0], "three bytes");
        Same(pieces.Feed(Bytes("de")), new string[0], "five: too long");
        Same(pieces.Feed(Bytes("fghi\nok\n")), new[] { "ok" }, "its end is skipped, wherever it came");

        // Many lines in one piece, a line of a megabyte that is allowed.
        LineSplitter many = new LineSplitter();
        StringBuilder text = new StringBuilder();
        for (int number = 0; number < 500; number++)
        {
            text.Append("{\"n\":").Append(number).Append("}\n");
        }
        Same(many.Feed(Bytes(text.ToString())).Count, 500, "five hundred lines in one piece");
        string allowed = new string('a', 1 << 20);
        Same(many.Feed(Bytes(allowed)), new string[0], "a line of a mebibyte waits");
        Same(many.Feed(Bytes("\n")), new[] { allowed }, "and is given whole");
        // One more byte: thrown away.
        Same(many.Feed(Bytes(allowed + "b\n")), new string[0], "a mebibyte and one byte");
        // The same line in pieces of 4096 bytes, as a pipe gives it.
        LineSplitter pipe = new LineSplitter();
        byte[] whole = Bytes(allowed + "\n");
        List<string> all = new List<string>();
        for (int at = 0; at < whole.Length; at += 4096)
        {
            all.AddRange(pipe.Feed(Cut(whole, at, Math.Min(4096, whole.Length - at))));
        }
        Same(all.Count, 1, "one line, in pieces");
        Check(all[0] == allowed, "the line in pieces is whole");

        // An offset and a count are honoured.
        LineSplitter part = new LineSplitter();
        byte[] padded = Bytes("xx{\"a\":1}\nyy");
        Same(part.Feed(padded, 2, 9), new[] { "{\"a\":1}" }, "a piece of an array");
    }

    // ---- whether the work goes on -------------------------------------------------------------

    private static Dictionary<string, object> Line(params object[] pairs)
    {
        Dictionary<string, object> line = new Dictionary<string, object>();
        for (int at = 0; at < pairs.Length; at += 2)
        {
            line[(string)pairs[at]] = pairs[at + 1];
        }
        return line;
    }

    private static void TestEngineWatcher()
    {
        EngineWatcher watcher = new EngineWatcher();
        Check(!watcher.Working, "nothing goes on at the start");
        // A start that is refused: nothing goes on.
        Same(watcher.Sent(Line("id", 7, "do", "start")), false, "a request changes nothing");
        Same(watcher.Received(Line("id", 7, "ok", false, "error", Line("key", "settings"))), false, "refused");
        Check(!watcher.Working, "no work after a refusal");
        // A start that is accepted: the work goes on until `finished`.
        Same(watcher.Sent(Line("id", 8, "do", "start")), false, "the request");
        Same(watcher.Received(Line("id", 8, "ok", true, "result", Line("stages", new object[0]))), true, "the work begins");
        Check(watcher.Working, "the work goes on");
        Same(watcher.Received(Line("event", "stage", "key", "write")), false, "a stage changes nothing");
        Same(watcher.Received(Line("id", 9, "ok", true, "result", Line())), false, "another answer");
        Check(watcher.Working, "the work still goes on");
        Same(watcher.Received(Line("event", "finished", "ok", true, "target", Line(), "seconds", 5)), true, "the end");
        Check(!watcher.Working, "nothing goes on after the end");
        Same(watcher.Received(Line("event", "finished", "ok", false, "error", Line("key", "stopped"))), false, "a second end");
        // The requests of the shell itself (an id far away) and a line without a number: not a start.
        Same(watcher.Sent(Line("id", 1000000000, "do", "stop")), false, "the shell's stop");
        Same(watcher.Received(Line("id", 1000000000, "ok", true, "result", Line())), false, "its answer");
        Same(watcher.Sent(Line("id", "ten", "do", "start")), false, "an id that is not a number");
        Same(watcher.Received(Line("id", 10, "ok", true)), false, "no start with that id");
        // The engine ends while the work goes on.
        Same(watcher.Sent(Line("id", 10, "do", "start")), false, "another start");
        Same(watcher.Received(Line("id", 10, "ok", true)), true, "accepted");
        Same(watcher.Ended(), true, "the engine ended");
        Check(!watcher.Working, "nothing goes on");
        Same(watcher.Ended(), false, "already ended");
        // A start sent, the engine ends before the answer: the id is forgotten.
        Same(watcher.Sent(Line("id", 11, "do", "start")), false, "a start");
        Same(watcher.Ended(), false, "ended before the answer");
        Same(watcher.Received(Line("id", 11, "ok", true)), false, "a late answer is not a start");
        // The id as JSON gives it: a double, a decimal, a long: all one number.
        Same(watcher.Sent(Line("id", 3.0, "do", "start")), false, "a start with a double");
        Same(watcher.Received(Line("id", 3, "ok", true)), true, "the same id as a whole number");
        Same(watcher.Sent(Line("id", 4000000000L, "do", "start")), false, "a start with a long");
        Same(watcher.Received(Line("id", 4000000000m, "ok", true)), true, "the same id as a decimal");
        // A number that is not whole, a boolean (which is a number to some), null: no id.
        Same(watcher.Sent(Line("id", 3.5, "do", "start")), false, "a start with 3.5");
        Same(watcher.Received(Line("id", 3.5, "ok", true)), false, "no start with 3.5");
        // A start with 3.5 is not a start with 3: the answer with 3 begins nothing. (The work
        // goes on from the starts before: what is looked at is that this answer changes nothing.)
        Same(watcher.Received(Line("id", 3, "ok", true)), false, "3.5 was not 3");
        // The same with the decimal that JavaScriptSerializer makes of a number with a point.
        Same(watcher.Sent(Line("id", 5.5m, "do", "start")), false, "a start with 5.5 as a decimal");
        Same(watcher.Received(Line("id", 5, "ok", true)), false, "5.5m was not 5");
        Same(watcher.Received(Line("id", 5.5m, "ok", true)), false, "no start with 5.5 as a decimal");
        Same(watcher.Sent(Line("id", 6.0m, "do", "start")), false, "a start with 6.0 as a decimal");
        Same(watcher.Received(Line("id", 6L, "ok", true)), true, "6.0m is 6");
        // A number too large to be one: no id either.
        Same(watcher.Sent(Line("id", 1e30, "do", "start")), false, "a start with 1e30");
        Same(watcher.Sent(Line("id", double.NaN, "do", "start")), false, "a start with NaN");
        Same(watcher.Sent(Line("id", double.PositiveInfinity, "do", "start")), false, "a start with infinity");
        Same(watcher.Sent(Line("id", true, "do", "start")), false, "a start with true");
        Same(watcher.Sent(Line("id", null, "do", "start")), false, "a start without an id");
        Same(watcher.Sent(Line("do", "start")), false, "no id at all");
        // `do` is read as it is written in the contract: "Start" is another request, and the
        // engine would refuse it.
        EngineWatcher exact = new EngineWatcher();
        Same(exact.Sent(Line("id", 21, "do", "Start")), false, "a Start with a capital letter");
        Same(exact.Received(Line("id", 21, "ok", true)), false, "its answer begins nothing");
        Same(exact.Sent(Line("id", 22, "do", " start")), false, "a start with a space before");
        Same(exact.Received(Line("id", 22, "ok", true)), false, "its answer begins nothing");
        Check(!exact.Working, "nothing began from a request that is not `start` exactly");
        // The work goes on: only `finished`, exactly, ends it.
        Same(exact.Sent(Line("id", 23, "do", "start")), false, "a start, exactly");
        Same(exact.Received(Line("id", 23, "ok", true)), true, "the work begins");
        Same(exact.Received(Line("event", "Finished", "ok", true)), false, "an event that is not `finished` exactly");
        Check(exact.Working, "the work goes on after another event");
        Same(exact.Received(Line("event", "finished", "ok", true)), true, "and `finished` ends it");
        // `finished` before any work changes nothing; `ok` that is not true begins nothing.
        LineSplitter never = new LineSplitter();
        EngineWatcher quiet = new EngineWatcher();
        Same(quiet.Received(Line("event", "finished")), false, "an end before a beginning");
        Same(quiet.Sent(Line("id", 1, "do", "start")), false, "a start");
        Same(quiet.Received(Line("id", 1, "ok", "true")), false, "ok as a text");
        Same(quiet.Received(Line("id", 1, "ok", 1)), false, "ok as a number");
        Check(!quiet.Working, "nothing began");
        Check(never.Waiting == 0, "nothing is waited for");
    }

    // ---- how the engine is started -----------------------------------------------------------

    private static EnginePlan.Missing MissingOf(string folder, string replacement)
    {
        EnginePlan.Missing missing;
        EnginePlan plan = EnginePlan.Make(folder, replacement, out missing);
        Check(plan == null, "expected nothing to be started, got one");
        return missing;
    }

    private static void TestEnginePlan()
    {
        string folder = Path.Combine(Path.GetTempPath(), "plan-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(Path.Combine(folder, EnginePlan.Python.Replace(@"python.exe", "")));
        try
        {
            // Nothing there at all: said first, the kit.
            Same(MissingOf(folder, null), EnginePlan.Missing.Kit, "no kit");
            Same(MissingOf(folder, "  "), EnginePlan.Missing.Kit, "a blank replacement");
            // The kit, and no Python: said after the kit.
            string kit = Path.Combine(folder, EnginePlan.Program);
            Directory.CreateDirectory(Path.GetDirectoryName(kit));
            File.WriteAllText(kit, "#!/usr/bin/env python3\n");
            Same(MissingOf(folder, null), EnginePlan.Missing.Python, "no Python");
            // Both: the kit's program with the Python of the application.
            File.WriteAllBytes(Path.Combine(folder, EnginePlan.Python), new byte[0]);
            EnginePlan.Missing missing;
            EnginePlan plan = EnginePlan.Make(folder, null, out missing);
            Check(plan != null, "a plan was wanted");
            Same(missing, EnginePlan.Missing.None, "nothing missing");
            Same(plan.Executable, Path.Combine(folder, EnginePlan.Python), "the Python of the application");
            Same(plan.Arguments, new[] { "-I", "-B", "-u", "-X", "utf8", kit, "serve" }, "the kit's program");
            // The replacement: a file, run with the Python of the application; found even
            // without the kit.
            string fake = Path.Combine(folder, "fake engine.py");
            File.WriteAllText(fake, "print('hi')\n");
            plan = EnginePlan.Make(folder, "  " + fake + "  ", out missing);
            Same(plan.Arguments, new[] { "-I", "-B", "-u", "-X", "utf8", fake, "serve" }, "the replacement, as it is, trimmed");
            Same(plan.Executable, Path.Combine(folder, EnginePlan.Python), "with the Python of the application");
            File.Delete(kit);
            plan = EnginePlan.Make(folder, fake, out missing);
            Check(plan != null, "the replacement needs no kit");
            // A replacement that is not there is none: the kit is asked for.
            Same(MissingOf(folder, Path.Combine(folder, "elsewhere")), EnginePlan.Missing.Kit, "a replacement that is not there");
            // A replacement, and no Python: the Python is said.
            File.Delete(Path.Combine(folder, EnginePlan.Python));
            Same(MissingOf(folder, fake), EnginePlan.Missing.Python, "a replacement without a Python");
        }
        finally
        {
            Directory.Delete(folder, true);
        }
    }

    // ---- whether it is started again ---------------------------------------------------------

    private static void TestEngineStarts()
    {
        EngineStarts starts = new EngineStarts();
        TimeSpan now = TimeSpan.Zero;
        // One life of the engine: started now, ended after so many seconds; then a while passes.
        void Life(double seconds)
        {
            starts.Started(now);
            now += TimeSpan.FromSeconds(seconds);
            starts.Ended(now);
            now += TimeSpan.FromMinutes(5);
        }
        Check(starts.MayStart, "the first start");
        Life(1);
        Life(9);
        Check(starts.MayStart, "two quick ends: a third start");
        // An engine that lived longer: the count begins again.
        Life(10.001);
        Check(starts.MayStart, "one that lived");
        Life(0);
        Life(3);
        Check(starts.MayStart, "two quick ends after it");
        Life(3);
        Check(!starts.MayStart, "three quick ends in a row: no more");
        now += TimeSpan.FromDays(1);
        Check(!starts.MayStart, "nor later: nothing changed");
        // Ten seconds, exactly, is quick each time.
        starts = new EngineStarts();
        Life(10);
        Life(10);
        Life(10);
        Check(!starts.MayStart, "three times ten seconds");
        // Ends that are never quick: each time another is started.
        starts = new EngineStarts();
        for (int life = 0; life < 20; life++)
        {
            Life(60);
        }
        Check(starts.MayStart, "twenty long lives");
    }

    // ---- what the engine sees of the environment ---------------------------------------------

    private static void TestEngineEnvironment()
    {
        const string windows = @"C:\Windows";
        const string system = @"C:\Windows\System32";
        Dictionary<string, string> given = new Dictionary<string, string>
        {
            // what a program without rights may put there for good
            { "OPENSSL_CONF", @"C:\Users\Public\evil.cnf" },
            { "OPENSSL_MODULES", @"C:\Users\Public" },
            { "DARWIN_PI5_INSTALL_TOOLS", "evil:tools" },
            { "DARWIN_PI5_INSTALL_WORK", @"C:\Users\Public" },
            { "PYTHONPATH", @"C:\Users\Public" },
            { "SSLKEYLOGFILE", @"C:\Users\Public\keys" },
            { "TEMPLATE", "a name that begins like one of the list" },
            { "Path", @"C:\Users\Public;C:\Windows\System32" },
            { "SYSTEMROOT", @"D:\Evil" },
            { "WinDir", @"D:\Evil" },
            { "systemdrive", "D:" },
            // what is passed on, whatever its case
            { "UserProfile", @"C:\Users\demo" },
            { "https_proxy", "http://proxy.example:8080" },
            { "TEMP", @"C:\Users\demo\AppData\Local\Temp" },
            { "NUMBER_OF_PROCESSORS", "" },
        };
        Dictionary<string, string> made = EngineEnvironment.Of(given, windows, system);
        List<string> lines = new List<string>();
        foreach (KeyValuePair<string, string> pair in made)
        {
            lines.Add(pair.Key.ToUpperInvariant() + "=" + pair.Value);
        }
        lines.Sort(StringComparer.Ordinal);
        Same(lines, new[]
        {
            "HTTPS_PROXY=http://proxy.example:8080",
            "NUMBER_OF_PROCESSORS=",
            @"PATH=C:\Windows\System32;C:\Windows",
            "SYSTEMDRIVE=C:",
            @"SYSTEMROOT=C:\Windows",
            @"TEMP=C:\Users\demo\AppData\Local\Temp",
            @"USERPROFILE=C:\Users\demo",
            @"WINDIR=C:\Windows",
        }, "the list, and nothing else");
        Same(given.Count, 15, "what was given is not touched");
        // Every name of the list passes, and each once whatever the case it is asked in.
        given = new Dictionary<string, string>();
        foreach (string name in EngineEnvironment.Kept)
        {
            given[name.ToLowerInvariant()] = "of " + name;
        }
        made = EngineEnvironment.Of(given, windows, system);
        foreach (string name in EngineEnvironment.Kept)
        {
            Same(made[name], "of " + name, name);
        }
        Same(made.Count, EngineEnvironment.Kept.Length + 4, "the list, and the four of the shell");
        // Nothing at all is given: the four are there all the same.
        Same(EngineEnvironment.Of(new Dictionary<string, string>(), windows, system).Count, 4, "the four of the shell");

        // The variables that WebView2 obeys are taken away from this process, and no other.
        Environment.SetEnvironmentVariable("WEBVIEW2_BROWSER_EXECUTABLE_FOLDER", "/evil");
        Environment.SetEnvironmentVariable("WebView2_Additional_Browser_Arguments", "--evil");
        Environment.SetEnvironmentVariable("MY_WEBVIEW2_", "stays");
        EngineEnvironment.ForgetWebView2();
        Dictionary<string, string> own = EngineEnvironment.OfThisProcess();
        Check(!own.ContainsKey("WEBVIEW2_BROWSER_EXECUTABLE_FOLDER"), "taken away");
        Check(!own.ContainsKey("WebView2_Additional_Browser_Arguments"), "taken away, whatever its case");
        Same(own["MY_WEBVIEW2_"], "stays", "a name that only holds it");
        Environment.SetEnvironmentVariable("MY_WEBVIEW2_", null);
    }

    // ---- the quoting of the arguments --------------------------------------------------------
    //
    // How a program of Windows cuts its command line back (CommandLineToArgvW and the C runtime
    // agree): a line is cut at spaces and tabs; quotes group, two quotes inside groups are one
    // quote; 2n backslashes before a quote are n backslashes, 2n+1 are n backslashes and a quote.

    private static List<string> Cut(string line)
    {
        List<string> arguments = new List<string>();
        StringBuilder made = new StringBuilder();
        int at = 0;
        while (at < line.Length)
        {
            while (at < line.Length && (line[at] == ' ' || line[at] == '\t'))
            {
                at++;
            }
            if (at >= line.Length)
            {
                break;
            }
            made.Length = 0;
            int quotes = 0;
            while (at < line.Length)
            {
                char c = line[at];
                if (c == '\\')
                {
                    int count = 0;
                    while (at < line.Length && line[at] == '\\')
                    {
                        count++;
                        at++;
                    }
                    if (at < line.Length && line[at] == '"')
                    {
                        made.Append('\\', count / 2);
                        if (count % 2 == 1)
                        {
                            made.Append('"');
                        }
                        else
                        {
                            quotes++;
                        }
                        at++;
                    }
                    else
                    {
                        made.Append('\\', count);
                    }
                    continue;
                }
                if (c == '"')
                {
                    quotes++;
                    at++;
                    continue;
                }
                if ((c == ' ' || c == '\t') && quotes % 2 == 0)
                {
                    break;
                }
                made.Append(c);
                at++;
            }
            arguments.Add(made.ToString());
        }
        return arguments;
    }

    private static void RoundTrip(string wanted, [CallerLineNumber] int line = 0)
    {
        string quoted = EnginePlan.Quote(wanted);
        List<string> cut = Cut(quoted);
        if (cut.Count != 1 || cut[0] != wanted)
        {
            throw new TestFailure(
                "line " + line + ": " + Show(wanted) + " quoted as " + Show(quoted) + " is read back as "
                + (cut.Count == 1 ? Show(cut[0]) : cut.Count + " arguments"));
        }
    }

    private static void TestQuote()
    {
        // A path with spaces, as the folder of the application has one.
        RoundTrip(@"C:\Program Files\darwin-pi5 Installer\app\kit\darwin-pi5-install");
        RoundTrip("plain");
        RoundTrip(@"C:\no\space\file.py");
        RoundTrip("");
        RoundTrip("a b");
        RoundTrip(" a ");
        RoundTrip("leading");
        RoundTrip("trailing ");
        RoundTrip("\ttab\t");
        RoundTrip(@"C:\end\with\backslash\");
        RoundTrip(@"C:\two\\");
        RoundTrip("say \"hello\"");
        RoundTrip("\"");
        RoundTrip("\"\"");
        RoundTrip(@"\\");
        // a quote; a backslash and a quote; two backslashes and a quote; two, a quote, two
        RoundTrip("\"");
        RoundTrip("\\\"");
        RoundTrip("\\\\\"");
        RoundTrip("\\\\\"\\\\");
        RoundTrip("ünïcödé");
        RoundTrip("é\n");
        // An argument without a space is not quoted: the program sees what was given.
        Same(EnginePlan.Quote("simple.py"), "simple.py", "nothing to quote");
        Same(EnginePlan.Quote("-X utf8"), "\"-X utf8\"", "a space makes quotes");
        // The whole command line, cut as Windows does, gives the plan again.
        string folder = @"D:\Program Files\darwin-pi5 Installer";
        string[] arguments = { "-I", "-B", "-u", "-X", "utf8", folder + @"\app\kit\darwin-pi5-install", "serve" };
        StringBuilder line = new StringBuilder(EnginePlan.Quote(folder + @"\app\python\python.exe"));
        foreach (string argument in arguments)
        {
            line.Append(' ').Append(EnginePlan.Quote(argument));
        }
        List<string> cut = Cut(line.ToString());
        Same(cut.Count, arguments.Length + 1, "the program and its arguments");
        for (int at = 0; at < arguments.Length; at++)
        {
            Same(cut[at + 1], arguments[at], "argument " + at);
        }
        Same(cut[0], folder + @"\app\python\python.exe", "the program");
    }

    // ---- the page: where the window may go, and who may speak to the shell ------------------------

    private static void TestPage()
    {
        const string page = "https://installer.invalid/index.html";
        const string missing = "https://installer.invalid/missing.html?why=no-kit&lang=fr&system=windows";
        // The two pages of the application, and nothing else.
        Check(PageRule.Allowed(page), "the page itself");
        Check(PageRule.Allowed(missing), "the page of the missing parts, with what the shell adds");
        Check(!PageRule.Allowed(null), "nothing");
        foreach (string other in new[]
        {
            "",
            "https://installer.invalid/",
            "https://installer.invalid/missing.html", // without what the shell adds
            "https://installer.invalid/missing.html/",
            "https://installer.invalid/index.html#x",
            "https://installer.invalid/other.html",
            "https://installer.invalid.evil.example/index.html", // a host that begins the same
            "https://installer.invalid@evil.example/",
            "https://evil.example/?https://installer.invalid/index.html",
            "http://installer.invalid/index.html", // not the scheme of the page
            "https://INSTALLER.INVALID/index.html",
            "file:///C:/Windows/win.ini",
            "file:///Users/demo/darwin-pi5/index.html",
            "data:text/html,<script>1</script>",
            "about:blank",
            "javascript:1",
            "edge://settings",
            "https://example.com/",
        })
        {
            Check(!PageRule.Allowed(other), "not allowed: " + other);
        }
        // Who may speak to the shell: the two pages, exactly.
        Check(PageRule.IsOurPage(page), "the page itself");
        Check(PageRule.IsOurPage(missing), "the page of the missing parts");
        Check(PageRule.IsOurPage(PageRule.Missing), "without its question mark");
        Check(!PageRule.IsOurPage(null), "nothing");
        foreach (string other in new[]
        {
            "",
            "https://installer.invalid/",
            "https://installer.invalid/missing.htmlevil",
            "https://installer.invalid/index.html.evil",
            "https://installer.invalid.evil.example/index.html",
            "https://evil.example/https://installer.invalid/index.html",
            "file:///C:/app/ui/index.html",
            "about:blank",
            "https://installer.invalid:443/index.html", // a port: another origin
        })
        {
            Check(!PageRule.IsOurPage(other), "not ours: " + other);
        }
    }

    // ---- the words ----------------------------------------------------------------------------

    /// <summary>The text of JSON as an object, as the shell reads it on .NET Framework (its
    /// parser there is another). The parser is the one of the .NET that runs the test.</summary>
    private static IDictionary<string, object> Read(string json)
    {
        JsonDocumentOptions options = default(JsonDocumentOptions);
        options.AllowTrailingCommas = false;
        options.CommentHandling = JsonCommentHandling.Disallow;
        using (JsonDocument document = JsonDocument.Parse(json, options))
        {
            if (document.RootElement.ValueKind != JsonValueKind.Object)
            {
                return null;
            }
            Dictionary<string, object> table = new Dictionary<string, object>();
            foreach (JsonProperty property in document.RootElement.EnumerateObject())
            {
                switch (property.Value.ValueKind)
                {
                    case JsonValueKind.String:
                        table[property.Name] = property.Value.GetString();
                        break;
                    case JsonValueKind.Number:
                        table[property.Name] = property.Value.TryGetInt64(out long whole)
                            ? (object)whole
                            : property.Value.GetDouble();
                        break;
                    case JsonValueKind.True:
                        table[property.Name] = true;
                        break;
                    case JsonValueKind.False:
                        table[property.Name] = false;
                        break;
                    default:
                        table[property.Name] = null;
                        break;
                }
            }
            return table;
        }
    }

    private static void TestWords(string ui)
    {
        if (ui == null)
        {
            Console.WriteLine("window_host: the words were not read (no folder of the window was given)");
            return;
        }
        Words words = new Words(ui, Read);
        foreach (string language in Words.Languages)
        {
            Check(File.Exists(Path.Combine(ui, "words", language + ".json")), "the words of " + language + " are there");
        }
        // French for the cultures of France and Canada, English for anything else.
        Same(Words.LanguageOf(CultureInfo.GetCultureInfo("fr-FR")), "fr", "French of France");
        Same(Words.LanguageOf(CultureInfo.GetCultureInfo("fr-CA")), "fr", "French of Canada");
        Same(Words.LanguageOf(CultureInfo.GetCultureInfo("fr")), "fr", "French");
        Same(Words.LanguageOf(CultureInfo.GetCultureInfo("en-US")), "en", "English");
        Same(Words.LanguageOf(CultureInfo.GetCultureInfo("de-DE")), "en", "anything else");
        Same(Words.LanguageOf(CultureInfo.InvariantCulture), "en", "no culture");
        Same(Words.LanguageOf(null), "en", "nothing");
        // The question of the end is in both languages, and differs from the cancel.
        foreach (string language in Words.Languages)
        {
            foreach (string key in new[] { "quit.title", "quit.body", "quit.stop", "nav.cancel" })
            {
                string text = words.Text(key, language);
                Check(text != key, "the words of " + language + " have no " + key);
                Check(text.Trim().Length > 0, "the words of " + language + " have an empty " + key);
            }
            Check(words.Text("quit.stop", language) != words.Text("nav.cancel", language), "stop and cancel are two buttons");
        }
        // A key that is not there is the key itself.
        Same(words.Text("no.such.key", "fr"), "no.such.key", "a key that is not there");
        // A folder without words: every key is itself, nothing is thrown.
        string nowhere = Path.Combine(Path.GetTempPath(), "no-words-" + Guid.NewGuid().ToString("N"));
        Words none = new Words(nowhere, Read);
        Same(none.Text("quit.title"), "quit.title", "no words at all");
        Same(none.Text("quit.title", "en"), "quit.title", "not even in English");
        // Only English is there: a French user gets the words of England.
        Directory.CreateDirectory(Path.Combine(nowhere, "words"));
        File.Copy(Path.Combine(ui, "words", "en.json"), Path.Combine(nowhere, "words", "en.json"));
        Words english = new Words(nowhere, Read);
        string wanted = words.Text("quit.title", "en");
        Check(wanted != "quit.title", "the words of England were read");
        Same(english.Text("quit.title", "fr"), wanted, "the words of England for a French user");
        Same(english.Text("quit.title", "en"), wanted, "and for an English one");
        Directory.Delete(nowhere, true);
        // The word of a request of the page.
        Dictionary<string, object> request = Line("id", 4, "do", "shell.pick-save", "name", "darwin-pi5.img");
        Same(Words.Field(request, "do"), "shell.pick-save", "do");
        Same(Words.Field(request, "name"), "darwin-pi5.img", "name");
        Same(Words.Field(request, "what"), null, "a field that is not there");
        Same(Words.Field(null, "do"), null, "no request at all");
        Same(Words.Field(Line("id", 4), "id"), null, "a field that is not a text");
    }

    // ---- the link itself, on a child of its own -------------------------------------------------
    //
    // The same EngineLink the window has, started on a Python that answers like an engine: real
    // pipes, real threads, a real end. What is Windows's alone (the job of the system) is stood
    // in for by an IEngineEnd of the test.

    /// <summary>What the window is told, in order, as the thread of the window would get it.</summary>
    private sealed class Inbox
    {
        private readonly BlockingCollection<Action> queue = new BlockingCollection<Action>();

        public void Post(Action work)
        {
            queue.Add(work);
        }

        /// <summary>Runs what came, until <c>until</c> is true or nothing comes for a while.</summary>
        public bool Drain(Func<bool> until, int milliseconds)
        {
            DateTime end = DateTime.UtcNow.AddMilliseconds(milliseconds);
            while (!until() && DateTime.UtcNow < end)
            {
                Action work;
                if (!queue.TryTake(out work, 20))
                {
                    continue;
                }
                work();
            }
            return until();
        }

        public int Left
        {
            get { return queue.Count; }
        }
    }

    /// <summary>The end of the test: the child is killed, as the job would end it.</summary>
    private sealed class KillEnd : IEngineEnd
    {
        public Process process;
        public int ends;

        public void Keep(Process started)
        {
            process = started;
        }

        public void End()
        {
            ends++;
            try
            {
                if (process != null && !process.HasExited)
                {
                    process.Kill();
                }
            }
            catch (InvalidOperationException)
            {
                // gone
            }
            catch (SystemException)
            {
                // gone, with a complaint
            }
        }

        public void Dispose()
        {
        }
    }

    /// <summary>A job that does not take the engine: it must not stay behind.</summary>
    private sealed class RefusingEnd : IEngineEnd
    {
        public int number;

        public void Keep(Process started)
        {
            number = started.Id;
            throw new InvalidOperationException("the job is refused");
        }

        public void End()
        {
        }

        public void Dispose()
        {
        }
    }

    /// <summary>A job that cannot end the engine: it waits for a drive that does not answer.</summary>
    private sealed class HelplessEnd : IEngineEnd
    {
        public void Keep(Process started)
        {
        }

        public void End()
        {
        }

        public void Dispose()
        {
        }
    }

    private static bool Lives(int number)
    {
        try
        {
            using (Process process = Process.GetProcessById(number))
            {
                return !process.HasExited;
            }
        }
        catch (ArgumentException)
        {
            return false; // no process has that number
        }
    }

    private static string python;

    private static string Python()
    {
        if (python != null)
        {
            return python;
        }
        foreach (string name in new[] { "python3", "python" })
        {
            foreach (string folder in (Environment.GetEnvironmentVariable("PATH") ?? "").Split(Path.PathSeparator))
            {
                string file = Path.Combine(folder, name);
                if (File.Exists(file))
                {
                    python = file;
                    return python;
                }
            }
        }
        return python = "";
    }

    private static IDictionary<string, object> ReadJson(string json)
    {
        using (JsonDocument document = JsonDocument.Parse(json))
        {
            if (document.RootElement.ValueKind != JsonValueKind.Object)
            {
                return null;
            }
            Dictionary<string, object> table = new Dictionary<string, object>();
            foreach (JsonProperty property in document.RootElement.EnumerateObject())
            {
                table[property.Name] = property.Value.ValueKind switch
                {
                    JsonValueKind.String => property.Value.GetString(),
                    JsonValueKind.Number => property.Value.TryGetInt64(out long whole) ? (object)whole : property.Value.GetDouble(),
                    JsonValueKind.True => true,
                    JsonValueKind.False => false,
                    _ => null,
                };
            }
            return table;
        }
    }

    private static string MakeJson(IDictionary<string, object> line)
    {
        using (MemoryStream stream = new MemoryStream())
        {
            using (Utf8JsonWriter writer = new Utf8JsonWriter(stream))
            {
                writer.WriteStartObject();
                foreach (KeyValuePair<string, object> pair in line)
                {
                    writer.WritePropertyName(pair.Key);
                    if (pair.Value is string) writer.WriteStringValue((string)pair.Value);
                    else if (pair.Value is long) writer.WriteNumberValue((long)pair.Value);
                    else if (pair.Value is int) writer.WriteNumberValue((int)pair.Value);
                    else writer.WriteNullValue();
                }
                writer.WriteEndObject();
            }
            return Encoding.UTF8.GetString(stream.ToArray());
        }
    }

    private static TestFailure Nothing(string what)
    {
        return new TestFailure(what + ": nothing came");
    }

    /// <summary>What the window is told by the link, written for the test: a line of the output
    /// as it came; "raw:" and a line that is not JSON; "err:" and a line of the standard error
    /// (an event of the log, which has no text as it came); "gone:" and the code; "ended".</summary>
    private static void Record(EngineLink link, List<string> seen)
    {
        link.onLine += (text, line) => seen.Add(Told(text, line));
        link.onGone += code => seen.Add("gone:" + code);
    }

    private static string Told(string text, IDictionary<string, object> line)
    {
        if (text != null)
        {
            return line == null ? "raw:" + text : text;
        }
        object what;
        return line != null && line.TryGetValue("text", out what) && what is string
            ? "err:" + (string)what
            : "?";
    }

    /// <summary>The output of the engine alone, in its order: the two pipes have no order
    /// between them, each keeps its own.</summary>
    private static string[] Output(List<string> seen)
    {
        return seen.FindAll(item => !item.StartsWith("err:", StringComparison.Ordinal)).ToArray();
    }

    private static string[] Errors(List<string> seen)
    {
        return seen.FindAll(item => item.StartsWith("err:", StringComparison.Ordinal)).ToArray();
    }

    private static string Script(string folder, string name, params string[] lines)
    {
        string file = Path.Combine(folder, name);
        File.WriteAllText(file, string.Join("\n", lines) + "\n", new UTF8Encoding(false));
        return file;
    }

    private static Inbox Fresh(out KillEnd end, out List<string> seen)
    {
        end = new KillEnd();
        seen = new List<string>();
        return new Inbox();
    }

    private static void TestEngineLink()
    {
        if (Python() == "")
        {
            Console.WriteLine("window_host: the link was not run (no python3 on this host)");
            return;
        }
        string folder = Path.Combine(Path.GetTempPath(), "link-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(folder);
        try
        {
            // 1. The engine answers each request, and ends at the end of its standard input with
            //    a code. What the window is told, in order: the answers, `finished`, a last line
            //    without an end of line, then the end with its code, then `then`. Once each.
            string echo = Script(folder, "echo.py",
                "import sys",
                "for raw in sys.stdin.buffer:",
                "    text = raw.decode('utf-8').rstrip('\\n')",
                "    sys.stdout.buffer.write(('{\"event\": \"log\", \"text\": \"got ' + str(len(text)) + '\"}\\n').encode('utf-8'))",
                "    sys.stdout.buffer.flush()",
                "    # each request is said back as it came: its bytes are compared one for one",
                "    sys.stdout.buffer.write(b'SAID BACK ' + raw)",
                "    sys.stdout.buffer.flush()",
                "    sys.stderr.buffer.write(b'a word on the way\\n')",
                "    sys.stderr.buffer.flush()",
                "sys.stdout.buffer.write(b'{\"event\": \"finished\", \"ok\": true}\\n')",
                "sys.stdout.buffer.write(b'{\"id\": 7, \"ok\": true, \"result\": {}}')",
                "sys.stdout.buffer.flush()",
                "sys.exit(3)");
            // What the page sends, and what the engine must receive, one for one: the second
            // carries the password of an account.
            const string lookLine = "{\"id\":1,\"do\":\"look\"}";
            const string secret = "{\"id\":2,\"do\":\"check\",\"settings\":{\"password\":\"é \\\" hidden\"}}";
            const string stopLine = "{\"id\":1000000000,\"do\":\"stop\"}";
            const string quitLine = "{\"id\":1000000001,\"do\":\"quit\"}";
            KillEnd end;
            List<string> seen;
            Inbox inbox = Fresh(out end, out seen);
            using (EngineLink link = new EngineLink(Python(), "\"" + echo + "\"", folder, end, inbox.Post, ReadJson, MakeJson))
            {
                Record(link, seen);
                link.Start();
                Check(link.IsRunning, "the engine runs");
                // What the page sends, as it came: the same text reaches the engine.
                Check(link.Send(lookLine), "a request is taken");
                Check(link.Send(secret), "and the next");
                if (!inbox.Drain(() => seen.Count >= 2, 15000))
                {
                    throw Nothing("two lines of the engine");
                }
                // stop (id 1000000000), quit (1000000001), then the end of its standard input.
                link.StopAndQuit(10, () => seen.Add("ended"));
                if (!inbox.Drain(() => seen.Contains("ended"), 15000))
                {
                    throw Nothing("the end of the engine: " + string.Join(" | ", seen.ToArray()));
                }
            }
            inbox.Drain(() => false, 300);
            Same(Output(seen), new[]
            {
                "{\"event\": \"log\", \"text\": \"got 20\"}",
                "raw:SAID BACK " + lookLine,
                "{\"event\": \"log\", \"text\": \"got 59\"}",
                "raw:SAID BACK " + secret, // the one that carries a password
                "{\"event\": \"log\", \"text\": \"got 29\"}",
                "raw:SAID BACK " + stopLine,
                "{\"event\": \"log\", \"text\": \"got 29\"}",
                "raw:SAID BACK " + quitLine,
                "{\"event\": \"finished\", \"ok\": true}",
                "{\"id\": 7, \"ok\": true, \"result\": {}}",
                "gone:3",
                "ended",
            }, "the output of the engine, in order, then its end, then `then`");
            // Each request brought a word on the standard error: four, as events of the log,
            // each whole; and none after the end.
            Same(Errors(seen), new[] { "err:a word on the way", "err:a word on the way", "err:a word on the way", "err:a word on the way" }, "the standard error, as the log");
            Check(seen.FindIndex(item => item.StartsWith("err:", StringComparison.Ordinal) ) < seen.IndexOf("gone:3"), "the words of the error came before the end");
            Same(end.ends, 0, "an engine that ended by itself is not killed");
            Same(inbox.Left, 0, "nothing is left to be told");

            // 2. The engine dies while the work goes on. Its lines, cut as a pipe cuts them,
            //    come whole: a \r\n split in two, a character of two bytes split in two, a line
            //    that is not JSON, one over a mebibyte (thrown away), and a last line without
            //    its end of line.
            string dies = Script(folder, "dies.py",
                "import sys, os, time",
                "out = sys.stdout.buffer",
                "out.write(b'{\"id\": 8, \"ok\": true, \"result\": {\"stages\": []}}\\r'); out.flush()",
                "time.sleep(0.2)",
                "out.write(b'\\n{\"event\": \"stage\", \"key\": \"write\"}\\n'); out.flush()",
                // the first byte of the é (C3), then, in another write, the second (A9) and the rest
                "out.write(b'{\"event\": \"log\", \"text\": \"caf\\xc3'); out.flush()",
                "time.sleep(0.2)",
                "out.write(b'\\xa9 est l\\xc3\\xa0\"}\\n'); out.flush()",
                "out.write(b'this is not json at all\\n'); out.flush()",
                "out.write(b'x' * (1048576 + 5) + b'\\n'); out.flush()",
                "out.write(b'{\"event\": \"finished\", \"ok\": false}'); out.flush()",
                "os._exit(7)");
            inbox = Fresh(out end, out seen);
            using (EngineLink link = new EngineLink(Python(), "\"" + dies + "\"", folder, end, inbox.Post, ReadJson, MakeJson))
            {
                Record(link, seen);
                link.Start();
                Check(inbox.Drain(() => seen.Contains("gone:7"), 15000), "the end of a dead engine is told");
            }
            inbox.Drain(() => false, 300);
            Same(seen.ToArray(), new[]
            {
                "{\"id\": 8, \"ok\": true, \"result\": {\"stages\": []}}",
                "{\"event\": \"stage\", \"key\": \"write\"}",
                "{\"event\": \"log\", \"text\": \"café est là\"}",
                "raw:this is not json at all",
                "{\"event\": \"finished\", \"ok\": false}",
                "gone:7",
            }, "its lines, whole, the too long one thrown away, then its end");
            Check(seen.Count == 6, "nothing after the end: " + string.Join(" | ", seen.ToArray()));
            Same(end.ends, 0, "it ended by itself: nothing to kill");

            // 3. The engine ignores `stop`, `quit` and the end of its standard input. After the
            //    wait it is ended, and the end is told all the same, once.
            string stubborn = Script(folder, "stubborn.py",
                "import sys, time",
                "sys.stdout.buffer.write(b'{\"event\": \"stage\", \"key\": \"write\"}\\n'); sys.stdout.buffer.flush()",
                "for raw in sys.stdin.buffer:",
                "    pass",
                "time.sleep(3600)");
            inbox = Fresh(out end, out seen);
            DateTime begun = DateTime.UtcNow;
            using (EngineLink link = new EngineLink(Python(), "\"" + stubborn + "\"", folder, end, inbox.Post, ReadJson, MakeJson))
            {
                Record(link, seen);
                link.Start();
                Check(inbox.Drain(() => seen.Count >= 1, 15000), "the engine said a stage");
                link.StopAndQuit(1, () => seen.Add("ended"));
                Check(inbox.Drain(() => seen.Contains("ended"), 20000), "the end came all the same: " + string.Join(" | ", seen.ToArray()));
            }
            inbox.Drain(() => false, 300);
            Same(seen[1].StartsWith("gone:", StringComparison.Ordinal), true, "the end, with a code");
            Check(seen[1] != "gone:0", "the code of an engine that was ended is not 0: " + seen[1]);
            Same(seen[2], "ended", "then, after the end");
            Same(seen.Count, 3, "a stage, the end, then: nothing else");
            Same(end.ends >= 1, true, "it was ended");
            Check((DateTime.UtcNow - begun).TotalSeconds < 12, "the wait was that of the timeout, not the long one");

            // 5. The page goes on asking while the window closes: a request sent after `stop`,
            //    `quit` and the end of the input, and after the end of the engine, is dropped
            //    quietly. It is not written to a pipe that is closed, and nothing throws.
            inbox = Fresh(out end, out seen);
            EngineLink closing = new EngineLink(Python(), "\"" + echo + "\"", folder, end, inbox.Post, ReadJson, MakeJson);
            Record(closing, seen);
            closing.Start();
            inbox.Drain(() => false, 300); // a moment: the engine says nothing until it is asked
            Same(seen.Count, 0, "nothing came before the first request: " + string.Join(" | ", seen.ToArray()));
            closing.StopAndQuit(10, () => seen.Add("ended"));
            Check(!closing.Send("{\"id\":50,\"do\":\"look\"}"), "the input is closed: not written, and said");
            Check(inbox.Drain(() => seen.Contains("ended"), 15000), "the end came: " + string.Join(" | ", seen.ToArray()));
            Check(!closing.Send("{\"id\":51,\"do\":\"look\"}"), "the engine is gone: not written, and said");
            closing.Dispose();
            Check(!closing.Send("{\"id\":52,\"do\":\"look\"}"), "the link itself is gone: nothing throws");
            inbox.Drain(() => false, 300);
            // (The two words on the standard error came too: the pipes keep their own order.)
            Same(Output(seen), new[]
            {
                "{\"event\": \"log\", \"text\": \"got 29\"}",
                "raw:SAID BACK " + stopLine,
                "{\"event\": \"log\", \"text\": \"got 29\"}",
                "raw:SAID BACK " + quitLine,
                "{\"event\": \"finished\", \"ok\": true}",
                "{\"id\": 7, \"ok\": true, \"result\": {}}",
                "gone:3",
                "ended",
            }, "stop and quit alone went to the engine; the rest was dropped");
            Same(Errors(seen).Length, 2, "a word on the standard error for each request that went");

            // 4. The engine ends, and a child of its own holds the pipe open. The end is told all
            //    the same, once, after the lines that came; the child is not waited for. And a
            //    line the child writes after that is not handed over: the end was told.
            string stop = Path.Combine(folder, "stop");
            string late = Path.Combine(folder, "late");
            string orphan = Script(folder, "orphan.py",
                "import sys, os, time, subprocess",
                "child = '" + Script(folder, "child.py",
                    "import os, sys, time",
                    "# at most a minute, whatever comes: a test that dies must not leave it behind",
                    "def wait_for(path):",
                    "    end = time.monotonic() + 60",
                    "    while not os.path.exists(path) and time.monotonic() < end:",
                    "        time.sleep(0.05)",
                    "wait_for(sys.argv[1])",
                    "sys.stdout.buffer.write(b'{\"event\": \"log\", \"text\": \"too late\"}\\n')",
                    "sys.stdout.buffer.flush()",
                    "wait_for(sys.argv[2])").Replace("\\", "\\\\") + "'",
                "subprocess.Popen([sys.executable, '-I', child, '" + late.Replace("\\", "\\\\") + "', '" + stop.Replace("\\", "\\\\") + "'])",
                "sys.stdout.buffer.write(b'{\"event\": \"stage\", \"key\": \"write\"}\\n'); sys.stdout.buffer.flush()",
                "sys.exit(5)");
            inbox = Fresh(out end, out seen);
            using (EngineLink link = new EngineLink(Python(), "\"" + orphan + "\"", folder, end, inbox.Post, ReadJson, MakeJson))
            {
                Record(link, seen);
                link.Start();
                Check(inbox.Drain(() => seen.Contains("gone:5"), 30000), "the end is told though a child holds the pipe: " + string.Join(" | ", seen.ToArray()));
            }
            inbox.Drain(() => false, 500);
            Same(seen.ToArray(), new[] { "{\"event\": \"stage\", \"key\": \"write\"}", "gone:5" }, "a stage, then the end: nothing after it");
            // The child writes now, after the end was told: the window is told nothing more.
            File.WriteAllText(late, "");
            Thread.Sleep(1500);
            inbox.Drain(() => false, 500);
            Same(seen.ToArray(), new[] { "{\"event\": \"stage\", \"key\": \"write\"}", "gone:5" }, "a line that comes after the end is not handed over");
            Check(end.ends >= 1, "the job of the engine was ended: its child is gone too");
            Same(inbox.Left, 0, "nothing is left to be told");

            // 6. The engine dies, its link is let go as its end is told, and another is started
            //    on the same window: the request goes to the second, which answers. `then` of the
            //    first is told though its link was let go by then.
            inbox = Fresh(out end, out seen);
            EngineLink dead = new EngineLink(Python(), "\"" + dies + "\"", folder, end, inbox.Post, ReadJson, MakeJson);
            bool letGo = false;
            dead.onGone += code =>
            {
                dead.Dispose();
                letGo = true;
            };
            dead.Start();
            dead.StopAndQuit(10, () => seen.Add(letGo ? "ended, let go" : "ended"));
            Check(inbox.Drain(() => seen.Count > 0, 15000), "the end of the first engine is told");
            Same(seen.ToArray(), new[] { "ended, let go" }, "`then`, after the link was let go");
            Check(!dead.Send(lookLine), "the first takes nothing more");
            seen.Clear();
            using (EngineLink next = new EngineLink(Python(), "\"" + echo + "\"", folder, end, inbox.Post, ReadJson, MakeJson))
            {
                Record(next, seen);
                next.Start();
                Check(next.Send(lookLine), "the second takes the request");
                Check(inbox.Drain(() => seen.Contains("raw:SAID BACK " + lookLine), 15000), "and has it: " + string.Join(" | ", seen.ToArray()));
            }

            // 7. The environment that is given is all that the engine sees, and its children too.
            string sees = Script(folder, "sees.py",
                "import os, sys",
                "names = ('OF_THE_SHELL', 'GIVEN')",
                "print('sees ' + ' '.join(name + '=' + os.environ.get(name, 'none') for name in names), flush=True)");
            Environment.SetEnvironmentVariable("OF_THE_SHELL", "here");
            foreach (bool whole in new[] { false, true })
            {
                inbox = Fresh(out end, out seen);
                Dictionary<string, string> given = whole ? null : new Dictionary<string, string> { { "GIVEN", "é \\ here" } };
                using (EngineLink link = new EngineLink(Python(), "-X utf8 \"" + sees + "\"", folder, end, inbox.Post, ReadJson, MakeJson, given))
                {
                    Record(link, seen);
                    link.Start();
                    Check(inbox.Drain(() => seen.Contains("gone:0"), 15000), "the engine said what it sees: " + string.Join(" | ", seen.ToArray()));
                }
                Same(Output(seen)[0], whole ? "raw:sees OF_THE_SHELL=here GIVEN=none" : "raw:sees OF_THE_SHELL=none GIVEN=é \\ here", "the environment of the engine");
            }
            Environment.SetEnvironmentVariable("OF_THE_SHELL", null);

            // 8. The job does not take the engine: the start says so, and the engine is ended.
            RefusingEnd refusing = new RefusingEnd();
            using (EngineLink link = new EngineLink(Python(), "\"" + stubborn + "\"", folder, refusing, inbox.Post, ReadJson, MakeJson))
            {
                bool thrown = false;
                try
                {
                    link.Start();
                }
                catch (InvalidOperationException)
                {
                    thrown = true;
                }
                Check(thrown, "the start says that the job was refused");
                Check(!link.IsRunning, "nothing runs");
                Check(!link.Send(lookLine), "nothing is taken");
                Check(refusing.number != 0, "the engine had been started");
                Check(SpinWait.SpinUntil(() => !Lives(refusing.number), 10000), "the engine that was started is ended");
            }

            // 9. The engine cannot be ended (it waits for a drive that does not answer): its end
            //    is told all the same, for the window must close.
            inbox = Fresh(out end, out seen);
            using (EngineLink link = new EngineLink(Python(), "\"" + stubborn + "\"", folder, new HelplessEnd(), inbox.Post, ReadJson, MakeJson))
            {
                Record(link, seen);
                link.Start();
                Check(inbox.Drain(() => seen.Count >= 1, 15000), "the engine said a stage");
                link.StopAndQuit(1, () => seen.Add("ended"));
                Check(inbox.Drain(() => seen.Contains("ended"), 10000), "the window is not kept: " + string.Join(" | ", seen.ToArray()));
                Check(!link.IsRunning, "nothing is waited for any more");
            }
            inbox.Drain(() => false, 500);
            Same(seen.Count, 3, "a stage, the end, then: once each, though the process ended after");
        }
        finally
        {
            // The child that holds the pipe is told to go, and given a moment to.
            File.WriteAllText(Path.Combine(folder, "stop"), "");
            Thread.Sleep(400);
            try
            {
                Directory.Delete(folder, recursive: true);
            }
            catch (IOException)
            {
                // a child of the test still has a file open: it ends by itself
            }
        }
    }
    public static int Main(string[] arguments)
    {
        try
        {
            TestLineSplitter();
            TestEngineWatcher();
            TestEnginePlan();
            TestEngineStarts();
            TestEngineEnvironment();
            TestQuote();
            TestWords(arguments.Length > 0 ? arguments[0] : Path.Combine(Directory.GetCurrentDirectory(), "ui"));
            TestPage();
            TestEngineLink();
            Console.WriteLine("window_host: all tests passed");
            return 0;
        }
        catch (TestFailure failure)
        {
            Console.Error.WriteLine("window_host: FAILED: " + failure.Message);
            return 1;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine("window_host: FAILED: " + error);
            return 1;
        }
    }
}
