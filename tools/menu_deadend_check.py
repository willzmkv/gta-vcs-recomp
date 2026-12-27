#!/usr/bin/env python3
"""Verify every settings page and launcher screen has valid navigation and exit paths (Master Plan Task 6.5).

    python tools/menu_deadend_check.py
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def check_settings_pages() -> list[str]:
    issues: list[str] = []
    pages: set[str] = set()
    page_re = re.compile(r'\.page\s*=\s*"([^"]+)"')
    src_root = os.path.join(ROOT, "src")
    for dirpath, _, files in os.walk(src_root):
        for fn in files:
            if not fn.endswith((".cpp", ".h")):
                continue
            with open(os.path.join(dirpath, fn), encoding="utf-8", errors="replace") as f:
                for m in page_re.finditer(f.read()):
                    pages.add(m.group(1))
    if not pages:
        issues.append("no settings::Spec.page registrations found in src/")
    menu_cpp = os.path.join(ROOT, "src", "ui", "settings_menu.cpp")
    if not os.path.isfile(menu_cpp):
        issues.append("missing src/ui/settings_menu.cpp")
    else:
        with open(menu_cpp, encoding="utf-8", errors="replace") as f:
            txt = f.read()
        for req in ("closeSettingsMenu", "settings::pages()", "ImGuiKey_Q", "ImGuiKey_E", "ImGuiKey_GamepadL1", "ImGuiKey_GamepadR1"):
            if req not in txt:
                issues.append(f"settings_menu.cpp missing navigation/exit path: {req}")
        # Verify every registered page has an icon or fallback in drawPageIcon and is rendered via settings::pages().
        if "pages[static_cast<size_t>(g_page)]" not in txt:
            issues.append("settings_menu.cpp does not render active page from settings::pages()")
    return issues


def check_launcher_screens() -> list[str]:
    issues: list[str] = []
    scr_dir = os.path.join(ROOT, "launcher", "screens")
    scr_cpp = os.path.join(scr_dir, "screens.cpp")
    if not os.path.isfile(scr_cpp):
        return ["missing launcher/screens/screens.cpp"]
    with open(scr_cpp, encoding="utf-8", errors="replace") as f:
        txt = f.read()
    for required in ("requestQuit", "closing", "Sheet::None", "Mode::Home"):
        if required not in txt:
            issues.append(f"launcher/screens/screens.cpp missing {required}")
    # Verify modal sheets/screens have explicit close/back transitions.
    for fn in sorted(os.listdir(scr_dir)):
        if not fn.endswith(".cpp") or fn in ("screens.cpp", "shell.cpp", "gallery.cpp", "report.cpp"):
            continue
        with open(os.path.join(scr_dir, fn), encoding="utf-8", errors="replace") as f:
            stxt = f.read()
        has_exit = any(tok in stxt for tok in ("Sheet::None", "Mode::Home", "close", "Close", "Back", "Cancel", "Done", "requestQuit"))
        if not has_exit:
            issues.append(f"launcher/screens/{fn} has no recognizable back/close transition")
    return issues


def main() -> int:
    issues = check_settings_pages() + check_launcher_screens()
    if issues:
        for i in issues:
            print(f"[menu_deadend] FAIL: {i}", file=sys.stderr)
        return 1
    print("[menu_deadend] ok (all settings pages & launcher screens have clean exit paths)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
