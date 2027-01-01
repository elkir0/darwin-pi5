// Words.cs: the sentences of the shell that are in the code, French and English, chosen by the
// language Windows gave this user. They are here, and not in ui/words: they are shown when the
// window itself cannot be (a part of the application is missing, or the part of Windows that
// shows a page is not there), and the words of the window are read from that very folder.
// SPDX-License-Identifier: MIT
#nullable enable
using System.Globalization;

namespace DarwinPi5.Installer
{
    internal static class Say
    {
        /// <summary>The name of the program, as the window and its boxes are titled.</summary>
        public const string Name = "darwin-pi5 Installer";

        /// <summary>French for a user Windows speaks French to, else English.</summary>
        public static bool French()
        {
            return Words.LanguageOf(CultureInfo.CurrentUICulture) == "fr";
        }

        public static string Pick(string french, string english)
        {
            return French() ? french : english;
        }

        // ---- a part of the application is missing -----------------------------------------------

        /// <summary>Started from inside the ZIP (Windows then extracts the program alone), or a
        /// part of the folder is not there.</summary>
        public static string ExtractAll()
        {
            return Pick(
                "Ce programme n’a pas été lancé depuis son dossier, ou une de ses parties manque.\n\n"
                    + "Faites un clic droit sur le fichier ZIP, choisissez « Tout extraire », puis ouvrez "
                    + "« darwin-pi5 Installer » dans le nouveau dossier.",
                "This program was not started from its folder, or a part of it is missing.\n\n"
                    + "Right-click the ZIP file, choose Extract All, then open \"darwin-pi5 Installer\" "
                    + "in the new folder.");
        }

        /// <summary>The part that shows the page could not be loaded: the same cure.</summary>
        public static string BrokenPart()
        {
            return Pick(
                "La partie de ce programme qui affiche sa fenêtre n’a pas pu être chargée.\n\n"
                    + "Faites un clic droit sur le fichier ZIP, choisissez « Tout extraire », puis ouvrez "
                    + "« darwin-pi5 Installer » dans le nouveau dossier.",
                "The part of this program that shows its window could not be loaded.\n\n"
                    + "Right-click the ZIP file, choose Extract All, then open \"darwin-pi5 Installer\" "
                    + "in the new folder.");
        }

        // ---- the part of Windows that shows a page --------------------------------------------------

        /// <summary>Microsoft's page of the runtime. Nothing is downloaded by the program: the
        /// page is opened in the browser, and the user does the rest.</summary>
        public const string RuntimePage = "https://developer.microsoft.com/microsoft-edge/webview2/";

        /// <summary>WebView2, which shows the window, is not on this PC.</summary>
        public static string NoRuntime()
        {
            return Pick(
                "Ce programme a besoin de « Microsoft Edge WebView2 » pour afficher sa fenêtre, et il "
                    + "n’est pas sur ce PC. Windows 11 l’a ; sur Windows 10, il vient avec Microsoft Edge.\n\n"
                    + "Rien n’est téléchargé ici. « Ouvrir la page de Microsoft » ouvre cette page dans "
                    + "votre navigateur : installez-y « WebView2 Runtime », puis rouvrez ce programme.",
                "This program needs \"Microsoft Edge WebView2\" to show its window, and it is not on this "
                    + "PC. Windows 11 has it; on Windows 10 it comes with Microsoft Edge.\n\n"
                    + "Nothing is downloaded here. \"Open Microsoft's page\" opens that page in your "
                    + "browser: install the \"WebView2 Runtime\" there, then open this program again.");
        }

        public static string OpenThePage()
        {
            return Pick("Ouvrir la page de Microsoft", "Open Microsoft's page");
        }

        public static string Close()
        {
            return Pick("Fermer", "Close");
        }

        // ---- the page is gone while the window is open ---------------------------------------------

        /// <summary>What shows the page stopped, and nothing goes on: the window closes after.</summary>
        public static string PageGone()
        {
            return Pick(
                "La partie de Windows qui affiche cette fenêtre s’est arrêtée.\n\n"
                    + "La fenêtre va se fermer. Ouvrez de nouveau ce programme.",
                "The part of Windows that shows this window has stopped.\n\n"
                    + "The window will close. Open this program again.");
        }

        /// <summary>The same while the work goes on: the window stays, blank.</summary>
        public static string PageGoneAtWork()
        {
            return Pick(
                "La partie de Windows qui affiche cette fenêtre s’est arrêtée, mais l’installation "
                    + "continue.\n\n"
                    + "Laissez le disque branché, et ne fermez pas la fenêtre, même vide : un message "
                    + "vous dira quand ce sera fini.",
                "The part of Windows that shows this window has stopped, but the installation goes on.\n\n"
                    + "Leave the drive plugged in, and do not close the window, even blank: a message "
                    + "will tell you when it is finished.");
        }

        /// <summary>The end of the work, all well. <c>file</c>: a file was made, not a drive.</summary>
        public static string Ready(bool file)
        {
            return file
                ? Pick("L’installation est terminée : le fichier est prêt.", "The installation is finished: the file is ready.")
                : Pick("L’installation est terminée : le disque est prêt.", "The installation is finished: the drive is ready.");
        }

        /// <summary>The work ended before its end. <c>why</c> is the engine's sentence, if any.</summary>
        public static string NotReady(string? why)
        {
            string words = Pick(
                "L’installation n’est pas allée jusqu’au bout : le disque n’est pas prêt.\n\n"
                    + "Ouvrez de nouveau ce programme pour recommencer.",
                "The installation did not go to its end: the drive is not ready.\n\n"
                    + "Open this program again to start over.");
            if (string.IsNullOrEmpty(why))
            {
                return words;
            }
            // A box does not scroll: a long one is cut.
            return words + "\n\n(" + (why!.Length > 400 ? why.Substring(0, 400) + "…" : why) + ")";
        }

        // ---- the panels of Windows ---------------------------------------------------------------------

        /// <summary>The filter of the panel for a file to read: an IPSW, then anything.</summary>
        public static string Files()
        {
            return Pick("IPSW (*.ipsw)|*.ipsw|Tous les fichiers (*.*)|*.*", "IPSW (*.ipsw)|*.ipsw|All files (*.*)|*.*");
        }

        // ---- the reason the shutdown of Windows is told ------------------------------------------------

        /// <summary>Shown by Windows when it is shut down while the work goes on.</summary>
        public static string Reason()
        {
            return Pick("L’installateur fabrique un disque", "The installer makes a disk");
        }
    }
}
