// MainWindow.cs: the window: a page of ui/ in a WebView2, the engine behind it, and the bridge
// of the contract between the two. Nothing is navigated to but the page of the application and
// its page of the missing parts, and nothing is asked of the network; nothing is shown of the
// browser's own (its tools, its dialogs, its keeper of passwords). The window is asked before it
// closes while the work goes on, and stays alive while it waits for the engine.
// SPDX-License-Identifier: MIT
#nullable enable
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Web.Script.Serialization;
using System.Windows.Forms;
using Microsoft.Web.WebView2.Core;
using Microsoft.Web.WebView2.WinForms;

namespace DarwinPi5.Installer
{
    internal sealed class MainWindow : Form
    {
        /// <summary>The page of the window, at 96 dpi, and its least size.</summary>
        public const int PageWidth = 900;

        public const int PageHeight = 640;

        public const int LeastWidth = 760;

        public const int LeastHeight = 560;

        /// <summary>The dpi the sizes above are given for.</summary>
        private const int DpiOf96 = 96;

        /// <summary>The folder of the window as a host of its own, and its two pages: the names
        /// and the rules are <see cref="PageRule"/>'s, which the host test runs.</summary>
        public const string Host = PageRule.Host;

        public const string Page = PageRule.Address;

        public const string Missing = PageRule.Missing;

        /// <summary>The two addresses the shell knows: the window never gives one.</summary>
        public const string Guide = "https://github.com/elkir0/darwin-pi5/blob/main/docs/install.md";

        public const string Issues = "https://github.com/elkir0/darwin-pi5/issues";

        /// <summary>
        /// What the shell puts in the page before it is read: the `send` of the contract, the
        /// name of the system, and the way back. A constant: nothing of the engine nor of the
        /// page is ever put into a script.
        /// </summary>
        public const string Listening =
            "window.shell = window.shell || {};\n"
            + "window.shell.system = 'windows';\n"
            + "window.shell.send = function (object) { window.chrome.webview.postMessage(object); };\n"
            + "window.chrome.webview.addEventListener('message', function (event) { window.shell.receive(event.data); });\n";

        /// <summary>
        /// What stays in the menu of the right click, by the name WebView2 gives each item: the
        /// English label in lower camel case. The rest is taken out, so that no "inspect", "save
        /// as", "open in a new window" nor "back" is offered.
        /// </summary>
        public static readonly string[] MenuKept = { "undo", "redo", "cut", "copy", "paste", "selectAll" };

        /// <summary>The wait for the engine when the work is stopped, and when nothing goes on.</summary>
        public const int WaitWhileWorking = 10;

        public const int WaitIdle = 3;

        /// <summary>Of <c>WM_ENDSESSION</c>: Windows is ending the session, and goes on.</summary>
        private const int WmEndSession = 0x0016;

        private readonly string folder;
        private readonly string? replacement;
        private readonly Words words;
        private readonly JavaScriptSerializer json = new JavaScriptSerializer { MaxJsonLength = LineSplitter.Megabyte + 4096 };
        private readonly WebView2 view = new WebView2();
        private readonly EngineWatcher watcher = new EngineWatcher();
        private readonly EngineStarts starts = new EngineStarts();
        private readonly Stopwatch clock = Stopwatch.StartNew();
        private readonly List<string> waiting = new List<string>();
        private readonly uint show;
        private EngineLink? link;
        private Native.Awake? awake;
        private bool engineStarted;
        private bool stopping;
        private bool closing;
        private bool pageShown;
        private bool pageGone; // what showed the page stopped, or never came
        private bool pageGoneTold;
        private bool telling; // a box of the shell is open: another waits for its end
        private string? theEnd; // of the work, when no page could show it

        /// <param name="folder">The folder of the application, where <c>app</c> is.</param>
        /// <param name="replacement">What replaces the engine in a build made with
        /// <c>WITH_FAKE_ENGINE</c>: the fake one, for a window under test. Else <c>null</c>.</param>
        /// <param name="show">The message that brings the window in front.</param>
        public MainWindow(string folder, string? replacement, uint show)
        {
            this.folder = folder;
            this.replacement = replacement;
            this.show = show;
            words = new Words(Path.Combine(folder, "app", "ui"), Read);
            Text = Say.Name;
            Icon = IconOf();
            AutoScaleMode = AutoScaleMode.Dpi;
            AutoScaleDimensions = new SizeF(DpiOf96, DpiOf96);
            ClientSize = Scaled(PageWidth, PageHeight);
            MinimumSize = Scaled(LeastWidth, LeastHeight);
            StartPosition = FormStartPosition.Manual;
            view.Dock = DockStyle.Fill;
            Controls.Add(view);
            Load += Loaded;
            FormClosing += BeforeClose;
            Shown += delegate { Center(); };
        }

        private static Icon IconOf()
        {
            Stream stream = typeof(MainWindow).Assembly.GetManifestResourceStream("installer.ico");
            if (stream == null)
            {
                throw new InvalidOperationException("the icon of the window is not in the program");
            }
            using (stream)
            {
                return new Icon(stream);
            }
        }

        /// <summary>A size of the page at 96 dpi, as the screen of this window shows it.</summary>
        private int Scaled(int of96)
        {
            return Math.Max(1, of96 * DeviceDpi / DpiOf96);
        }

        private Size Scaled(int width, int height)
        {
            return new Size(Scaled(width), Scaled(height));
        }

        /// <summary>In the middle of what is free on the screen the window is on, and never
        /// larger than it: at 200 % many a screen is lower than the page.</summary>
        private void Center()
        {
            Rectangle area = Screen.FromControl(this).WorkingArea;
            if (Width > area.Width || Height > area.Height)
            {
                MinimumSize = new Size(Math.Min(MinimumSize.Width, area.Width), Math.Min(MinimumSize.Height, area.Height));
                Size = new Size(Math.Min(Width, area.Width), Math.Min(Height, area.Height));
            }
            Location = new Point(
                area.Left + Math.Max(0, (area.Width - Width) / 2),
                area.Top + Math.Max(0, (area.Height - Height) / 2));
        }

        // ---- the page --------------------------------------------------------------------------------

        /// <summary>The window is shown: the part of Windows that shows a page is looked for, and
        /// the page is read.</summary>
        private async void Loaded(object? sender, EventArgs e)
        {
            // The loader of WebView2 is looked for by its full path, and never by its name alone
            // in the folder of the program: since the first call of the program, a library is
            // looked for in the folder of the system alone. An absolute path is what it wants.
            CoreWebView2Environment.SetLoaderDllFolderPath(Path.GetFullPath(Path.Combine(folder, "app", "lib")));
            CoreWebView2Environment environment;
            try
            {
                if (string.IsNullOrEmpty(CoreWebView2Environment.GetAvailableBrowserVersionString(null)))
                {
                    NoPage(true);
                    return;
                }
                environment = await CoreWebView2Environment.CreateAsync(
                    null,
                    Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), Say.Name, "WebView2"),
                    new CoreWebView2EnvironmentOptions
                    {
                        Language = CultureInfo.CurrentUICulture.Name,
                        AllowSingleSignOnUsingOSPrimaryAccount = false,
                    });
            }
            catch (Exception error)
            {
                // Not there (WebView2 says so itself), or there and not loadable: a part of
                // Windows, or a part of this application.
                NoPage(error is WebView2RuntimeNotFoundException);
                return;
            }
            if (IsDisposed || view.IsDisposed)
            {
                return; // closed while that part was starting
            }
            try
            {
                await view.EnsureCoreWebView2Async(environment);
                CoreWebView2 core = view.CoreWebView2 ?? throw new InvalidOperationException("no page");
                core.SetVirtualHostNameToFolderMapping(Host, Path.GetFullPath(Path.Combine(folder, "app", "ui")), CoreWebView2HostResourceAccessKind.DenyCors);
                Shut(core.Settings);
                core.NavigationStarting += delegate (object? _, CoreWebView2NavigationStartingEventArgs e) { e.Cancel = !Allowed(e.Uri); };
                core.FrameNavigationStarting += delegate (object? _, CoreWebView2NavigationStartingEventArgs e) { e.Cancel = true; };
                core.NewWindowRequested += delegate (object? _, CoreWebView2NewWindowRequestedEventArgs e) { e.Handled = true; };
                core.DownloadStarting += delegate (object? _, CoreWebView2DownloadStartingEventArgs e) { e.Cancel = true; };
                core.PermissionRequested += delegate (object? _, CoreWebView2PermissionRequestedEventArgs e)
                {
                    e.State = CoreWebView2PermissionState.Deny;
                    e.Handled = true;
                };
                core.ContextMenuRequested += MenuAsked;
                core.WebResourceRequested += Asked;
                core.WebMessageReceived += Message;
                core.NavigationCompleted += Navigated;
                core.ProcessFailed += Failed;
                core.AddWebResourceRequestedFilter("*", CoreWebView2WebResourceContext.All);
                await core.AddScriptToExecuteOnDocumentCreatedAsync(Listening);
                view.DefaultBackgroundColor = Color.FromArgb(0x0b, 0x0f, 0x14);
                core.Navigate(Page);
            }
            catch (Exception error)
            {
                NoPage(error is WebView2RuntimeNotFoundException);
            }
        }

        /// <summary>
        /// What the page asks, it asks in its own dialogs, and what it keeps, it keeps itself:
        /// nothing of the browser's tools, its keeper of passwords, its filling of forms, its bar
        /// of status, its dialogs, nor its host objects is offered. The user may still read the
        /// page larger: the zoom stays.
        /// </summary>
        internal static void Shut(CoreWebView2Settings settings)
        {
            settings.AreDevToolsEnabled = false;
            settings.AreBrowserAcceleratorKeysEnabled = false;
            settings.IsPasswordAutosaveEnabled = false;
            settings.IsGeneralAutofillEnabled = false;
            settings.IsStatusBarEnabled = false;
            settings.AreDefaultScriptDialogsEnabled = false;
            settings.AreHostObjectsAllowed = false;
            settings.IsBuiltInErrorPageEnabled = false;
            settings.IsSwipeNavigationEnabled = false;
            settings.IsZoomControlEnabled = true;
        }

        /// <summary>Only the page of the application, and its page of the missing parts: the
        /// rule is in Core.cs, where the host test runs it.</summary>
        private static bool Allowed(string? uri)
        {
            return PageRule.Allowed(uri);
        }

        /// <summary>The page itself, with or without what follows its question mark.</summary>
        private static bool IsOurPage(string? uri)
        {
            return PageRule.IsOurPage(uri);
        }

        /// <summary>Nothing leaves: the page asks for what is beside it, and for nothing else.
        /// What it asks otherwise is answered with a refusal.</summary>
        private void Asked(object? sender, CoreWebView2WebResourceRequestedEventArgs e)
        {
            string? uri = e.Request.Uri;
            if (uri == null || uri.StartsWith("https://" + Host + "/", StringComparison.Ordinal) || uri.StartsWith("data:", StringComparison.Ordinal))
            {
                return;
            }
            using (MemoryStream nothing = new MemoryStream(new byte[0], false))
            {
                e.Response = view.CoreWebView2?.Environment.CreateWebResourceResponse(nothing, 403, "Forbidden", "");
            }
        }

        /// <summary>The menu of the right click: what is left is the menu of Windows itself, with
        /// its own words, and its commands work.</summary>
        private static void MenuAsked(object? sender, CoreWebView2ContextMenuRequestedEventArgs e)
        {
            for (int at = e.MenuItems.Count - 1; at >= 0; at--)
            {
                if (Array.IndexOf(MenuKept, e.MenuItems[at].Name) < 0)
                {
                    e.MenuItems.RemoveAt(at);
                }
            }
            // Handled stays false: the menu that is left is shown by WebView2.
            if (e.MenuItems.Count == 0)
            {
                e.Handled = true;
            }
        }

        private void Navigated(object? sender, CoreWebView2NavigationCompletedEventArgs e)
        {
            if (!e.IsSuccess)
            {
                if (!pageShown)
                {
                    ShowMissing("no-kit"); // the page could not be read: a part is not there
                }
                return;
            }
            if (pageShown || view.CoreWebView2?.Source != Page)
            {
                return;
            }
            pageShown = true;
            StartEngine(); // the engine waits for the page: nothing it says is lost
        }

        /// <summary>The page of the window for an engine that cannot be started, in the language
        /// of the user and for this system.</summary>
        private void ShowMissing(string why)
        {
            view.CoreWebView2?.Navigate(Missing + "?why=" + why + "&lang=" + words.Language + "&system=windows");
        }

        private void Failed(object? sender, CoreWebView2ProcessFailedEventArgs e)
        {
            // The two whose end takes the page away. WebView2 starts its other processes again.
            if (e.ProcessFailedKind == CoreWebView2ProcessFailedKind.BrowserProcessExited
                || e.ProcessFailedKind == CoreWebView2ProcessFailedKind.RenderProcessExited)
            {
                // Not from here: a box must not be open while WebView2 waits for this to return.
                ToWindow(delegate
                {
                    if (!pageGone)
                    {
                        pageGone = true;
                        TellWithoutPage();
                    }
                });
            }
        }

        /// <summary>
        /// What the page can say no more, one box at a time: that it is gone, then the end of the
        /// work, which goes on without it. The window stays for that end, then closes. Nothing is
        /// said when the window is closing: the user asked for it.
        /// </summary>
        private void TellWithoutPage()
        {
            if (!pageGone || telling || stopping || closing)
            {
                return;
            }
            if (theEnd == null && !pageGoneTold)
            {
                pageGoneTold = true;
                Tell(watcher.Working ? Say.PageGoneAtWork() : Say.PageGone());
            }
            if (theEnd != null && !closing)
            {
                Tell(theEnd); // it may have come while the first box was open
            }
            else if (watcher.Working)
            {
                return; // its end is told by EndNotShown
            }
            if (!closing)
            {
                Close();
            }
        }

        private void Tell(string words)
        {
            telling = true;
            MessageBox.Show(this, words, Say.Name, MessageBoxButtons.OK, MessageBoxIcon.Information);
            telling = false;
        }

        /// <summary>The work ended and no page showed it. <c>finished</c> is the line of the
        /// engine, or <c>null</c> when it ended without one.</summary>
        private void EndNotShown(IDictionary<string, object>? finished)
        {
            object? value = null;
            if (finished != null && finished.TryGetValue("ok", out value) && value is bool && (bool)value)
            {
                finished.TryGetValue("target", out value);
                theEnd = Say.Ready(Words.Field(value as IDictionary<string, object>, "kind") == "file");
            }
            else
            {
                // The sentence of the error alone: the engine keeps the password out of it.
                finished?.TryGetValue("error", out value);
                theEnd = Say.NotReady(Words.Field(value as IDictionary<string, object>, "text"));
            }
            TellWithoutPage();
        }

        /// <summary>
        /// The page cannot be shown: a message box says why. Without the runtime of WebView2, it
        /// offers to open the page of Microsoft in the browser: nothing is downloaded by the
        /// program.
        /// </summary>
        private void NoPage(bool noRuntime)
        {
            if (pageGone || IsDisposed)
            {
                return; // it stopped, or the window was closed, while it was starting
            }
            pageGone = true;
            if (noRuntime)
            {
                using (Program.Question question = new Program.Question(Say.Name, Say.NoRuntime(), Say.Close(), Say.OpenThePage()))
                {
                    if (question.ShowDialog(this) == DialogResult.OK)
                    {
                        // The page of Microsoft opens in the browser; the user installs the
                        // runtime there. Nothing is downloaded by the program.
                        Native.OpenInBrowser(Handle, Say.RuntimePage);
                    }
                }
            }
            else
            {
                MessageBox.Show(this, Say.BrokenPart(), Say.Name, MessageBoxButtons.OK, MessageBoxIcon.Information);
            }
            Close(); // this window has nothing to show
        }

        // ---- the engine ------------------------------------------------------------------------------

        private void StartEngine()
        {
            EnginePlan.Missing missing;
            EnginePlan? plan = EnginePlan.Make(folder, replacement, out missing);
            if (plan == null)
            {
                ShowMissing(missing == EnginePlan.Missing.Kit ? "no-kit" : "no-python");
                return;
            }
            EngineLink made = new EngineLink(plan.Executable, Arguments(plan.Arguments), folder, new Native.EngineJob(), ToWindow, Read, Make, OfTheEngine());
            made.onLine += Received;
            made.onGone += delegate (int code) { EngineGone(made, code); };
            link = made;
            try
            {
                starts.Started(clock.Elapsed);
                made.Start();
            }
            catch (Exception)
            {
                link = null;
                ShowMissing("no-start");
                return;
            }
            // What the page asked before is sent now, as it came.
            engineStarted = true;
            string[] asked = waiting.ToArray();
            waiting.Clear();
            foreach (string line in asked)
            {
                made.Send(line);
            }
        }

        /// <summary>The engine ended by itself. Its link is let go, and the page is told: the next
        /// request of the page starts another engine (<c>SentToEngine</c>).</summary>
        private void EngineGone(EngineLink gone, int code)
        {
            starts.Ended(clock.Elapsed);
            if (link == gone)
            {
                link = null;
            }
            gone.Dispose(); // with its job: nothing it started goes on beside the next one
            bool ended = watcher.Ended();
            if (ended)
            {
                KeepAwake(false);
            }
            if (!Deliver(Gone(code)) && ended)
            {
                EndNotShown(null);
            }
        }

        /// <summary>What the engine sees of the environment: the rule is in Core.cs, where the
        /// host test runs it.</summary>
        private static IDictionary<string, string>? OfTheEngine()
        {
#if WITH_FAKE_ENGINE
            return null; // a window under test: the whole of it, with what the test put there
#else
            return EngineEnvironment.Of(
                EngineEnvironment.OfThisProcess(),
                Environment.GetFolderPath(Environment.SpecialFolder.Windows),
                Environment.GetFolderPath(Environment.SpecialFolder.System));
#endif
        }

        /// <summary>The arguments of the engine as one line, each as Windows cuts it back: a path
        /// with a space in it is one argument.</summary>
        internal static string Arguments(string[] arguments)
        {
            StringBuilder made = new StringBuilder();
            foreach (string argument in arguments)
            {
                made.Append(' ').Append(EnginePlan.Quote(argument));
            }
            return made.ToString();
        }

        /// <summary>Work is handed to the thread of the window, in order: the threads of the
        /// engine never touch the page.</summary>
        private void ToWindow(Action work)
        {
            if (IsDisposed || Disposing || !IsHandleCreated)
            {
                return; // a window that is gone is not told
            }
            try
            {
                BeginInvoke(work);
            }
            catch (ObjectDisposedException)
            {
                // closed meanwhile
            }
            catch (InvalidOperationException)
            {
                // the same
            }
        }

        private void Received(string? text, IDictionary<string, object>? line)
        {
            if (text != null && line == null)
            {
                // A line that is not JSON goes to the log as well: it is all there is to see of a
                // problem.
                line = EngineLink.LogEvent(text);
                text = null;
            }
            bool ended = false;
            if (watcher.Received(line))
            {
                KeepAwake(watcher.Working);
                ended = !watcher.Working;
            }
            bool shown = true;
            if (text != null)
            {
                // The line of the engine, as it came: it is JSON, and nothing is executed.
                shown = Post(text);
            }
            else if (line != null)
            {
                shown = Post(Make(line));
            }
            if (ended && !shown)
            {
                EndNotShown(line);
            }
        }

        /// <summary>While the work goes on, the PC does not sleep, and the shutdown of Windows is
        /// told why the window is there.</summary>
        private void KeepAwake(bool working)
        {
            if (working && awake == null)
            {
                awake = new Native.Awake();
                Native.TellShutdownWhy(Handle, Say.Reason());
            }
            else if (!working && awake != null)
            {
                Native.UntellShutdown(Handle);
                awake.Dispose();
                awake = null;
            }
        }

        private static IDictionary<string, object> Gone(int code)
        {
            Dictionary<string, object> line = new Dictionary<string, object>();
            line["event"] = "engine-gone";
            line["code"] = code;
            return line;
        }

        // ---- what the page sends --------------------------------------------------------------------

        private void Message(object? sender, CoreWebView2WebMessageReceivedEventArgs e)
        {
            // Only the page itself may speak to the shell.
            if (IsOurPage(e.Source))
            {
                Sent(e.WebMessageAsJson);
            }
        }

        /// <summary><c>text</c> is the message of the page as JSON. It is read to be routed, and
        /// goes to the engine as it came.</summary>
        private void Sent(string text)
        {
            IDictionary<string, object>? request = Read(text);
            if (request == null)
            {
                return; // not an object: the engine would answer an error for nothing
            }
            string? name = Words.Field(request, "name");
            switch (Words.Field(request, "do"))
            {
                case "shell.pick-image":
                    Answer(request, PickImage());
                    break;
                case "shell.pick-save":
                    Answer(request, PickSave(name ?? "darwin-pi5.img"));
                    break;
                case "shell.open":
                    Open(Words.Field(request, "what"));
                    break;
                default:
                    SentToEngine(text, request);
                    break;
            }
        }

        private void SentToEngine(string text, IDictionary<string, object> request)
        {
            if (stopping || closing)
            {
                return; // the engine was told to end, and the window goes with it: no other starts
            }
            watcher.Sent(request);
            if (!engineStarted)
            {
                waiting.Add(text); // the page is read before the engine is started
                return;
            }
            if (link == null && starts.MayStart)
            {
                StartEngine(); // the one before ended by itself
            }
            if (link == null)
            {
                Refuse(request, "no-engine", "the engine is not here");
            }
            else if (!link.Send(text)) // as it came: the shell does not make the line of the engine again
            {
                // It has just ended, and its last lines are still coming: `engine-gone` follows.
                Refuse(request, "engine-gone", "the engine ended by itself");
            }
        }

        /// <summary>The answer to a request that no engine will see.</summary>
        private void Refuse(IDictionary<string, object> request, string key, string text)
        {
            Dictionary<string, object> error = new Dictionary<string, object>();
            error["key"] = key;
            error["text"] = text;
            error["hint"] = "";
            error["code"] = 1;
            Dictionary<string, object> answer = new Dictionary<string, object>();
            answer["ok"] = false;
            answer["error"] = error;
            Deliver(WithId(request, answer));
        }

        /// <summary>The answer of the shell to a request of its own: <c>null</c> when the panel
        /// was given up.</summary>
        private void Answer(IDictionary<string, object> request, string? path)
        {
            Dictionary<string, object> answer = new Dictionary<string, object>();
            answer["path"] = path!; // null in the page when the panel was given up
            Deliver(WithId(request, answer));
        }

        /// <summary>The number the window gave to its request, with the answer.</summary>
        private static IDictionary<string, object> WithId(IDictionary<string, object> request, Dictionary<string, object> answer)
        {
            if (request.TryGetValue("id", out object? id) && id != null)
            {
                answer["id"] = id;
            }
            return answer;
        }

        /// <summary>A line to the page, as an object: <c>window.shell.receive(object)</c>. The
        /// text is made as JSON, and is never a script. Says whether there was a page.</summary>
        private bool Deliver(IDictionary<string, object> line)
        {
            return Post(Make(line));
        }

        private bool Post(string text)
        {
            CoreWebView2? core = pageGone ? null : view.CoreWebView2;
            if (core == null)
            {
                return false;
            }
            try
            {
                core.PostWebMessageAsJson(text);
                return true;
            }
            catch (InvalidOperationException)
            {
                return false; // the browser has just ended: `Failed` is told in a moment
            }
            catch (COMException)
            {
                return false; // the same
            }
        }

        private IDictionary<string, object>? Read(string text)
        {
            return json.DeserializeObject(text) as IDictionary<string, object>;
        }

        private string Make(IDictionary<string, object> line)
        {
            return json.Serialize(line);
        }

        /// <summary>The panel of Windows for a file to read: its path, or <c>null</c> when it is
        /// given up. It opens on the downloads.</summary>
        private string? PickImage()
        {
            using (OpenFileDialog panel = new OpenFileDialog
            {
                Title = Say.Name,
                Filter = Say.Files(),
                FilterIndex = 1,
                InitialDirectory = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Downloads"),
                Multiselect = false,
                CheckFileExists = true,
            })
            {
                return panel.ShowDialog(this) == DialogResult.OK ? panel.FileName : null;
            }
        }

        /// <summary>The panel of Windows for a file to write, with the name the window gives. It
        /// opens on the folder of the user.</summary>
        private string? PickSave(string name)
        {
            using (SaveFileDialog panel = new SaveFileDialog
            {
                Title = Say.Name,
                FileName = Path.GetFileName(name),
                InitialDirectory = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile),
                OverwritePrompt = true,
            })
            {
                return panel.ShowDialog(this) == DialogResult.OK ? panel.FileName : null;
            }
        }

        /// <summary>The guide of the installer, or the page of its problems, in the browser: the
        /// two addresses are the shell's, not the window's.</summary>
        private void Open(string? what)
        {
            Native.OpenInBrowser(Handle, what == "issues" ? Issues : Guide);
        }

        // ---- the end ----------------------------------------------------------------------------------

        /// <summary>Before the window closes: the question when the work goes on, then the engine
        /// is told to end, and waited for elsewhere than here. The window stays, and answers,
        /// meanwhile.</summary>
        private void BeforeClose(object? sender, FormClosingEventArgs e)
        {
            if (closing)
            {
                return; // the engine is gone: the window goes
            }
            if (e.CloseReason == CloseReason.WindowsShutDown)
            {
                // Windows asks every window before it ends the session, and shows no question of
                // theirs. While the work goes on the answer is no, and Windows shows the reason it
                // was given. Else it is yes: the engine ends with its job, at WM_ENDSESSION.
                e.Cancel = watcher.Working;
                return;
            }
            if (telling)
            {
                e.Cancel = true; // a box is open over the window: it is answered first
                return;
            }
            if (watcher.Working && !stopping)
            {
                telling = true;
                DialogResult answer = AskToStop();
                telling = false;
                if (closing)
                {
                    return; // the session of Windows ended meanwhile
                }
                if (answer != DialogResult.OK || theEnd != null)
                {
                    e.Cancel = true;
                    ToWindow(TellWithoutPage); // what came while the question was there
                    return;
                }
            }
            stopping = true;
            EngineLink? engine = link;
            if (engine == null || !engine.IsRunning)
            {
                return; // nothing is waited for
            }
            e.Cancel = true;
            engine.StopAndQuit(watcher.Working ? WaitWhileWorking : WaitIdle, delegate
            {
                closing = true;
                Close();
            });
        }

        /// <summary>The question before the end. Cancel is the default button, and Escape is
        /// Cancel: only the other button stops the work.</summary>
        private DialogResult AskToStop()
        {
            using (Program.Question question = new Program.Question(words.Text("quit.title"), words.Text("quit.body"), words.Text("nav.cancel"), words.Text("quit.stop")))
            {
                return question.ShowDialog(this);
            }
        }

        protected override void OnFormClosed(FormClosedEventArgs e)
        {
            KeepAwake(false);
            link?.Dispose(); // the job of the engine is closed: all that is in it ends
            base.OnFormClosed(e);
        }

        /// <summary>Another start of the program asks the window to come in front; the end of the
        /// session of Windows is told to the engine at once.</summary>
        protected override void WndProc(ref Message m)
        {
            if (m.Msg != 0 && m.Msg == show && m.LParam == Native.ShowMagic)
            {
                if (WindowState == FormWindowState.Minimized)
                {
                    WindowState = FormWindowState.Normal;
                }
                Activate();
                return;
            }
            if (m.Msg == WmEndSession && m.WParam != IntPtr.Zero)
            {
                // Windows is ending its session whatever the window said: nothing is waited for,
                // and the job of the engine ends with its handle.
                closing = true;
                link?.Dispose();
                link = null;
            }
            base.WndProc(ref m);
        }
    }
}
