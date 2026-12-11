#!/usr/bin/env python3
"""Negative tests for tools/check-inno-script.py.

The shell CI job runs the installer checker once, against the scripts as they
are. That alone proves nothing about the checker: if a rule stops matching
because the quoting style changed, a section was renamed or a regex was edited,
it keeps printing "installer checks passed" while the regression it exists for
walks back in -- and the .iss files only compile on Windows, so nothing else
notices.

Each case below copies one real script, breaks exactly one invariant and
expects the matching rule to fail, so a silently dead rule shows up as an
undetected mutation instead of a green build.

Usage (from the repository root):
    python3 tools/test-check-inno-script.py
"""

from __future__ import annotations

import importlib.util
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CHECKER = ROOT / "tools/check-inno-script.py"


def load_checker():
    spec = importlib.util.spec_from_file_location("check_inno_script", CHECKER)
    if spec is None or spec.loader is None:
        raise SystemExit(f"cannot import {CHECKER}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def read(rel: str, checker) -> str:
    return checker.read(ROOT / rel)


def mutate(text: str, old: str, new: str) -> str:
    if old not in text:
        raise SystemExit(f"mutation anchor disappeared: {old[:60]!r}")
    return text.replace(old, new, 1)


def mutate_section(text: str, name: str, old: str, new: str) -> str:
    """Break `old` inside [name] only.

    Several scripts repeat the same command in [Run] (upgrade path) and
    [UninstallRun]; a plain replace would hit the first one and the rule would
    never see the mutation.
    """
    match = re.search(r"^\[" + re.escape(name) + r"\]\s*$(.*?)(?=^\[|\Z)",
                      text, re.M | re.S)
    if not match:
        raise SystemExit(f"section [{name}] not found")
    body = match.group(1)
    if old not in body:
        raise SystemExit(f"mutation anchor disappeared in [{name}]: {old[:60]!r}")
    return text[:match.start(1)] + body.replace(old, new, 1) + text[match.end(1):]


# (label, script, section to break (None = whole file), old, new, rule, fragment)
CASES = [
    (
        "host-only 卸载不删自己加的防火墙规则",
        "packaging/windows/host-only.iss",
        "UninstallRun",
        'delete rule name=""moLink Host""',
        'delete rule name=""moLink Host 2""',
        "check_firewall_cleanup",
        "leaves firewall rule(s) ['moLink Host'] behind",
    ),
    (
        "host-only 两条卸载命令共用一个 RunOnceId",
        "packaging/windows/host-only.iss",
        "UninstallRun",
        'RunOnceId: "DeleteFirewall"',
        'RunOnceId: "StopService"',
        "check_run_once_ids",
        "appears twice in [UninstallRun]",
    ),
    (
        "host-only 卸载等待项漏掉 RunOnceId（每次升级都会重放）",
        "packaging/windows/host-only.iss",
        "UninstallRun",
        '; RunOnceId: "WaitCoreExit"',
        "",
        "check_run_once_ids",
        "has no RunOnceId",
    ),
    (
        "host-only 卸载不先停服务",
        "packaging/windows/host-only.iss",
        "UninstallRun",
        'Parameters: "stop moLinkHost"',
        'Parameters: "query moLinkHost"',
        "check_uninstall",
        "does not stop moLinkHost",
    ),
    (
        "host-only 卸载先删服务目录再按 core.pid 杀核心（pid 文件已不在）",
        "packaging/windows/host-only.iss",
        "UninstallRun",
        'Parameters: "stop moLinkHost"',
        'Parameters: "stop moLinkHost --uninstall --name moLinkHost"',
        "check_uninstall",
        "must kill the supervised core before --uninstall",
    ),
    (
        "host-only 卸载不再结束被服务托管的 core",
        "packaging/windows/host-only.iss",
        "UninstallRun",
        'do @taskkill /F /FI ""PID eq %p""',
        'do @echo /F /FI ""PID eq %p""',
        "check_uninstall",
        "does not kill the supervised core by pid",
    ),
    (
        "host-only 打包后与完整产品共用 AppId",
        "packaging/windows/host-only.iss",
        None,
        '#define AppId "{{9C2A6B51-4E7D-4F13-8A0C-5D6B2E9F7C41}"',
        '#define AppId "{{B2D9F7D4-6C38-4E7A-9A4B-0B5E8C3F1A72}"',
        "check_identity",
        "the products would collide",
    ),
    (
        "完整安装包的服务注册被 service 任务挡住（1060）",
        "packaging/windows/installer.iss",
        "Run",
        'Parameters: "--install"; Flags: runhidden waituntilterminated',
        'Parameters: "--install"; Flags: runhidden waituntilterminated; Tasks: service',
        "check_full_installer",
        "gated by Tasks: service",
    ),
    (
        "完整安装包卸载不等待服务自己删干净（残留 service 目录）",
        "packaging/windows/installer.iss",
        "UninstallRun",
        'Parameters: "--uninstall"; Flags: runhidden waituntilterminated;',
        'Parameters: "--uninstall"; Flags: runhidden;',
        "check_full_installer",
        "must use waituntilterminated",
    ),
    (
        "完整安装包不再清理服务目录",
        "packaging/windows/installer.iss",
        "UninstallDelete",
        'Type: filesandordirs; Name: "{commonappdata}\\moLink\\service"',
        'Type: filesandordirs; Name: "{commonappdata}\\moLink\\service-old"',
        "check_full_installer",
        "must remove {commonappdata}\\moLink\\service",
    ),
    (
        "Win7 x86 卸载不删服务注册（1060 残留）",
        "packaging/windows/win7-x86-installer.iss",
        "UninstallRun",
        'Parameters: "delete moLinkSession"',
        'Parameters: "query moLinkSession"',
        "check_full_installer",
        "does not delete the moLinkSession service",
    ),
    (
        "host-only 防火墙规则只在专用网络生效（公用网络下完全不可达）",
        "packaging/windows/host-only.iss",
        "Run",
        'dir=in action=allow program=""{app}\\molink-core.exe"" profile=any',
        'dir=in action=allow program=""{app}\\molink-core.exe"" profile=private',
        "check_firewall_dual_stack",
        "does not use profile=any",
    ),
    (
        "完整安装包把入站规则收窄到 IPv4 网段（IPv6 对端全部被丢）",
        "packaging/windows/installer.iss",
        "Run",
        'profile=any enable=yes',
        'profile=any remoteip=192.168.0.0/16 enable=yes',
        "check_firewall_dual_stack",
        "narrows remoteip=192.168.0.0/16",
    ),
    (
        "Win7 x86 打包脚本生成的放行命令变成出站规则",
        "packaging/windows/build-win7-x86.ps1",
        None,
        'name=`"moLink Core`" dir=in action=allow',
        'name=`"moLink Core`" dir=out action=allow',
        "check_firewall_dual_stack",
        "is not dir=in",
    ),
]


def main() -> int:
    checker = load_checker()
    scripts = {
        rel: read(rel, checker)
        for rel in (
            "packaging/windows/host-only.iss",
            "packaging/windows/installer.iss",
            "packaging/windows/win7-x86-installer.iss",
            "packaging/windows/build-win7-x86.ps1",
        )
    }

    failures: list[str] = []

    # Baseline: the rules must accept the scripts as committed. A rule that
    # fires on the real files would make the negative cases meaningless.
    host = scripts["packaging/windows/host-only.iss"]
    full = [scripts["packaging/windows/installer.iss"],
            scripts["packaging/windows/win7-x86-installer.iss"]]
    baseline = [
        ("host-only:payload", lambda: checker.check_payload(host, read("packaging/windows/build-host-only.ps1", checker))),
        ("host-only:identity", lambda: checker.check_identity(host, full)),
        ("host-only:install", lambda: checker.check_install(host)),
        ("host-only:uninstall", lambda: checker.check_uninstall(host)),
        ("host-only:firewall", lambda: checker.check_firewall_cleanup(host, "host-only.iss")),
        ("host-only:dual-stack", lambda: checker.check_firewall_dual_stack(host, "host-only.iss")),
        ("host-only:runonce", lambda: checker.check_run_once_ids(host, "host-only.iss")),
    ]
    for name, script in zip(
        ("installer.iss", "win7-x86-installer.iss"),
        full,
    ):
        baseline.append((f"{name}:full", lambda s=script, n=name: checker.check_full_installer(s)))
        baseline.append((f"{name}:firewall", lambda s=script, n=name: checker.check_firewall_cleanup(s, n)))
        baseline.append((f"{name}:dual-stack", lambda s=script, n=name: checker.check_firewall_dual_stack(s, n)))
        baseline.append((f"{name}:runonce", lambda s=script, n=name: checker.check_run_once_ids(s, n)))
    win7_ps1 = scripts["packaging/windows/build-win7-x86.ps1"]
    baseline.append(
        ("build-win7-x86.ps1:dual-stack",
         lambda: checker.check_firewall_dual_stack(win7_ps1, "build-win7-x86.ps1"))
    )
    for name, run in baseline:
        try:
            run()
        except checker.Failure as exc:
            failures.append(f"baseline {name} rejected the committed script: {exc}")

    for label, rel, section_name, old, new, rule, fragment in CASES:
        if section_name:
            text = mutate_section(scripts[rel], section_name, old, new)
        else:
            text = mutate(scripts[rel], old, new)
        # Some rules only take the script text; the others take a label, and
        # check_identity takes the sibling scripts as a collision list.
        if rule in ("check_uninstall", "check_install", "check_full_installer"):
            run = lambda r=rule, t=text: getattr(checker, r)(t)
        elif rule == "check_identity":
            run = lambda t=text: checker.check_identity(t, full)
        else:
            run = lambda r=rule, t=text, n=rel: getattr(checker, r)(t, n.split("/")[-1])
        try:
            run()
        except checker.Failure as exc:
            if fragment not in str(exc):
                failures.append(
                    f"{label}: rule {rule} fired for the wrong reason: {exc}"
                )
        else:
            failures.append(f"{label}: rule {rule} did not fire (undetected)")

    if failures:
        for item in failures:
            print(f"FAIL {item}", file=sys.stderr)
        return 1

    print(
        f"checker self-test passed: {len(baseline)} baselines, "
        f"{len(CASES)} mutations detected"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
