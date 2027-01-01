// EngineLink.cs: the engine, a process that talks JSON lines on its standard input and output.
// Its lines are cut whole out of the bytes that the pipe gives and handed over on the thread of
// the window; what goes to it is written from one thread of its own, in order. When it ends by
// itself, the window is told, once, after its last line. Nothing of Windows.Forms nor of
// WebView2: the host test runs it on a child of its own.
// SPDX-License-Identifier: MIT
#nullable enable
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Threading;

namespace DarwinPi5.Installer
{
    public sealed class EngineLink : IDisposable
    {
        /// <summary>A line of the engine, as it came. <c>line</c> is it read as an object, or
        /// <c>null</c> when it is not JSON: the window shows the text in its log. On the thread
        /// of the window.</summary>
        public delegate void Line(string? text, IDictionary<string, object>? line);

        /// <summary>After the engine ended by itself: its exit code. On the thread of the window,
        /// once, after its last line.</summary>
        public delegate void Gone(int code);

        /// <summary>After its end was waited for, on the thread of the window: once.</summary>
        public delegate void Ended();

        /// <summary>The numbers of the requests of the shell itself: those of the window are its
        /// own, and these are far.</summary>
        private const int FirstOwnNumber = 1000000000;

        /// <summary>The time the last lines are given to come, before what holds the pipe is
        /// ended, and before the pipe is given up.</summary>
        private static readonly TimeSpan LastLines = TimeSpan.FromSeconds(2);

        /// <summary>The bytes read from a pipe at a time.</summary>
        private const int Piece = 65536;

        private readonly Process process = new Process();
        private readonly IEngineEnd end;
        private readonly Action<Action> toWindow;
        private readonly Reader read;
        private readonly Maker make;
        private readonly object gate = new object();
        private readonly BlockingCollection<byte[]> outbox = new BlockingCollection<byte[]>();

        // under the gate
        private bool started;
        private bool inputClosed;
        private bool processGone;
        private int? exitCode;
        private bool outputEnded; // the end of the pipe came, or the output was given up
        private bool givenUp; // nothing of the output is handed over any more
        private bool endTold;
        private int ownNumber = FirstOwnNumber;
        private Timer? deadline;
        private int working; // the threads that still use the pipes of the process

        // the thread of the window only
        private bool exitTold;
        private Ended? afterExit;

        /// <param name="executable">The program of the engine.</param>
        /// <param name="arguments">Its arguments as Windows cuts them (<c>EnginePlan.Quote</c>).</param>
        /// <param name="folder">Where it is started: the folder of the application.</param>
        /// <param name="end">What ends it, and its children, with the shell.</param>
        /// <param name="toWindow">How work is handed to the thread of the window, in order.</param>
        /// <param name="read">How a line is read as an object, to be routed.</param>
        /// <param name="make">How the requests of the shell, and the events of its log, are
        /// written as JSON.</param>
        /// <param name="environment">All that the engine sees of the environment; <c>null</c>
        /// for that of the shell, whole.</param>
        public EngineLink(
            string executable,
            string arguments,
            string folder,
            IEngineEnd end,
            Action<Action> toWindow,
            Reader read,
            Maker make,
            IDictionary<string, string>? environment = null)
        {
            process.StartInfo = new ProcessStartInfo
            {
                FileName = executable,
                Arguments = arguments,
                WorkingDirectory = folder,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardInput = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            if (environment != null)
            {
                process.StartInfo.EnvironmentVariables.Clear();
                foreach (KeyValuePair<string, string> pair in environment)
                {
                    process.StartInfo.EnvironmentVariables[pair.Key] = pair.Value;
                }
            }
            this.end = end;
            this.toWindow = toWindow;
            this.read = read;
            this.make = make;
        }

        public event Line? onLine;

        public event Gone? onGone;

        public bool IsRunning
        {
            get
            {
                lock (gate)
                {
                    return started && !processGone;
                }
            }
        }

        /// <summary>Starts the engine. Throws when it cannot be: then nothing of it is left.</summary>
        public void Start()
        {
            lock (gate)
            {
                started = true;
                working = 3;
            }
            try
            {
                process.Start();
                end.Keep(process);
            }
            catch
            {
                lock (gate)
                {
                    started = false;
                    working = 0; // no thread was started: the pipes are let go with the process
                }
                Dispose(); // one that was started, and that the job did not take, is ended
                throw;
            }
            StartThread("engine writer", WriteOut);
            StartThread("engine reader", ReadOutput);
            StartThread("engine errors", ReadComplaints);
            StartThread("engine exit", WaitForExit);
        }

        private void StartThread(string name, ThreadStart work)
        {
            new Thread(work) { IsBackground = true, Name = name }.Start();
        }

        /// <summary>
        /// A request to the engine, as it came from the window: one line of JSON, written after
        /// those before it. The end of the line is added; nothing else is touched. Says whether
        /// it was taken: <c>false</c> when the engine is gone, or was told to go.
        /// </summary>
        public bool Send(string line)
        {
            lock (gate)
            {
                if (!started || inputClosed || processGone)
                {
                    return false;
                }
            }
            byte[] bytes = new UTF8Encoding(false, false).GetBytes(line + "\n");
            try
            {
                if (outbox.TryAdd(bytes))
                {
                    return true;
                }
                Array.Clear(bytes, 0, bytes.Length); // a request may hold the password
            }
            catch (ObjectDisposedException)
            {
                Array.Clear(bytes, 0, bytes.Length); // the link was let go meanwhile: nothing goes
            }
            catch (InvalidOperationException)
            {
                Array.Clear(bytes, 0, bytes.Length); // the same: the box was closed
            }
            return false;
        }

        /// <summary>
        /// <c>stop</c>, then <c>quit</c>, then the end of its standard input: all three end the
        /// work. The window waits <c>seconds</c> for the engine, then ends it and all it started.
        /// <c>then</c> is called once its end was told, on the thread of the window, once.
        /// </summary>
        public void StopAndQuit(int seconds, Ended then)
        {
            afterExit = then;
            lock (gate)
            {
                if (endTold)
                {
                    // Its end was told already: there is nothing to wait for.
                    TellExited();
                    return;
                }
            }
            if (IsRunning)
            {
                int first;
                lock (gate)
                {
                    first = ownNumber;
                    ownNumber += 2;
                }
                Send(Own(first, "stop"));
                Send(Own(first + 1, "quit"));
                CloseInput();
            }
            lock (gate)
            {
                // Once: when the end did not come in time, the engine is ended. A second call
                // does not wait twice.
                if (deadline == null)
                {
                    deadline = new Timer(Impatient, null, TimeSpan.FromSeconds(seconds), Timeout.InfiniteTimeSpan);
                }
            }
        }

        private string Own(int number, string what)
        {
            Dictionary<string, object> request = new Dictionary<string, object>();
            request["id"] = number;
            request["do"] = what;
            return make(request);
        }

        /// <summary>The engine was not gone in time: it is ended, and all it started. Their pipes
        /// close by themselves, and the last lines come; then what is left is given up, the
        /// process too: one that waits for a drive that does not answer is ended by Windows only
        /// when that wait is over, and the window does not stay for it.</summary>
        private void Impatient(object? _)
        {
            EndTheJob();
            StartThread("engine last wait", () =>
            {
                Thread.Sleep(LastLines);
                lock (gate)
                {
                    processGone = true;
                }
                GiveUp();
            });
        }

        /// <summary>
        /// The output is given up for ended: a process the shell does not hold may keep the pipe
        /// open for good. Nothing that comes after is handed over, so the end is still told after
        /// the last line the window will see. The pipe is never closed here: a thread may be
        /// waiting on it, and closing a stream waits for that read to return.
        /// </summary>
        private void GiveUp()
        {
            lock (gate)
            {
                if (endTold)
                {
                    return;
                }
                givenUp = true;
                outputEnded = true;
            }
            TellEnd();
        }

        private void EndTheJob()
        {
            lock (gate)
            {
                if (endTold)
                {
                    return; // the end was told: nothing is waited for any more
                }
            }
            end.End();
        }

        /// <summary>What goes to the engine, in order, from one thread.</summary>
        private void WriteOut()
        {
            try
            {
                foreach (byte[] bytes in outbox.GetConsumingEnumerable())
                {
                    try
                    {
                        if (bytes.Length != 0)
                        {
                            // Bytes, and not the writer of Process: it may begin with a mark of
                            // its own, or use the code page of the console. UTF-8, as it came.
                            process.StandardInput.BaseStream.Write(bytes, 0, bytes.Length);
                            process.StandardInput.BaseStream.Flush();
                        }
                        else
                        {
                            process.StandardInput.BaseStream.Close(); // the end of its standard input
                        }
                    }
                    catch (ObjectDisposedException)
                    {
                        // the shell is ending: nothing more goes
                    }
                    catch (IOException)
                    {
                        // the engine is gone: its end is told by its standard output
                    }
                    finally
                    {
                        Array.Clear(bytes, 0, bytes.Length); // a request may hold the password
                    }
                }
            }
            finally
            {
                OneLess();
            }
        }

        private void CloseInput()
        {
            lock (gate)
            {
                if (inputClosed)
                {
                    return;
                }
                inputClosed = true;
            }
            outbox.Add(new byte[0]); // after all those before it
        }

        /// <summary>What the engine wrote. At the end of the pipe, the last line comes, then the
        /// end of all.</summary>
        private void ReadOutput()
        {
            try
            {
                LineSplitter splitter = new LineSplitter();
                try
                {
                    Stream pipe = process.StandardOutput.BaseStream;
                    byte[] bytes = new byte[Piece];
                    while (true)
                    {
                        int count = pipe.Read(bytes, 0, bytes.Length);
                        if (count == 0)
                        {
                            break;
                        }
                        foreach (string line in splitter.Feed(bytes, 0, count))
                        {
                            Deliver(line);
                        }
                    }
                }
                catch (ObjectDisposedException)
                {
                    // the shell is ending, and the pipe with it
                }
                catch (IOException)
                {
                    // the pipe is broken: the same as its end
                }
                foreach (string line in splitter.Finish())
                {
                    Deliver(line);
                }
                lock (gate)
                {
                    if (!givenUp)
                    {
                        outputEnded = true;
                    }
                }
                TellEnd();
            }
            finally
            {
                OneLess();
            }
        }

        /// <summary>What the engine says on its standard error: the window shows it in its log,
        /// as an event whose text is made JSON, never stuck to other text.</summary>
        private void ReadComplaints()
        {
            try
            {
                LineSplitter splitter = new LineSplitter();
                try
                {
                    Stream pipe = process.StandardError.BaseStream;
                    byte[] bytes = new byte[Piece];
                    while (true)
                    {
                        int count = pipe.Read(bytes, 0, bytes.Length);
                        if (count == 0)
                        {
                            break;
                        }
                        foreach (string line in splitter.Feed(bytes, 0, count))
                        {
                            Log(line);
                        }
                    }
                }
                catch (ObjectDisposedException)
                {
                    // the shell is ending
                }
                catch (IOException)
                {
                    // the pipe is broken
                }
                foreach (string line in splitter.Finish())
                {
                    Log(line);
                }
            }
            finally
            {
                OneLess();
            }
        }

        /// <summary>A line of the output: handed to the window as it came, with what it reads as
        /// when it is JSON. A line that is not JSON is not a fault of the shell: the window shows
        /// it in its log.</summary>
        private void Deliver(string text)
        {
            IDictionary<string, object>? line = null;
            try
            {
                line = read(text);
            }
            catch (Exception error)
            {
                // The reader is given this text alone, so whatever it throws is about this text.
                // What says the runtime itself is in trouble is not hidden.
                if (error is OutOfMemoryException || error is ThreadAbortException)
                {
                    throw;
                }
                line = null;
            }
            Hand(() =>
            {
                if (onLine != null)
                {
                    onLine(text, line);
                }
            });
        }

        private void Log(string text)
        {
            Hand(() =>
            {
                if (onLine != null)
                {
                    onLine(null, LogEvent(text));
                }
            });
        }

        /// <summary>Hands work to the thread of the window, unless the output was given up: then
        /// the end was told after the last line, and nothing may come after it.</summary>
        private void Hand(Action work)
        {
            lock (gate)
            {
                if (givenUp)
                {
                    return;
                }
                // Under the gate: what is handed over is in order with the end, which is told
                // under the gate too.
                toWindow(work);
            }
        }

        /// <summary>The event of a line of the log: <c>{"event": "log", "text": "…"}</c>.</summary>
        public static IDictionary<string, object> LogEvent(string text)
        {
            Dictionary<string, object> line = new Dictionary<string, object>();
            line["event"] = "log";
            line["text"] = text;
            return line;
        }

        private void WaitForExit()
        {
            try
            {
                process.WaitForExit();
            }
            catch (InvalidOperationException)
            {
                // no process, or none any more: as gone
            }
            catch (SystemException)
            {
                // the same
            }
            lock (gate)
            {
                try
                {
                    exitCode = process.HasExited ? process.ExitCode : 0;
                }
                catch (InvalidOperationException)
                {
                    exitCode = 0;
                }
                processGone = true;
            }
            TellEnd();
            lock (gate)
            {
                if (outputEnded || endTold)
                {
                    return; // the usual case: the end of the pipe follows the process by an instant
                }
            }
            // The engine is gone and its output is not at its end: a child of the engine holds
            // the pipe. Its last lines are given a moment to come; then the job is ended, which
            // closes the pipes of all it holds; then what is left is given up.
            StartThread("engine drain", Drain);
        }

        private void Drain()
        {
            Thread.Sleep(LastLines);
            if (IsEnded())
            {
                return;
            }
            EndTheJob();
            Thread.Sleep(LastLines);
            GiveUp();
        }

        private bool IsEnded()
        {
            lock (gate)
            {
                return endTold;
            }
        }

        private void OneLess()
        {
            lock (gate)
            {
                working--;
            }
        }

        /// <summary>
        /// The end of the engine is told once, after its last line: when its standard output
        /// ended and the process is gone. Both may come in either order: the one that comes last
        /// tells it, on the thread of the window, after everything that was handed over.
        /// </summary>
        private void TellEnd()
        {
            bool tell;
            int code;
            lock (gate)
            {
                tell = outputEnded && processGone && !endTold;
                endTold |= tell;
                code = exitCode ?? 0;
                if (tell)
                {
                    deadline?.Dispose();
                    deadline = null;
                }
            }
            if (!tell)
            {
                return;
            }
            toWindow(() =>
            {
                if (onGone != null)
                {
                    onGone(code);
                }
                TellExited();
            });
        }

        private void TellExited()
        {
            if (exitTold)
            {
                return;
            }
            exitTold = true;
            afterExit?.Invoke();
        }

        public void Dispose()
        {
            bool quiet;
            lock (gate)
            {
                deadline?.Dispose();
                deadline = null;
                quiet = working == 0;
            }
            outbox.CompleteAdding();
            end.Dispose(); // the job is closed: all that is in it ends
            try
            {
                if (!process.HasExited)
                {
                    process.Kill(); // the engine itself, if it is still there
                }
            }
            catch (InvalidOperationException)
            {
                // gone already
            }
            catch (SystemException)
            {
                // not ours to end any more: the job has it
            }
            // The pipes are let go only when no thread waits on them: closing a stream waits
            // for the read that holds it, and that read may never return. A thread that still
            // waits is of the background: it ends with the program.
            if (quiet)
            {
                process.Dispose();
            }
        }
    }
}
