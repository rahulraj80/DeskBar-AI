# PlatformIO pre-build step: keep the main-menu card names honest.
#
# The cards are baked PNGs compiled into flash, so a rename lives in two places
# at once: the exported C array the firmware references, and the SquareLine
# project that generates that code. Renaming only the exported side is how the
# CLIMATE -> CLOCK card came back once: squareline/tune_bar.spj still carried an
# assets/images/climate.png reference, and a re-export from SquareLine would
# have replaced ui_img_images_clock_png with a climate asset and broken the
# rename silently. Nothing runs this check by hand, so it runs before every
# build and stops a re-export from shipping unnoticed.
#
# Text and file checks only: this runs inside PlatformIO's Python, which is not
# guaranteed to have Pillow.
# (Keep the words "coding" + ":" out of the first two lines: Python would read
# them as a source-encoding declaration.)
import os
import re

Import("env")  # noqa: F821  (provided by PlatformIO)

project = env.subst("$PROJECT_DIR")  # noqa: F821
repo = os.path.dirname(project)

problems = []

# 1. No exported UI file may reference a climate asset.
ui_dir = os.path.join(project, "src", "ui")
for root, _dirs, files in os.walk(ui_dir):
    for name in files:
        if not name.endswith((".c", ".h")):
            continue
        path = os.path.join(root, name)
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if re.search(r"climate", line, re.I):
                    problems.append(f"{os.path.relpath(path, repo)}:{lineno}: references a climate asset/symbol")

# 2. The design source must not either.
spj = os.path.join(repo, "squareline", "tune_bar.spj")
if os.path.exists(spj):
    with open(spj, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    for m in re.finditer(r'"[^"]*climate[^"]*"', text, re.I):
        problems.append(f"squareline/tune_bar.spj: still references {m.group(0)} (a re-export would revert the CLOCK rename)")
else:
    problems.append("squareline/tune_bar.spj: missing, so the design source cannot be checked")

# 3. The card the code points at must exist as a design asset too.
clock_asset = os.path.join(repo, "squareline", "assets", "images", "clock.png")
if not os.path.exists(clock_asset):
    problems.append("squareline/assets/images/clock.png: missing (regenerate with assets/menu_cards/make_clock_card.py and copy it here)")

# 4. The Information card must point at the clock image.
menu = os.path.join(ui_dir, "screens", "ui_Screen_MainMenu.c")
with open(menu, "r", encoding="utf-8", errors="replace") as f:
    menu_text = f.read()
if "&ui_img_images_clock_png" not in menu_text:
    problems.append("src/ui/screens/ui_Screen_MainMenu.c: the Information card no longer points at ui_img_images_clock_png")

if problems:
    print("\n[UI CARD CHECK] FAILED - the CLOCK card rename is not consistent:")
    for p in problems:
        print("  - " + p)
    print("[UI CARD CHECK] Fix the design source, or re-export from SquareLine and commit the result.\n")
    env.Exit(1)  # noqa: F821
else:
    print("[UI CARD CHECK] ok: CLOCK card consistent across the design source and the exported UI")
