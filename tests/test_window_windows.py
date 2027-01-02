"""The shell of the installer's window on Windows (tools/window/windows), without Windows: its core
and its link to the engine run on a child of their own by a host test, what can only be read is
read (the manifest, the configuration, the addresses, the icon), and the whole of it is compiled
for .NET Framework when the packages are there. The Python for Windows that scripts/app-python.py
takes from its archive is checked by the names of its files.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import getpass
import importlib.util
import os
import re
import shutil
import struct
import subprocess
import sys
import xml.etree.ElementTree as ElementTree
import zipfile
from pathlib import Path
from types import ModuleType

import pytest

ROOT = Path(__file__).resolve().parents[1]
WINDOW = ROOT / "tools" / "window"
WINDOWS = WINDOW / "windows"
UI = WINDOW / "ui"
PACKAGES = ROOT / "build" / "nuget"
COMMON_ACCOUNTS = {"root", "runner", "admin", "user", "build", "builder", "ci", "nobody"}
HOST_TEST = ROOT / "tests" / "WindowHost.cs"
CORE = WINDOWS / "Core.cs"
LINK = WINDOWS / "EngineLink.cs"

DOTNET_ENVIRONMENT = {
    **os.environ,
    "DOTNET_CLI_TELEMETRY_OPTOUT": "1",
    "DOTNET_NOLOGO": "1",
    "DOTNET_SKIP_FIRST_TIME_EXPERIENCE": "1",
    "DOTNET_CLI_UI_LANGUAGE": "en",
}

HOST_PROJECT = """\
<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>{framework}</TargetFramework>
    <LangVersion>latest</LangVersion>
    <Nullable>disable</Nullable>
    <AssemblyName>WindowHost</AssemblyName>
    <Deterministic>true</Deterministic>
    <TreatWarningsAsErrors>true</TreatWarningsAsErrors>
    <EnableDefaultCompileItems>false</EnableDefaultCompileItems>
    <ImplicitUsings>disable</ImplicitUsings>
    <InvariantGlobalization>false</InvariantGlobalization>
    <GenerateAssemblyInfo>false</GenerateAssemblyInfo>
    <SatelliteResourceLanguages>en</SatelliteResourceLanguages>
  </PropertyGroup>
  <ItemGroup>
    <Compile Include="{core}" />
    <Compile Include="{link}" />
    <Compile Include="{test}" />
  </ItemGroup>
</Project>
"""


def personal_names() -> list[str]:
    """The name of the account and the paths of who runs the test: none must be in a file."""
    home = str(Path.home())
    account = getpass.getuser()
    names = [home, account] if account not in COMMON_ACCOUNTS else [home]
    return [name for name in names if len(name) > 2]


def dotnet() -> str | None:
    return shutil.which("dotnet")


def run(
    command: list[str], env: dict[str, str] | None = None, timeout: int = 600
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command, capture_output=True, text=True, timeout=timeout, check=False, env=env
    )


def frameworks() -> str:
    """The framework of the .NET that is installed, for the host test: the newest it has."""
    listed = run(["dotnet", "--list-sdks"], env=DOTNET_ENVIRONMENT)
    versions = [line.split()[0] for line in listed.stdout.splitlines() if line.strip()]
    assert versions, f"dotnet lists no SDK:\n{listed.stderr}"
    newest = max(int(version.split(".")[0]) for version in versions)
    return f"net{newest}.0"


# ---- the core and the link, on a child ----------------------------------------------------------


@pytest.fixture(scope="module")
def host_binary(tmp_path_factory: pytest.TempPathFactory) -> Path | None:
    """The host test compiled for the installed .NET, with Core.cs and EngineLink.cs alone."""
    if dotnet() is None:
        pytest.skip("dotnet is not here")
    folder = tmp_path_factory.mktemp("window-host")
    home = folder / "home"
    home.mkdir()
    (home / "empty").mkdir()
    project = folder / "WindowHost.csproj"
    project.write_text(
        HOST_PROJECT.format(framework=frameworks(), core=CORE, link=LINK, test=HOST_TEST),
        encoding="utf-8",
    )
    done = run(
        ["dotnet", "build", str(project), "-c", "Release", "-o", str(folder / "out")],
        env={**DOTNET_ENVIRONMENT, "DOTNET_CLI_HOME": str(home)},
    )
    assert done.returncode == 0, done.stdout + done.stderr
    warnings = [line for line in (done.stdout + done.stderr).splitlines() if "warning" in line]
    assert warnings == [], f"the compiler said:\n{warnings}"
    # the library, which `dotnet` starts: the program beside it looks for .NET in one folder alone
    binary = folder / "out" / "WindowHost.dll"
    assert binary.is_file(), sorted(path.name for path in (folder / "out").iterdir())
    return binary


def test_the_core_and_the_link_on_the_host(host_binary: Path | None) -> None:
    """The lines of the engine cut whole, the watcher, the plan, the quoting of the arguments, the
    words, and the link itself on a Python that answers like an engine: its end told once, after
    its last line, even when a child holds the pipe or the engine ignores `stop`."""
    if host_binary is None:
        pytest.skip("dotnet is not here")
    done = run(["dotnet", str(host_binary), str(UI)], env=DOTNET_ENVIRONMENT, timeout=180)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "window_host: all tests passed" in done.stdout
    # the words were read and the link was run on a child: neither was passed over
    assert "was not run" not in done.stdout and "were not read" not in done.stdout, done.stdout


# ---- what is read ------------------------------------------------------------------------------


def text(name: str) -> str:
    return (WINDOWS / name).read_text(encoding="utf-8")


def test_every_file_says_its_licence() -> None:
    for path in sorted(WINDOWS.iterdir()):
        # read-me.txt is read by a person who has the ZIP: it says its licence in a sentence
        if path.suffix in {".cs", ".csproj", ".config", ".manifest"}:
            head = path.read_text(encoding="utf-8").splitlines()[:12]
            assert any("SPDX-License-Identifier: MIT" in line for line in head), path.name


def test_the_manifest() -> None:
    manifest = text("app.manifest")
    assert 'level="requireAdministrator"' in manifest
    # Windows 10, which says Windows 11 too
    assert "{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}" in manifest
    assert "PerMonitorV2" in manifest
    assert 'name="Microsoft.Windows.Common-Controls"' in manifest
    assert "<longPathAware" in manifest and ">true<" in manifest.split("<longPathAware")[1][:80]
    ElementTree.fromstring(manifest)  # well formed


def test_the_configuration() -> None:
    config = ElementTree.fromstring(text("App.config"))
    found = {element.tag.split("}")[-1]: element for element in config.iter()}
    assert found["loadFromRemoteSources"].get("enabled") == "true"
    assert found["probing"].get("privatePath") == "app\\lib"
    assert found["supportedRuntime"].get("sku") == ".NETFramework,Version=v4.8"


def test_the_project() -> None:
    project = ElementTree.fromstring(text("DarwinPi5Installer.csproj"))
    values = {element.tag: element.get("Include", element.text) for element in project.iter()}
    assert values["TargetFramework"] == "net48"
    assert values["PlatformTarget"] == "x64"
    assert values["OutputType"] == "WinExe"
    assert values["AssemblyName"] == "darwin-pi5 Installer"
    assert values["ApplicationManifest"] == "app.manifest"
    assert values["Deterministic"] == "true"
    assert values["DebugType"] == "none"
    assert values["PathMap"] == "$(MSBuildProjectDirectory)=."
    # the reference assemblies are given directly: the wrapper package is not asked for
    assert values["AutomaticallyUseReferenceAssemblyPackages"] == "false"
    assert values["NoStdLib"] == "true"
    packages = [element.get("Include") for element in project.iter("PackageReference")]
    assert packages == ["Microsoft.Web.WebView2"]
    sources = sorted(element.get("Include") for element in project.iter("Compile"))
    assert sources == sorted(path.name for path in WINDOWS.glob("*.cs"))


def test_nuget_has_one_source_and_no_internet() -> None:
    config = text("nuget.config")
    root = ElementTree.fromstring(config)
    sources = root.find("packageSources")
    assert sources is not None
    assert [child.tag for child in sources] == ["clear", "add"]
    assert sources[1].get("value") == "%DARWIN_PI5_PACKAGES%"
    assert "http" not in config and "nuget.org" not in config
    assert str(Path.home()) not in config


def test_the_variable_of_the_fake_engine_is_only_in_a_build_for_a_test() -> None:
    """`DTV_INSTALLER_ENGINE` is read between `#if WITH_FAKE_ENGINE` and `#endif`, and nowhere
    else: the program runs as administrator."""
    name = "DTV_INSTALLER_ENGINE"
    sources = sorted(WINDOWS.glob("*.cs"))
    assert sources
    for path in sources:
        inside = False
        depth = 0
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
            stripped = line.strip()
            if stripped.startswith("#if"):
                depth += 1
                if "WITH_FAKE_ENGINE" in stripped:
                    inside = True
            elif stripped.startswith("#endif") and depth:
                depth -= 1
                inside = depth > 0
            if name in line:
                assert inside, f"{path.name}:{number}: {name} outside #if WITH_FAKE_ENGINE"
                assert not stripped.startswith("//"), f"{path.name}:{number}: said in a comment"
    # the build gives the constant only for --test
    script = (ROOT / "scripts" / "build-installer-exe.sh").read_text(encoding="utf-8")
    assert "DefineConstants=WITH_FAKE_ENGINE" in script
    assert script.index("DefineConstants=WITH_FAKE_ENGINE") > script.index("test=1")


def test_the_engine_is_given_an_environment_of_our_own() -> None:
    """The rule is EngineEnvironment, in Core.cs, which the host test runs. Here: the window uses
    it, but in a build for a test; the folders are asked of Windows, never read in a variable; and
    what WebView2 obeys is taken away before the window is made."""
    window = text("MainWindow.cs")
    chosen = re.search(
        r"#if WITH_FAKE_ENGINE\n\s*return null;[^\n]*\n#else\n(.*?)#endif", window, re.S
    )
    assert chosen, "the environment of the engine is not chosen by the kind of build"
    assert "return EngineEnvironment.Of(" in chosen.group(1)
    assert "Environment.GetFolderPath(Environment.SpecialFolder.Windows)" in chosen.group(1)
    assert "Environment.GetFolderPath(Environment.SpecialFolder.System)" in chosen.group(1)
    assert "ToWindow, Read, Make, OfTheEngine());" in window
    program = text("Program.cs")
    assert program.index("EngineEnvironment.ForgetWebView2();") < program.index("Show(folder);")


def test_the_end_of_the_session_is_asked_no_question() -> None:
    """`WindowsShutDown` is answered before anything that opens a box, by whether work goes on."""
    window = text("MainWindow.cs")
    body = re.search(r"private void BeforeClose\(.*?\n        \{(.*?)\n        \}", window, re.S)
    assert body, "the handler of the closing is not found"
    asked = re.search(
        r"if \(e\.CloseReason == CloseReason\.WindowsShutDown\)\s*\{(.*?)\n            \}",
        body.group(1),
        re.S,
    )
    assert asked, "the end of the session is not told from the other ends"
    assert "e.Cancel = watcher.Working;" in asked.group(1) and "return;" in asked.group(1)
    for later in ("AskToStop()", "StopAndQuit("):
        assert asked.end() < body.group(1).index(later), later


def test_the_addresses_are_those_of_the_mac() -> None:
    mac = (WINDOW / "mac" / "Panels.swift").read_text(encoding="utf-8")
    windows = text("MainWindow.cs")
    for name in ("guide", "issues"):
        found = re.search(rf'static let {name} = URL\(string: "([^"]+)"\)', mac)
        assert found, f"Panels.swift does not give the address of {name}"
        address = found.group(1)
        assert f'"{address}"' in windows, f"the shell of Windows has not the address of {name}"
    # the page never gives an address: the shell knows the two, the page of the window is its
    # own host, and no other address is in the window
    assert set(re.findall(r'"(https?://[^"]+)"', windows)) == {
        "https://github.com/elkir0/darwin-pi5/blob/main/docs/install.md",
        "https://github.com/elkir0/darwin-pi5/issues",
    }
    # ...nor in the rest of the shell: the host of the page is the one address that is built
    others = " ".join(text(name) for name in ("Core.cs", "Program.cs", "EngineLink.cs", "Words.cs"))
    assert set(re.findall(r'"(https?://[^"]+)"', others)) == {
        "https://developer.microsoft.com/microsoft-edge/webview2/"
    }
    assert 'public const string Host = "installer.invalid";' in text("Core.cs")
    assert "public const string Host = PageRule.Host;" in windows
    assert windows.count("Navigate(") <= 3, "a navigation is written somewhere else"


def test_what_the_page_may_not_do() -> None:
    window = text("MainWindow.cs")
    for setting in (
        "settings.AreDevToolsEnabled = false",
        "settings.AreBrowserAcceleratorKeysEnabled = false",
        "settings.IsPasswordAutosaveEnabled = false",
        "settings.IsGeneralAutofillEnabled = false",
        "settings.IsStatusBarEnabled = false",
        "settings.AreDefaultScriptDialogsEnabled = false",
        "settings.AreHostObjectsAllowed = false",
        "settings.IsZoomControlEnabled = true",
    ):
        assert setting in window, setting
    # the three ways out of the page are closed
    assert "e.Handled = true" in window  # a new window
    assert "e.Cancel = true" in window  # a download
    assert "e.State = CoreWebView2PermissionState.Deny" in window
    # the folder of the window is not read from anywhere else
    assert "CoreWebView2HostResourceAccessKind.DenyCors" in window
    # the line of the engine is posted as JSON, never run: no script is built with a line in it
    assert "ExecuteScript" not in window
    listening = re.search(r"Listening =\s*((?:\"[^\"]*\"\s*\+?\s*)+);", window)
    assert listening, "the script of the bridge is not found"
    script = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', listening.group(1)))
    assert "window.shell.system = 'windows'" in script
    assert "window.chrome.webview.postMessage(object)" in script
    assert "window.shell.receive(event.data)" in script


def test_what_goes_to_the_engine_is_written_as_bytes() -> None:
    """On .NET Framework the writer of `Process.StandardInput` begins with a mark of its own and
    uses the code page of the console. The host test runs on another .NET, where it would not be
    seen: so the source is read. The bytes are UTF-8, written to the stream itself, a line at a
    time, and never through that writer."""
    link = text("EngineLink.cs")
    assert 'new UTF8Encoding(false, false).GetBytes(line + "\\n")' in link
    assert "process.StandardInput.BaseStream.Write(bytes, 0, bytes.Length);" in link
    assert "process.StandardInput.BaseStream.Close();" in link
    for forbidden in (
        "StandardInput.Write(",
        "StandardInput.WriteLine(",
        "StandardInput.Encoding",
        "Encoding.Default",
        "Encoding.ASCII",
        "StandardOutputEncoding",
        "OutputEncoding",
    ):
        assert forbidden not in link, forbidden
    # the bytes of a request are not kept once they are written: one carries a password
    assert "Array.Clear(bytes, 0, bytes.Length);" in link


def test_the_window_and_its_page_are_as_asked() -> None:
    """The sizes of the window, its waits, and each of the doors of the browser closed by its own
    handler: read in the source, for what cannot be run here."""
    window = text("MainWindow.cs")
    # 900 x 640 of page at 96 dpi, 760 x 560 at least, scaled by the dpi of the screen
    for constant, value in (
        ("PageWidth", "900"),
        ("PageHeight", "640"),
        ("LeastWidth", "760"),
        ("LeastHeight", "560"),
    ):
        assert f"public const int {constant} = {value};" in window, constant
    assert "ClientSize = Scaled(PageWidth, PageHeight);" in window
    assert "MinimumSize = Scaled(LeastWidth, LeastHeight);" in window
    assert "AutoScaleMode = AutoScaleMode.Dpi;" in window
    # Windows Forms knows the dpi only with these two; the manifest is not enough. Seen on a real
    # Windows at 150 %: a window of 900 pixels, for a page that wants 1350
    assert '<add key="DpiAwareness" value="PerMonitorV2" />' in text("App.config")
    assert "GenerateTargetFrameworkAttribute" not in text("DarwinPi5Installer.csproj")
    # the wait for the engine: 10 s while the work goes on, 3 s when nothing does
    assert "public const int WaitWhileWorking = 10;" in window
    assert "public const int WaitIdle = 3;" in window
    assert "engine.StopAndQuit(watcher.Working ? WaitWhileWorking : WaitIdle, delegate" in window
    # each door is closed by the handler of its own event
    doors = {
        "core.NewWindowRequested": "e.Handled = true;",
        "core.DownloadStarting": "e.Cancel = true;",
        "core.FrameNavigationStarting": "e.Cancel = true;",
        "core.PermissionRequested": "e.State = CoreWebView2PermissionState.Deny;",
    }
    for opened, shut in doors.items():
        handler = re.search(re.escape(opened) + r" \+= delegate .*?\{(.*?)\};", window, re.S)
        assert handler, f"no handler for {opened}"
        assert shut in handler.group(1), f"{opened}: {shut} is not in its handler"
    navigation = re.search(r"core\.NavigationStarting \+= delegate .*?\{(.*?)\};", window, re.S)
    assert "e.Cancel = !Allowed(e.Uri);" in navigation.group(1)
    # only the page itself may speak to the shell
    message = re.search(r"core\.WebMessageReceived \+= (\w+);", window)
    assert message and message.group(1) == "Message"
    body = re.search(r"private void Message\(.*?\n        \{(.*?)\n        \}", window, re.S)
    assert body, "the handler of the messages of the page is not found"
    inside = body.group(1)
    assert "if (IsOurPage(e.Source))" in inside and "Sent(e.WebMessageAsJson);" in inside
    # the page of the missing parts is told the system, the language and why
    assert '"?why=" + why + "&lang=" + words.Language + "&system=windows"' in window
    # the loader of WebView2 by its full path, and the folder of its user data where it is asked
    assert (
        "CoreWebView2Environment.SetLoaderDllFolderPath("
        'Path.GetFullPath(Path.Combine(folder, "app", "lib")));'
    ) in window
    assert (
        "Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "
        'Say.Name, "WebView2"),'
    ) in window
    assert "core.Navigate(Page);" in window
    # the rule itself is PageRule, in Core.cs: the host test runs it on real addresses
    core = text("Core.cs")
    assert "public static class PageRule" in core
    assert 'public const string Host = "installer.invalid";' in core
    assert 'Address = "https://" + Host + "/index.html"' in core
    assert 'Missing = "https://" + Host + "/missing.html"' in core
    for name in ("Allowed", "IsOurPage"):
        forwarder = (
            f"private static bool {name}(string? uri)\n"
            + "        {\n"
            + f"            return PageRule.{name}(uri);"
        )
        assert forwarder in window, f"{name} is not the rule of PageRule"


def test_no_password_is_written() -> None:
    """Nothing of the shell writes a file, a log or the text of an exception with what it was
    given: the lines carry the password of the account."""
    for name in ("EngineLink.cs", "MainWindow.cs", "Core.cs", "Program.cs", "Native.cs"):
        source = text(name)
        for forbidden in (
            "File.WriteAllText",
            "File.AppendAllText",
            "File.WriteAllTextAsync",
            "StreamWriter(",
            "Debug.WriteLine",
            "Trace.WriteLine",
            "Console.WriteLine",
            "EventLog",
        ):
            assert forbidden not in source, f"{name}: {forbidden}"
        # an exception is thrown with what is ours, never with a line that came
        for thrown in re.findall(r"throw new (\w+)\(([^;]*)\);", source):
            assert "line" not in thrown[1] and "text" not in thrown[1], f"{name}: {thrown}"


def test_the_icon_has_its_sizes() -> None:
    data = (WINDOWS / "installer.ico").read_bytes()
    reserved, kind, count = struct.unpack_from("<HHH", data)
    assert (reserved, kind) == (0, 1)
    sizes = []
    for at in range(count):
        side, _, colours, _, planes, bits, length, offset = struct.unpack_from(
            "<BBBBHHII", data, 6 + 16 * at
        )
        assert (colours, planes, bits) == (0, 1, 32), "an entry is not a PNG of 32 bits"
        assert offset >= 6 + 16 * count
        picture = data[offset : offset + length]
        assert picture[:8] == b"\x89PNG\r\n\x1a\n"
        width, height, depth, colour, _, _, lace = struct.unpack(">IIBBBBB", picture[16:29])
        assert (width, height) == (side or 256, side or 256)
        assert (depth, colour, lace) == (8, 6, 0)
        sizes.append(width)
    assert sizes == [16, 24, 32, 48, 64, 128, 256]
    # the entries are laid end to end, without a byte too many
    end = 6 + 16 * count
    for at in range(count):
        length, offset = struct.unpack_from("<II", data, 6 + 16 * at + 8)
        assert offset == end
        end += length
    assert end == len(data)


# ---- the whole program, for .NET Framework, when the packages are there ------------------------


def test_the_shell_compiles_whole(tmp_path: Path) -> None:
    """The window itself, compiled for .NET Framework 4.8 and x64 from the two packages: never run
    (it needs Windows). Nothing is downloaded: the folder of the packages is the only source."""
    if dotnet() is None:
        pytest.skip("dotnet is not here")
    needed = [
        PACKAGES / "microsoft.web.webview2.1.0.4443.33.nupkg",
        PACKAGES / "microsoft.netframework.referenceassemblies.net48.1.0.3.nupkg",
    ]
    if not all(path.is_file() for path in needed):
        pytest.skip("build/nuget has not the two packages")
    folder = tmp_path / "shell"
    (folder / "src").mkdir(parents=True)
    for path in WINDOWS.iterdir():
        if path.is_file():
            shutil.copyfile(path, folder / "src" / path.name)
    # the reference assemblies, opened from their package under the folder of the test
    with zipfile.ZipFile(needed[1]) as package:
        for name in package.namelist():
            if name.startswith("build/.NETFramework/") and not name.endswith("/"):
                out = folder / "reference" / name
                out.parent.mkdir(parents=True, exist_ok=True)
                out.write_bytes(package.read(name))
    assert (folder / "reference" / "build" / ".NETFramework" / "v4.8" / "mscorlib.dll").is_file()
    home = tmp_path / "home"
    (home / "empty").mkdir(parents=True)
    env = {
        **DOTNET_ENVIRONMENT,
        "DOTNET_CLI_HOME": str(home),
        "DARWIN_PI5_PACKAGES": str(PACKAGES),
        "NUGET_PACKAGES": str(folder / "packages"),
        "NUGET_HTTP_CACHE_PATH": str(folder / "cache"),
    }
    project = folder / "src" / "DarwinPi5Installer.csproj"
    restored = run(
        ["dotnet", "restore", str(project), "--packages", str(folder / "packages")], env=env
    )
    assert restored.returncode == 0, restored.stdout + restored.stderr
    build = [
        "dotnet",
        "build",
        str(project),
        "--no-restore",
        "-c",
        "Release",
        f"-p:ReferenceAssemblies={folder / 'reference' / 'build'}/",
        "-p:Version=0.0.0-test",
        "-p:FileVersion=0.0.0.1",
        "-o",
    ]
    # the build for a window under test compiles too: other lines of the sources are in it
    tested = run([*build, str(folder / "test"), "-p:DefineConstants=WITH_FAKE_ENGINE"], env=env)
    assert tested.returncode == 0, tested.stdout + tested.stderr
    built = run([*build, str(folder / "out")], env=env)
    assert built.returncode == 0, built.stdout + built.stderr
    # warnings are errors in the project: a diagnostic of a warning would mean one was not
    diagnostics = [
        line
        for line in (built.stdout + built.stderr).splitlines()
        if re.search(r"\b(warning|error)\s+(CS|MSB|NETSDK|NU)\d+", line)
    ]
    assert diagnostics == [], diagnostics
    assert "0 Warning(s)" in built.stdout + built.stderr, built.stdout + built.stderr
    program = folder / "out" / "darwin-pi5 Installer.exe"
    assert program.is_file() and program.stat().st_size > 10000
    assert (folder / "out" / "darwin-pi5 Installer.exe.config").is_file()
    # x64, and no name of who built it, in either encoding: the user strings are UTF-16
    data = program.read_bytes()
    assert struct.unpack_from("<H", data, struct.unpack_from("<I", data, 0x3C)[0] + 4)[0] == 0x8664
    for needle in personal_names():
        for encoding in ("utf-8", "utf-16le"):
            assert needle.encode(encoding) not in data, (
                f"a name or a path of who built it is in the .exe ({encoding})"
            )
    # the manifest is in the program
    assert b"requireAdministrator" in data
    # the icon is in it twice, as it must be: the Win32 icons that Explorer and the bar of the
    # window show (a PNG an entry, seven sizes), and the .ico whole for the title of the window
    icon = (WINDOWS / "installer.ico").read_bytes()
    assert icon in data
    assert data.count(b"\x89PNG\r\n\x1a\n") == 2 * icon.count(b"\x89PNG\r\n\x1a\n") == 14


# ---- scripts/app-python.py for Windows -----------------------------------------------------------


@pytest.fixture(scope="module")
def script() -> ModuleType:
    path = ROOT / "scripts" / "app-python.py"
    spec = importlib.util.spec_from_file_location("app_python_windows", path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module  # its dataclasses look for it there, before Python 3.14
    spec.loader.exec_module(module)
    return module


@pytest.mark.parametrize(
    ("name", "taken"),
    [
        ("python/python.exe", True),
        ("python/pythonw.exe", False),  # a window of its own would be made for the engine
        ("python/python3.dll", True),
        ("python/python313.dll", True),
        ("python/vcruntime140.dll", True),
        ("python/vcruntime140_1.dll", True),
        ("python/LICENSE.txt", False),  # the licences are tools/window/licences
        ("python/libs/python3.lib", False),
        ("python/include/python3.13/Python.h", False),
        ("python/Scripts/.empty", False),
        ("python/DLLs/_ctypes.pyd", True),
        ("python/DLLs/libffi-8.dll", True),
        ("python/DLLs/_hashlib.pyd", True),
        ("python/DLLs/libcrypto-3-x64.dll", True),
        ("python/DLLs/_ssl.pyd", True),
        ("python/DLLs/libssl-3-x64.dll", True),
        ("python/DLLs/_lzma.pyd", True),
        ("python/DLLs/_bz2.pyd", True),
        ("python/DLLs/zlib1.dll", True),
        ("python/DLLs/_tkinter.pyd", False),
        ("python/DLLs/tcl86t.dll", False),
        ("python/DLLs/tk86t.dll", False),
        ("python/DLLs/_sqlite3.pyd", False),
        ("python/DLLs/sqlite3.dll", False),
        ("python/DLLs/_ctypes_test.pyd", False),
        ("python/DLLs/_testcapi.pyd", False),
        ("python/Lib/os.py", True),
        ("python/Lib/ssl.py", True),
        ("python/Lib/hashlib.py", True),
        ("python/Lib/lzma.py", True),
        ("python/Lib/bz2.py", True),
        ("python/Lib/zlib.py", True),
        ("python/Lib/ctypes/__init__.py", True),
        ("python/Lib/json/__init__.py", True),
        ("python/Lib/winreg.py", True),  # were it there, it would go in
        ("python/Lib/site-packages/pip/__init__.py", False),
        ("python/Lib/test/test_os.py", False),
        ("python/Lib/tkinter/__init__.py", False),
        ("python/Lib/idlelib/__init__.py", False),
        ("python/Lib/venv/__init__.py", False),
        ("python/Lib/ensurepip/__init__.py", False),
        ("python/Lib/turtledemo/__init__.py", False),
        ("python/Lib/turtle.py", False),
        ("python/Lib/pydoc_data/__init__.py", False),
        ("python/Lib/__pycache__/os.cpython-313.pyc", False),  # -B: nothing is written
        ("python/Lib/json/__pycache__/__init__.cpython-313.pyc", False),
        ("python/tcl/tcl8.6/init.tcl", False),
        ("python/Lib", False),  # the folder itself
        ("python/DLLs", False),
        ("", False),
        ("python/", False),
    ],
)
def test_what_goes_in_the_python_for_windows(script: ModuleType, name: str, taken: bool) -> None:
    assert script.wanted(name, script.WINDOWS) is taken


def test_the_rules_of_the_mac_are_not_moved(script: ModuleType) -> None:
    """A file of the Mac is not taken for Windows, and one of Windows not for the Mac."""
    for name in ("python/bin/python3.13", "python/lib/python3.13/json/__init__.py"):
        assert script.wanted(name, script.MAC)
        assert not script.wanted(name, script.WINDOWS)
    for name in ("python/python.exe", "python/Lib/json/__init__.py", "python/DLLs/_ctypes.pyd"):
        assert script.wanted(name, script.WINDOWS)
        assert not script.wanted(name, script.MAC)


def test_what_the_python_for_windows_needs_is_named(script: ModuleType, tmp_path: Path) -> None:
    """The archive is not run (it runs on Windows alone): what the kit imports is proved by the
    names of the files."""
    for module in ("winreg", "ctypes", "hashlib", "ssl", "lzma", "bz2", "zlib"):
        assert module in script.WINDOWS_NEEDS, module
    # nothing is there: all is said
    absent = script.missing_on_windows(tmp_path)
    assert len(absent) == sum(len(files) for files in script.WINDOWS_NEEDS.values()) + 1
    # every file is put: nothing is said any more
    for files in script.WINDOWS_NEEDS.values():
        for name in files:
            (tmp_path / name).parent.mkdir(parents=True, exist_ok=True)
            (tmp_path / name).write_bytes(b"")
    (tmp_path / "vcruntime140.dll").write_bytes(b"")
    assert script.missing_on_windows(tmp_path) == []
    # and every file it needs is one the rules take
    for files in script.WINDOWS_NEEDS.values():
        for name in files:
            assert script.wanted(f"python/{name}", script.WINDOWS), name


def test_the_licences_of_windows(script: ModuleType) -> None:
    assert script.MAC.licences.name == "PYTHON.txt"
    assert script.WINDOWS.licences.name == "PYTHON-WINDOWS.txt"
    text = script.WINDOWS.licences.read_text(encoding="utf-8")
    for name in (
        "Python Software Foundation License",
        "Microsoft Distributable Code",  # the runtime of Visual C++
        "vcruntime140",
        "Apache License",  # OpenSSL
        "expat",
        "libffi",
        "zlib",
        "liblzma",
        "libmpdec",
        "mimalloc",
        "bzip2",
    ):
        assert name.lower() in text.lower(), name
    assert text.count('This program, "bzip2"') == 1, "the notice of bzip2 is there twice"


LEFT_OUT_OF_PYTHON = (
    "Lib/site-packages",
    "Lib/test",
    "Lib/tkinter",
    "Lib/idlelib",
    "Lib/venv",
    "DLLs/_tkinter.pyd",
    "DLLs/sqlite3.dll",
)


@pytest.mark.skipif(not PACKAGES.is_dir(), reason="build/nuget is not there")
def test_the_python_for_windows_is_taken_from_its_archive(
    script: ModuleType, tmp_path: Path
) -> None:
    """The real archive, when it is in build/nuget: its SHA-256, what is taken, what is left out."""
    archive = PACKAGES / script.WINDOWS.name
    if not archive.is_file():
        pytest.skip(f"build/nuget has not {script.WINDOWS.name}")
    out = tmp_path / "python"
    done = run(
        [
            sys.executable,
            str(ROOT / "scripts" / "app-python.py"),
            "--system",
            "windows",
            str(archive),
            str(out),
        ],
        env={**os.environ, "PYTHONPATH": str(ROOT)},
        timeout=600,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert script.missing_on_windows(out) == []
    assert not (out / "pythonw.exe").exists()
    assert not (out / "LICENCES.txt").with_name("LICENSE.txt").exists()
    assert (out / "LICENCES.txt").read_bytes() == script.WINDOWS.licences.read_bytes()
    for name in LEFT_OUT_OF_PYTHON:
        assert not (out / name).exists(), name
    assert not list(out.rglob("__pycache__")) and not list(out.rglob("*.pyc"))
    files = [path for path in out.rglob("*") if path.is_file()]
    assert len(files) > 400 and len(files) < 800, len(files)


# ---- scripts/make-ico.py -------------------------------------------------------------------------


def test_the_icon_is_made_again_the_same(tmp_path: Path) -> None:
    """The .ico that is in the repository comes from PNG files of the same sizes, and is made
    again byte for byte: it is kept in git so that the build also runs on Linux."""
    if not (WINDOWS / "installer.ico").is_file():
        pytest.skip("the icon is not in the repository")
    data = (WINDOWS / "installer.ico").read_bytes()
    count = struct.unpack_from("<H", data, 4)[0]
    sizes = []
    for at in range(count):
        side, _, _, _, _, _, length, offset = struct.unpack_from("<BBBBHHII", data, 6 + 16 * at)
        sizes.append(side or 256)
        (tmp_path / f"{sizes[-1]}.png").write_bytes(data[offset : offset + length])
    made = tmp_path / "again.ico"
    done = run(
        [
            sys.executable,
            str(ROOT / "scripts" / "make-ico.py"),
            str(tmp_path),
            *[str(size) for size in sizes],
            str(made),
        ],
        env={**os.environ, "PYTHONPATH": str(ROOT)},
        timeout=120,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert made.read_bytes() == data
