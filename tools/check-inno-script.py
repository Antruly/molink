#!/usr/bin/env python3
"""Static checks for the host-only Inno Setup script.

Inno Setup only runs on Windows, so the Linux CI job cannot compile
packaging/windows/host-only.iss. This script checks the parts that can drift
silently:

  * the staged payload list agrees with build-host-only.ps1;
  * uninstall stops the service before uninstalling it;
  * every firewall rule an installer adds is deleted again on uninstall, in
    all three Inno scripts;
  * every inbound firewall rule an installer adds stays address-family
    agnostic, so the same rule admits IPv4 and IPv6 peers;
  * every [UninstallRun] entry carries a unique RunOnceId (Inno drops all but
    the last entry sharing an id);
  * the product uses a different AppId (and service/data names) than the full
    installer, so both can be installed side by side;
  * the service is started automatically (delayed-auto), not on demand;
  * uninstall tells the user that %ProgramData%\\moLinkHost is preserved;
  * the full installer runs --install/--uninstall synchronously, because the
    SCM can otherwise start the service before its runtime DLLs are copied
    (error 1053) or delete {app} while uninstall is still running;
  * packaging/windows/stage.sh still ships the service, its helper and the
    runtime DLLs the service copies next to itself.

Usage (from the repository root):
    python3 tools/check-inno-script.py packaging/windows/host-only.iss
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ISS = ROOT / "packaging/windows/host-only.iss"
BUILD_PS1 = ROOT / "packaging/windows/build-host-only.ps1"
WIN7_PS1 = ROOT / "packaging/windows/build-win7-x86.ps1"
STAGE_SH = ROOT / "packaging/windows/stage.sh"

FULL_ISS = [ROOT / "packaging/windows/installer.iss",
            ROOT / "packaging/windows/win7-x86-installer.iss"]


GUID_RE = re.compile(r"^\{\{[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-"
                     r"[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\}$")


class Failure(Exception):
    pass


def read(path: pathlib.Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        try:
            label = path.relative_to(ROOT)
        except ValueError:
            label = path
        raise Failure(f"cannot read {label}: {exc}") from exc


def define(text: str, name: str) -> str:
    match = re.search(
        r"^\s*#define\s+" + re.escape(name) + r'\s+"([^"]*)"', text, re.M
    )
    if not match:
        raise Failure(f"missing #define {name}")
    return match.group(1)


def section(text: str, name: str) -> str:
    match = re.search(
        r"^\[" + re.escape(name) + r"\]\s*$(.*?)(?=^\[|\Z)",
        text,
        re.M | re.S,
    )
    return match.group(1) if match else ""


def payload_list(value: str) -> list[str]:
    return [item.strip() for item in value.replace(";", ",").split(",") if item.strip()]


def check_payload(iss: str, ps1: str) -> None:
    iss_payload = payload_list(define(iss, "HostPayload"))
    if not iss_payload:
        raise Failure("HostPayload is empty")
    match = re.search(r"\$HostPayload\s*=\s*@\((.*?)\)", ps1, re.S)
    if not match:
        raise Failure("build-host-only.ps1 has no $HostPayload array")
    ps_payload = re.findall(r"'([^']+)'", match.group(1))
    if iss_payload != ps_payload:
        raise Failure(
            "payload lists differ:\n"
            f"  host-only.iss:        {iss_payload}\n"
            f"  build-host-only.ps1:  {ps_payload}"
        )
    for required in ("moLink-host.exe", "molink-core.exe",
                     "molink-service.exe", "molink-helper.exe", "molink.ico"):
        if required not in iss_payload:
            raise Failure(f"HostPayload is missing {required}")
        if f"(Join-Path $Stage '{required}')" not in ps1:
            raise Failure(f"build-host-only.ps1 does not stage {required}")

    iss_web = define(iss, "HostWebDir")
    web_match = re.search(r"\$HostWebDir\s*=\s*'([^']+)'", ps1)
    if not web_match:
        raise Failure("build-host-only.ps1 has no $HostWebDir")
    if iss_web != web_match.group(1):
        raise Failure(
            f"web directory differs: iss={iss_web!r}, ps1={web_match.group(1)!r}"
        )
    if "Join-Path $Stage $HostWebDir" not in ps1:
        raise Failure("build-host-only.ps1 does not stage the web directory")

    files = section(iss, "Files")
    if "{#PkgDir}\\*" not in files:
        raise Failure("[Files] must install the whole staged tree ({#PkgDir}\\*)")
    if "recursesubdirs" not in files:
        raise Failure("[Files] must use recursesubdirs so web\\ is copied")

    if "index.html" not in ps1 or "FrontendDist" not in ps1:
        raise Failure("build-host-only.ps1 does not require the frontend build")


def check_identity(iss: str, full_scripts: list[str]) -> None:
    app_id = define(iss, "AppId")
    if not GUID_RE.match(app_id):
        raise Failure(f"AppId is not a GUID: {app_id!r}")
    for full_iss in full_scripts:
        if app_id == define(full_iss, "AppId"):
            raise Failure(
                "AppId is a full product GUID; the products would collide"
            )
    if define(iss, "AppName") != "moLink Host":
        raise Failure("AppName must be 'moLink Host'")
    if "DefaultDirName={autopf}\\moLinkHost" not in iss:
        raise Failure("DefaultDirName must be {autopf}\\moLinkHost")
    if not re.search(r"^MinVersion=6\.1sp1\s*$", iss, re.M):
        raise Failure("MinVersion must be 6.1sp1")
    # The script is compiled per architecture: the default (x64) installs in
    # 64-bit mode, /DHostX86=1 makes a 32-bit package that also runs on 64-bit
    # Windows in 32-bit mode.
    if "ArchitecturesAllowed={#ArchAllowed}" not in iss:
        raise Failure("ArchitecturesAllowed must use {#ArchAllowed}")
    if "ArchitecturesInstallIn64BitMode={#Arch64Mode}" not in iss:
        raise Failure("ArchitecturesInstallIn64BitMode must use {#Arch64Mode}")
    if not re.search(r"^#if HostX86\s*$", iss, re.M):
        raise Failure("host-only.iss must select the architecture on HostX86")
    if '#define ArchAllowed "x64"' not in iss:
        raise Failure("the default (x64) package must allow x64")
    if '#define ArchAllowed "x86compatible"' not in iss:
        raise Failure("the HostX86 package must allow x86compatible")
    if '#define Arch64Mode "x64"' not in iss:
        raise Failure("the default (x64) package must install in 64-bit mode")
    if '#define Arch64Mode ""' not in iss:
        raise Failure("the HostX86 package must install in 32-bit mode")

    # The full product uses moLinkSession; the host-only product must never
    # touch that service.
    for name in ("Run", "UninstallRun", "Code"):
        if "moLinkSession" in section(iss, name):
            raise Failure(f"[{name}] references the full product's service moLinkSession")


def check_install(iss: str) -> None:
    tasks = section(iss, "Tasks")
    if not re.search(r'Name:\s*"service"', tasks):
        raise Failure("[Tasks] has no 'service' task")
    if not re.search(r'Name:\s*"autostart"', tasks):
        raise Failure("[Tasks] has no 'autostart' task")
    if not re.search(r'Name:\s*"desktopicon"', tasks):
        raise Failure("[Tasks] has no 'desktopicon' task")

    run = section(iss, "Run")
    if "--install --name moLinkHost" not in run:
        raise Failure("[Run] does not run molink-service.exe --install --name moLinkHost")
    if "start= delayed-auto" not in run:
        raise Failure(
            "[Run] does not configure delayed-auto; demand start would not run "
            "before a user logs on"
        )
    if "Software\\Microsoft\\Windows\\CurrentVersion\\Run" not in section(iss, "Registry"):
        raise Failure("[Registry] has no HKCU Run entry for the autostart task")
    if 'ValueName: "moLinkHost"' not in section(iss, "Registry"):
        raise Failure("[Registry] Run value must be named moLinkHost")


def check_uninstall(iss: str) -> None:
    uninstall = section(iss, "UninstallRun")
    stop = uninstall.find("stop moLinkHost")
    remove = uninstall.find("--uninstall --name moLinkHost")
    if stop < 0:
        raise Failure("[UninstallRun] does not stop moLinkHost")
    if remove < 0:
        raise Failure("[UninstallRun] does not run --uninstall --name moLinkHost")
    if stop > remove:
        raise Failure("[UninstallRun] must stop moLinkHost before uninstalling it")

    # Killing the shared image name would also kill the full product's core.
    if re.search(r"taskkill[^\n]*/IM\s+molink-core\.exe", uninstall, re.I):
        raise Failure("[UninstallRun] must not taskkill the shared molink-core.exe image")
    if "core.pid" not in uninstall:
        raise Failure("[UninstallRun] does not terminate the supervised core via core.pid")
    # --uninstall removes the service directory, and core.pid lives in it, so a
    # kill entry placed after it finds no pid file and silently does nothing:
    # the core keeps listening and {app} files stay locked after uninstall.
    kill = uninstall.find("@taskkill")
    if kill < 0:
        raise Failure("[UninstallRun] does not kill the supervised core by pid")
    if kill > remove:
        raise Failure(
            "[UninstallRun] must kill the supervised core before --uninstall "
            "removes core.pid"
        )

    if "{commonappdata}\\moLinkHost" not in iss:
        raise Failure("[Code] must name {commonappdata}\\moLinkHost when explaining data retention")
    if "保留" not in iss:
        raise Failure("the uninstall step must say that %ProgramData%\\moLinkHost is preserved")
    if re.search(r"DeleteFile|RemoveDir|DelTree", iss):
        raise Failure("host-only.iss must not delete the preserved data directory")


def check_full_installer(iss: str) -> None:
    """Rules for packaging/windows/installer.iss (full product).

    These are the two host-reliability regressions that only show up on a
    Windows install, not in a compile:
      * the service registration must not be gated by the "service" task: the
        task is checkedonce, so Windows remembers an unchecked choice and the
        next upgrade lands files but never calls CreateService, leaving
        `sc query moLinkSession` at 1060;
      * uninstall must call --uninstall and must remove the service directory,
        otherwise the copied runtime DLLs and logs survive and the next install
        cannot overwrite them.
    """
    run = section(iss, "Run")
    uninstall = section(iss, "UninstallRun")
    if "--install" in run:
        for line in run.splitlines():
            if "--install" in line and re.search(r"Tasks:\s*service\b", line):
                raise Failure(
                    "the --install entry is gated by Tasks: service; an "
                    "unchecked remembered task leaves the service unregistered "
                    "(error 1060)"
                )
            if "--install" in line:
                # Install runs the service binary that copies the runtime DLLs
                # into %ProgramData%\moLink\service. Setup must wait for it:
                # with the default async run, Setup can finish, the user can
                # start the app, and the SCM starts the service before the
                # DLLs next to it exist (error 1053).
                for flag in ("waituntilterminated", "runhidden"):
                    if flag not in line:
                        raise Failure(
                            "the --install entry must use " + flag +
                            "; the service is started by the SCM and must not "
                            "pop a console or race Setup"
                        )
        if "--uninstall" not in uninstall:
            raise Failure(
                "[UninstallRun] does not run molink-service.exe --uninstall"
            )
        for line in uninstall.splitlines():
            if "--uninstall" not in line:
                continue
            if "waituntilterminated" not in line:
                # Setup deletes {app} right after [UninstallRun]; without the
                # wait, molink-service.exe is still deleting its own copy of
                # the DLLs while Setup removes the directory, and the service
                # directory survives as residue.
                raise Failure(
                    "the --uninstall entry must use waituntilterminated; "
                    "Setup deletes {app} immediately afterwards"
                )
        deletes = section(iss, "UninstallDelete")
        # Match the Name value exactly: a substring test would also accept
        # "...\\service-old", which leaves the real directory in place.
        service_dir = re.compile(
            r'Name:\s*"' + re.escape("{commonappdata}\\moLink\\service") + r'"'
        )
        if not service_dir.search(deletes):
            raise Failure(
                "[UninstallDelete] must remove {commonappdata}\\moLink\\service; "
                "the service DLLs, logs and pid/hint files are residue otherwise"
            )
        if "{commonappdata}\\moLinkHost" in deletes:
            raise Failure(
                "[UninstallDelete] must not remove the host-only product's data"
            )
        return
    # The Win7 x86 script registers the service with sc.exe behind an opt-in
    # "service" task, so a skipped registration is valid there; uninstall must
    # still delete a registration that does exist.
    if not re.search(r"sc\.exe\"?; Parameters: \"delete moLinkSession",
                     uninstall):
        raise Failure("[UninstallRun] does not delete the moLinkSession service")


def check_firewall_cleanup(iss: str, label: str) -> None:
    """Every firewall rule configured in [Run] must be deleted on uninstall.

    A rule left behind keeps pointing at an {app} that no longer exists; the
    Windows firewall then silently drops the port and the next install looks
    like a fresh machine with no allowance. Inno Setup only runs on Windows,
    so this regression is invisible to the Linux compile checks.
    """
    added = set(re.findall(
        r'advfirewall firewall add rule name=""([^"]+)""', section(iss, "Run")
    ))
    removed = set(re.findall(
        r'advfirewall firewall delete rule name=""([^"]+)""',
        section(iss, "UninstallRun"),
    ))
    missing = sorted(added - removed)
    if missing:
        raise Failure(
            f"{label}: [UninstallRun] leaves firewall rule(s) {missing} behind; "
            "the [Run] lines add them, so uninstall must delete the same names"
        )


FIREWALL_ADD_RE = re.compile(r"advfirewall\s+firewall\s+add\s+rule\b", re.I)


def firewall_add_tails(text: str) -> list[str]:
    """Return the parameters of every `netsh ... add rule` invocation.

    The four callers write the same command in three different quoting styles
    (Inno runs netsh.exe with a Parameters string, the Win7 packager builds an
    install-firewall.cmd inside a PowerShell string), so the parser keeps
    everything after the `add rule` words and matches tokens case-insensitively
    instead of assuming one spelling.
    """
    tails: list[str] = []
    for line in re.split(r"[\r\n]+", text):
        for match in FIREWALL_ADD_RE.finditer(line):
            tails.append(line[match.end():])
    return tails


def check_firewall_dual_stack(text: str, label: str) -> None:
    """Inbound firewall rules must admit IPv6 as well as IPv4.

    netsh has no per-family switch: a rule stays dual-stack as long as it is
    not narrowed by an address filter. Two ways to lose IPv6 silently, both on
    a machine that still looks healthy:

      * `profile=private`/`profile=domain` -- an adapter Windows classifies as
        Public (a fresh LAN is Public until the user says otherwise) gets no
        inbound rule at all, which is the "LAN sees the device but cannot
        connect" report;
      * `localip=`/`remoteip=` with an IPv4 literal or subnet -- the rule then
        matches only IPv4 clients and every IPv6 address the app prints in its
        URL is dead on arrival.

    Program-scoped rules (`program=...molink-core.exe`) inherit both families
    from Windows, so the check pins the properties that keep it that way.
    """
    tails = firewall_add_tails(text)
    if not tails:
        raise Failure(f"{label}: no inbound firewall rule is added")
    for tail in tails:
        if not re.search(r"\bdir=in\b", tail, re.I):
            raise Failure(
                f"{label}: firewall rule is not dir=in: {tail[:90]}"
            )
        if not re.search(r"\bprofile=any\b", tail, re.I):
            raise Failure(
                f"{label}: firewall rule does not use profile=any: {tail[:90]}; "
                "a Public-network machine then has no inbound rule at all"
            )
        for key in ("localip", "remoteip"):
            match = re.search(r"\b" + key + r"=[\"']?([^\s\"']+)", tail, re.I)
            if match and match.group(1).lower() != "any":
                raise Failure(
                    f"{label}: firewall rule narrows {key}={match.group(1)}: "
                    f"{tail[:90]}; an IPv4 literal or subnet there drops every "
                    "IPv6 peer, and the IPv6 URL the app hands out stops working"
                )


RUN_ONCE_RE = re.compile(r'RunOnceId:\s*"([^"]*)"')


def run_entries(body: str) -> list[str]:
    """Return the real entry lines of a [Run]-style section.

    Preprocessor directives and comments are dropped; a trailing backslash
    continues the previous entry, which is how long Filename/Parameters still
    fit in a line.
    """
    entries: list[str] = []
    for raw in body.splitlines():
        line = raw.strip()
        if not line or line.startswith(";") or line.startswith("#"):
            continue
        if entries and entries[-1].endswith("\\"):
            entries[-1] += " " + line
            continue
        entries.append(line)
    return entries


def check_run_once_ids(iss: str, label: str) -> None:
    """Every [UninstallRun] entry needs its own, unique RunOnceId.

    Two documented Inno Setup behaviours make this a reliability rule rather
    than a style preference:

      * an entry without RunOnceId is appended to the uninstall log on every
        install, so uninstall replays it once per past version;
      * when two entries share a RunOnceId, only the LAST one is executed and
        the rest are silently dropped -- exactly how a leftover firewall rule
        or a service registration survives an uninstall.

    Inno Setup compiles only on Windows, so neither shows up on the Linux CI
    runner until the release job fails.
    """
    seen: dict[str, str] = {}
    for entry in run_entries(section(iss, "UninstallRun")):
        ids = RUN_ONCE_RE.findall(entry)
        if not ids:
            raise Failure(
                f"{label}: [UninstallRun] entry has no RunOnceId: {entry[:70]}; "
                "uninstall replays it once per past install"
            )
        if len(ids) > 1:
            raise Failure(
                f"{label}: [UninstallRun] entry carries {len(ids)} RunOnceId "
                f"values: {entry[:70]}"
            )
        ident = ids[0]
        if ident in seen:
            raise Failure(
                f"{label}: RunOnceId {ident!r} appears twice in [UninstallRun]; "
                "Inno Setup executes only the last entry with an id and drops "
                "the rest, so one of the two steps silently never runs"
            )
        seen[ident] = entry


def check_x86(ps1: str, iss: str) -> None:
    if "ValidateSet('x64', 'x86')" not in ps1 and 'ValidateSet("x64", "x86")' not in ps1:
        raise Failure("build-host-only.ps1 must accept an -Arch parameter")
    # The x86 packages are staged from the Win7 GCC build trees, not the MSVC
    # ones. A stale default would silently stage the x64 (or a missing) build.
    for marker in ("build-win7x86-core-hostonly", "build-win7x86-shell",
                   "build-win7x86-service", "build-win7x86-helper"):
        if marker not in ps1:
            raise Failure(f"build-host-only.ps1 x86 defaults are missing {marker}")
    if "GccRoot" not in ps1 or "libstdc++-6.dll" not in ps1:
        raise Failure("build-host-only.ps1 must stage the GCC runtime for x86")
    if "libuvcpp.dll" not in ps1:
        raise Failure("build-host-only.ps1 must stage libuvcpp.dll for x86")
    if "VCPKG_INSTALLATION_ROOT is ignored for -Arch x86" not in ps1:
        raise Failure("build-host-only.ps1 must not use the x64 vcpkg runtime for x86")
    if "#define ArchAllowed \"x86compatible\"" not in iss:
        raise Failure("host-only.iss must advertise x86compatible for HostX86=1")
    # The old script rejected x86; a revived rejection would break the release
    # job only after the (long) MinGW build, so keep it out of the script.
    if "x86 构建暂不支持" in ps1:
        raise Failure("build-host-only.ps1 must not reject the x86 build")


def check_stage_payload(stage: str) -> None:
    """The staged package must carry the service, its helper and their DLLs.

    molink-service.exe copies every DLL next to itself into
    %ProgramData%\\moLink\\service before the SCM starts it. If staging drops
    the DLLs (or the helper), the service registers fine and then dies at
    startup, which the SCM reports as 1053. The service and helper are staged
    from their own build trees by one loop, so a rename in either tree can
    silently drop a file; this pins both names and the DLL collection.
    """
    for marker in ("service:molink-service", "helper:molink-helper"):
        if marker not in stage:
            raise Failure(f"stage.sh no longer stages {marker.split(':')[1]}")
    if "-name '*.dll'" not in stage and '-name "*.dll"' not in stage:
        raise Failure(
            "stage.sh does not copy runtime DLLs into the package; the "
            "service then starts without them (error 1053)"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "iss", nargs="?", default=str(ISS),
        help="Inno Setup script to check (default: packaging/windows/host-only.iss)",
    )
    args = parser.parse_args()

    iss_path = pathlib.Path(args.iss)
    if not iss_path.is_absolute():
        iss_path = (pathlib.Path.cwd() / iss_path).resolve()

    try:
        iss = read(iss_path)
        ps1 = read(BUILD_PS1)
        stage = read(STAGE_SH)
        full_iss = [read(path) for path in FULL_ISS]
        check_payload(iss, ps1)
        check_identity(iss, full_iss)
        check_install(iss)
        check_uninstall(iss)
        check_x86(ps1, iss)
        check_stage_payload(stage)
        for index, full_script in enumerate(full_iss):
            check_full_installer(full_script)
            check_firewall_cleanup(full_script, FULL_ISS[index].name)
            check_firewall_dual_stack(full_script, FULL_ISS[index].name)
            check_run_once_ids(full_script, FULL_ISS[index].name)
        check_firewall_cleanup(iss, "host-only.iss")
        check_firewall_dual_stack(iss, "host-only.iss")
        check_run_once_ids(iss, "host-only.iss")
        # The Win7 x86 package ships install-firewall.cmd instead of an Inno
        # task; the rule it writes must stay dual-stack too.
        check_firewall_dual_stack(read(WIN7_PS1), WIN7_PS1.name)
    except Failure as exc:
        print(f"installer check failed: {exc}", file=sys.stderr)
        return 1

    print("installer checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
