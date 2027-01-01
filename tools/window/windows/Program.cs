// Program.cs: the application: one window. Its start looks for the libraries in the folder of the
// system alone, then for the parts of the application beside the program (opened from inside the
// ZIP, Windows extracts the program alone), then sees that no other window is open. Until all
// that is found, nothing of WebView2 is touched: it could not be loaded, and the message that
// says why would never be shown.
// SPDX-License-Identifier: MIT
#nullable enable
using System;
using System.Drawing;
using System.IO;
using System.Windows.Forms;

namespace DarwinPi5.Installer
{
    internal static class Program
    {
        /// <summary>What is needed beside the program for the window to be shown at all.</summary>
        public static readonly string[] Parts = { Path.Combine("app", "lib"), Path.Combine("app", "ui") };

        /// <summary>The name of the mutex and of the message: one window at a time, in a session.</summary>
        public const string One = "darwin-pi5 Installer";

        /// <returns>0 when all went well, 2 when a part of the application is not there.</returns>
        [STAThread]
        private static int Main()
        {
            try
            {
                return Run();
            }
            catch (Exception error)
            {
                // Never an end without a word. The kind of the error alone: its text might hold
                // a line of the window.
                MessageBox.Show(Say.BrokenPart() + "\n\n(" + error.GetType().Name + ")", Say.Name, MessageBoxButtons.OK, MessageBoxIcon.Error);
                return 1;
            }
        }

        private static int Run()
        {
            Native.LookForLibrariesInSystem();
            EngineEnvironment.ForgetWebView2();
            string folder = AppDomain.CurrentDomain.BaseDirectory;
            if (!Layout(folder))
            {
                MessageBox.Show(Say.ExtractAll(), Say.Name, MessageBoxButtons.OK, MessageBoxIcon.Information);
                return 2;
            }
            using (Native.NamedMutex one = new Native.NamedMutex(One))
            {
                if (one.ThereAlready)
                {
                    // Another window is open: it is asked to come in front, and this start ends.
                    Native.AskToShow(Native.Message(One));
                    return 0;
                }
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Show(folder);
            }
            return 0;
        }

        /// <summary>The window itself. Apart from <c>Main</c>, and never inlined there: the
        /// compiler loads the types a method names when it compiles that method, and the window
        /// has a WebView2 in it.</summary>
        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static void Show(string folder)
        {
            string? replacement = null;
#if WITH_FAKE_ENGINE
            // Only in a build made for a window under test: the variable that replaces the engine.
            // The program runs as administrator: never in a build that is given to a user.
            replacement = Environment.GetEnvironmentVariable("DTV_INSTALLER_ENGINE");
#endif
            Application.Run(new MainWindow(folder, replacement, Native.Message(One)));
        }

        /// <summary>
        /// Whether what the window needs to be shown at all is beside the program: the libraries
        /// of WebView2 and the page. The kit and the Python are not looked for here: the page
        /// itself says when they are not there.
        /// </summary>
        internal static bool Layout(string folder)
        {
            foreach (string part in Parts)
            {
                if (!Directory.Exists(Path.Combine(folder, part)))
                {
                    return false;
                }
            }
            return true;
        }

        /// <summary>
        /// A question with two answers, of the shell's own: a title, a text, a button that goes
        /// on and a button that stops. The one that stops is the default: Enter and Escape are
        /// both "no", and only the other button answers <c>OK</c>. The sizes are made for the dpi
        /// of the screen, as those of the window, and the height is that of the text.
        /// </summary>
        internal sealed class Question : Form
        {
            public Question(string title, string text, string no, string yes)
            {
                Text = title;
                AutoScaleMode = AutoScaleMode.None; // each size below is scaled as it is given
                FormBorderStyle = FormBorderStyle.FixedDialog;
                MinimizeBox = false;
                MaximizeBox = false;
                ShowInTaskbar = false;
                StartPosition = FormStartPosition.CenterParent;
                Label words = new Label
                {
                    Text = text,
                    AutoSize = true, // as high as the text is, once cut at this width
                    MaximumSize = new Size(Scaled(420), 0),
                    Margin = new Padding(Scaled(12), Scaled(12), Scaled(12), Scaled(8)),
                };
                // Enter is for the button that has the focus, and the first in the order has it.
                Button stop = new Button { Text = no, DialogResult = DialogResult.Cancel, TabIndex = 0 };
                Button go = new Button { Text = yes, DialogResult = DialogResult.OK, TabIndex = 1 };
                FlowLayoutPanel buttons = new FlowLayoutPanel
                {
                    FlowDirection = FlowDirection.RightToLeft,
                    Anchor = AnchorStyles.Right,
                    AutoSize = true,
                    AutoSizeMode = AutoSizeMode.GrowAndShrink,
                    Margin = new Padding(Scaled(8), Scaled(4), Scaled(8), Scaled(8)),
                    WrapContents = false,
                };
                foreach (Button button in new[] { go, stop })
                {
                    button.AutoSize = true;
                    button.MinimumSize = new Size(Scaled(80), Scaled(26));
                    buttons.Controls.Add(button);
                }
                TableLayoutPanel all = new TableLayoutPanel
                {
                    ColumnCount = 1,
                    AutoSize = true,
                    AutoSizeMode = AutoSizeMode.GrowAndShrink,
                };
                all.Controls.Add(words, 0, 0);
                all.Controls.Add(buttons, 0, 1);
                Controls.Add(all);
                AcceptButton = stop;
                CancelButton = stop;
                ClientSize = all.GetPreferredSize(Size.Empty);
            }

            /// <summary>A size at 96 dpi, as the screen shows it.</summary>
            private int Scaled(int of96)
            {
                return of96 * DeviceDpi / 96;
            }
        }
    }
}
