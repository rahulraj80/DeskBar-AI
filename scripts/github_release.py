#!/usr/bin/env python3
"""
scripts/github_release.py
Publishes a tagged version to the repository's GitHub Releases page.

The git tag and the OTA catalog say what a *device* can fetch; the Releases page
is what a *person* sees first, and it stayed empty through v2.8.0-v2.8.5 because
nothing ever created one. This script is idempotent: it creates the release, or
updates its notes and re-uploads its assets with --clobber.

Usage:
    python scripts/github_release.py v2.8.4 [--asset PATH ...]
                                      [--latest|--prerelease|--no-latest]
                                      [--title "..."] [--notes-file FILE] [--dry-run]

A version that is not on the OTA catalog (no releases/bin/firmware-v<ver>.bin)
defaults to prerelease + not-Latest: downloadable from this page, but it never
takes the Latest badge away from the version devices are actually served.

Notes default to the catalog entry for that version plus the md5/size of every
asset, so the page and the OTA feed cannot drift.
"""

import hashlib
import json
import os
import subprocess
import sys

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CATALOG_JSON_PATH = os.path.join(ROOT_DIR, "releases", "firmware_catalog.json")
REPO = "rahulraj80/DeskBar-AI"


def run(cmd, check=True):
    print(">> " + " ".join(cmd), flush=True)
    res = subprocess.run(cmd, cwd=ROOT_DIR, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if check and res.returncode != 0:
        print(f"[ERROR] {' '.join(cmd)}\n{res.stderr}", flush=True)
        sys.exit(res.returncode)
    return res.stdout.strip()


def catalog_entry(version):
    try:
        with open(CATALOG_JSON_PATH, encoding="utf-8") as f:
            catalog = json.load(f)
    except OSError:
        return None
    for r in catalog.get("releases", []):
        if str(r.get("version", "")).lstrip("v") == version.lstrip("v"):
            return r
    return None


def describe_asset(path):
    data_size = os.path.getsize(path)
    with open(path, "rb") as f:
        md5 = hashlib.md5(f.read()).hexdigest()
    return os.path.basename(path), data_size, md5


CHANGELOG_PATH = os.path.join(ROOT_DIR, "CHANGELOG.md")


def changelog_section(version):
    """The CHANGELOG block for a version, which is richer than the catalog bullet."""
    try:
        text = open(CHANGELOG_PATH, encoding="utf-8").read()
    except OSError:
        return ""
    marker = f"### v{version} "
    start = text.find(marker)
    if start < 0:
        return ""
    start = text.find("\n", start) + 1
    end = text.find("\n### ", start)
    return text[start:end if end > 0 else None].strip()


def build_notes(version, assets, extra_notes=""):
    entry = catalog_entry(version)
    lines = []
    section = changelog_section(version)
    if section:
        lines.append(section)
    elif entry:
        lines.append(entry.get("changelog", "").strip())
    else:
        lines.append(f"DeskBar AI v{version}.")
    if entry:
        lines.append("")
        lines.append(f"**Build** #{entry.get('build')} · {entry.get('date', '')} · "
                     f"{entry.get('type', 'patch')} release")
    if extra_notes:
        lines.append("")
        lines.append(extra_notes.strip())
    if assets:
        lines.append("")
        lines.append("### Assets")
        lines.append("")
        lines.append("| file | size | md5 |")
        lines.append("|---|---|---|")
        for path in assets:
            name, size, md5 = describe_asset(path)
            lines.append(f"| `{name}` | {size:,} B | `{md5}` |")
    lines.append("")
    lines.append("### How to install")
    lines.append("")
    merged = next((os.path.basename(a) for a in assets if "launcher" in os.path.basename(a)
                   and "app" not in os.path.basename(a)), None)
    apponly = next((os.path.basename(a) for a in assets if "-app" in os.path.basename(a)), None)
    if merged or apponly:
        lines.append("- **WaveShare Launcher install:** " +
                     (f"copy `{merged}` to the SD card and use `Launcher → Install from "
                      f"SD`. " if merged else "") +
                     "Answer *data Yes* to merge a `Backup Data` snapshot back in; a plain "
                     "reinstall makes a new slot.")
    if apponly:
        lines.append(f"- **Launcher app already installed:** write `{apponly}` into its "
                     f"slot with `python support_files/update_app.py <port> <label> "
                     f"{apponly}` (keeps the data partitions).")
    on_ota = os.path.exists(os.path.join(ROOT_DIR, "releases", "bin",
                                        f"firmware-v{version}.bin"))
    if on_ota:
        lines.append("- **Standalone build:** this version is in the OTA catalog, so the "
                     "device's own OTA screen offers it. On a Launcher-managed board the "
                     "in-app OTA writes into the *next* app slot (another app's slot), so "
                     "update those from the Launcher instead.")
    else:
        lines.append("- **Not on the OTA catalog.** This release is not offered to devices "
                     "that update themselves over the air; install it with the Launcher "
                     "assets above.")
    return "\n".join(lines).strip() + "\n"


def main():
    args = sys.argv[1:]
    if not args or args[0] in ("-h", "--help"):
        print(__doc__)
        return 2

    tag = args[0]
    version = tag.lstrip("v")
    assets, title, notes_file = [], None, None
    latest = prerelease = dry = no_latest = False

    i = 1
    while i < len(args):
        a = args[i]
        if a == "--asset":
            assets.append(args[i + 1]); i += 2
        elif a == "--title":
            title = args[i + 1]; i += 2
        elif a == "--notes-file":
            notes_file = args[i + 1]; i += 2
        elif a == "--latest":
            latest = True; i += 1
        elif a == "--prerelease":
            prerelease = True; i += 1
        elif a == "--no-latest":
            no_latest = True; i += 1
        elif a == "--dry-run":
            dry = True; i += 1
        else:
            print(f"[ERROR] unknown argument {a}")
            return 2

    on_ota = os.path.exists(os.path.join(ROOT_DIR, "releases", "bin", f"firmware-v{version}.bin"))
    if not on_ota and not latest and not no_latest and not prerelease:
        # Not downloadable by any device that updates itself: publish it as a
        # prerelease so it does not take the "Latest" badge from the version the
        # OTA feed actually serves.
        prerelease = True
        no_latest = True
        print(f"[INFO] v{version} is not on the OTA catalog - publishing it as a "
              f"prerelease, not Latest.", flush=True)

    for path in assets:
        if not os.path.exists(path):
            print(f"[ERROR] asset not found: {path}")
            return 1

    entry = catalog_entry(version)
    if title is None:
        title = (entry or {}).get("title") or f"DeskBar AI v{version}"

    if notes_file:
        notes = open(notes_file, encoding="utf-8").read()
    else:
        notes = build_notes(version, assets)

    notes_path = os.path.join(ROOT_DIR, ".git", f"github-release-{version}.md")
    with open(notes_path, "w", encoding="utf-8") as f:
        f.write(notes)

    exists = run(["gh", "release", "view", tag, "-R", REPO], check=False) != ""
    if exists:
        cmd = ["gh", "release", "edit", tag, "-R", REPO, "--title", title,
               "--notes-file", notes_path]
        if latest:
            cmd.append("--latest")
        if prerelease:
            cmd.append("--prerelease")
        run(cmd, check=not dry)
        if assets:
            run(["gh", "release", "upload", tag, *assets, "-R", REPO, "--clobber"],
                check=not dry)
    else:
        cmd = ["gh", "release", "create", tag, "-R", REPO, "--title", title,
               "--notes-file", notes_path]
        if latest:
            cmd.append("--latest")
        if prerelease:
            cmd.append("--prerelease")
        cmd += assets
        run(cmd, check=not dry)

    if no_latest and not latest:
        if dry:
            print(f">> gh api -X PATCH repos/{REPO}/releases/<{tag}> -F make_latest=false", flush=True)
        else:
            rid = run(["gh", "api", f"repos/{REPO}/releases/tags/{tag}", "--jq", ".id"])
            run(["gh", "api", "-X", "PATCH", f"repos/{REPO}/releases/{rid}",
                 "-F", "make_latest=false"])

    print(f"[OK] GitHub release {tag} {'would be ' if dry else ''}published "
          f"({len(assets)} asset(s)).", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
