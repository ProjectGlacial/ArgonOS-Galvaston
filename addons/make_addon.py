#!/usr/bin/env python3
"""Makes an add-on zip for the installer's Google services choice.

An add-on is an ext4 image laid over the system by pc-init (overlayfs, from lineage/addons/*.img). It
mirrors the Android root: files it adds, and whiteouts (character devices 0:0) that hide what the
system has at a path. The public build has microG; both add-ons hide it:

  make_addon.py google --from DIR -o google.zip   Google Play services, Services Framework, Play
                                                  Store and ConfigUpdater taken from DIR, the product/
                                                  and system_ext/ folders of an Android 17 x86_64
                                                  Google image (yours: Google's apps may not be
                                                  redistributed)
  make_addon.py none -o none.zip                  no Google services at all
  make_addon.py google-apps --from DIR --version V [--build B] -o google-apps.zip
                                                  the add-on every ISO's owner can add on top of the microG
                                                  edition: everything the Google apps edition has
                                                  (Chrome, Google services, the Googlebook's apps, their
                                                  permission files; see google_apps_entries)

The zip holds addon.img and addon.json (what the installer shows and checks).
"""

import argparse
import json
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path

ANDROID = 17
ARCH = "x86_64"
FORMAT = 1
LABEL = "u:object_r:system_file:s0"
DEVICE = Path(__file__).resolve().parent.parent

# What the public build's microG (vendor/partner_gms) puts in the system; Google's apps use the same
# package names (com.google.android.gms, com.android.vending, com.google.android.gsf).
MICROG_PATHS = [
    "system/product/priv-app/GmsCore",
    "system/product/priv-app/FakeStore",
    "system/product/app/GsfProxy",
    "system/product/etc/permissions/privapp-permissions-com.google.android.gms.xml",
    "system/product/etc/permissions/privapp-permissions-com.android.vending.xml",
    "system/product/etc/default-permissions/default-permissions-com.google.android.gms.xml",
    "system/product/etc/default-permissions/default-permissions-com.android.vending.xml",
    "system/product/etc/sysconfig/sysconfig-com.google.android.gms.xml",
    "system/product/etc/microg.xml",
]

# (path in the Google image, path in the add-on). GmsCore ships in the gmssystem APEX on Android 17;
# it downloads its dynamic modules itself.
# The Google apps edition browses with Google's Chrome for desktop, as a Googlebook does: our Chromium
# goes away so Chrome is the only browser and the default one.
CHROMIUM_PATHS = [
    "system/product/app/PcChromium",
]

# Google's desktop Camera (com.google.android.desktop.camera) is the camera app there, as on a Googlebook:
# Aperture and its lens launcher go away (#204). The microG edition keeps Aperture.
APERTURE_PATHS = [
    "system/product/app/Aperture",
    "system/product/app/ApertureLensLauncher",
]

# The microG edition's screen reader and speech engine (a11y/): the Google apps edition has TalkBack and
# Google's voice instead (#254).
A11Y_PATHS = [
    "system/product/app/PcBackTalk",
    "system/product/app/PcEspeak",
]


def _same_path(*paths):
    """(path in the Google image, path in the add-on) of files the add-on keeps where the image has them."""
    return [(path, "system/" + path) for path in paths]


# The Googlebook's own apps the Google apps edition takes instead of ours (#204), each with the open apps it
# replaces, so there is one of each. The microG edition keeps the open ones. Every APK is one file (no splits),
# with x86_64 code where it has native code, no static library to match, and Google's signature (the Play
# Store updates them). Their runtime permissions are in default-permissions-google.xml and the Clock's
# privileged ones in privapp-permissions-google-p.xml, both below; Gboard's privileged ones are in
# privapp-permissions-pc-gboard.xml (EDITION_FILES).
GOOGLEBOOK_APPS = {
    "camera": {
        "files": _same_path("product/app/AL_Camera/AL_Camera.apk",
                            "product/etc/default-permissions/default-permissions-camera.xml"),
        "hidden": APERTURE_PATHS + ["system/product/overlay/ApertureFrameworksBaseOverlay.apk"],
    },
    # Text (com.google.android.desktop.texteditor).
    "text": {
        "files": _same_path("product/app/TextEditor/TextEditor.apk"),
        "hidden": ["system/product/app/PcTextEditor"],
    },
    # Calculator (com.google.android.calculator).
    "calculator": {
        "files": _same_path(
            "product/app/CalculatorGooglePrebuilt_85011599/CalculatorGooglePrebuilt_85011599.apk"),
        "hidden": ["system/product/app/ExactCalculator"],
    },
    # Clock (com.google.android.deskclock), privileged as on a Googlebook.
    "clock": {
        "files": _same_path(
            "product/priv-app/DesktopPrebuiltDeskClockGoogle_76042530/DesktopPrebuiltDeskClockGoogle_76042530.apk"),
        "hidden": ["system/product/app/DeskClock"],
    },
    # Calendar (com.google.android.calendar), with its own sync adapter.
    "calendar": {
        "files": _same_path("product/app/WorkspacePreloadsCalendar/WorkspacePreloadsCalendar.apk"),
        "hidden": ["system/product/app/Etar"],
    },
    # Photos (com.google.android.apps.photos) is the gallery there.
    "gallery": {
        "files": _same_path("product/app/Photos/Photos.apk"),
        "hidden": ["system/product/app/Glimpse", "system/product/overlay/GlimpseFrameworksBaseOverlay.apk"],
    },
    # Viewer (com.google.android.desktop.backpack.client) opens images, video, audio and PDF.
    "viewer": {
        "files": _same_path("product/app/Backpack/Backpack.apk"),
        "hidden": ["system/product/app/PcViewer", "system/product/app/Camelot"],
    },
    # Gboard (com.google.android.inputmethod.latin), privileged as on a Googlebook, for the AOSP keyboard (#468). With
    # LatinIME gone the input method service picks Gboard, the system keyboard marked default. On a system that ran
    # with LatinIME, Gboard keeps LatinIME's name and input method id (original-package): see
    # editions/privapp-permissions-pc-gboard.xml.
    "keyboard": {
        "files": _same_path(
            "product/priv-app/LatinIMEGoogleDesktopPrebuilt/LatinIMEGoogleDesktopPrebuilt.apk"),
        "hidden": ["system/product/app/LatinIME"],
    },
}

# The Googlebook's default handlers: Viewer for images, video, audio and PDF, Text for text files. Android
# applies them when a person is set up, PcPreferredApps (editions/) to the people set up before.
GOOGLEBOOK_DEFAULTS = _same_path("product/etc/preferred-apps/google-desktop.xml")

# Files of this tree that the Google apps edition puts in place of the microG edition's: (path in the device
# tree, path in the add-on). The overlay config turns Google's Viewer on as the image editor and the quick
# viewer instead of PcViewer (editions/).
EDITION_FILES = [
    ("editions/overlay-config-google.xml", "system/system_ext/overlay/config/config.xml"),
    ("editions/privapp-permissions-pc-deskclock.xml",
     "system/product/etc/permissions/privapp-permissions-pc-deskclock.xml"),
    ("editions/privapp-permissions-pc-gboard.xml",
     "system/product/etc/permissions/privapp-permissions-pc-gboard.xml"),
]

GOOGLE_FILES = [
    ("product/app/Chrome/Chrome.apk", "system/product/app/Chrome/Chrome.apk"),
    ("product/app/TrichromeLibrary/TrichromeLibrary.apk",
     "system/product/app/TrichromeLibrary/TrichromeLibrary.apk"),
    *[file for app in GOOGLEBOOK_APPS.values() for file in app["files"]],
    *GOOGLEBOOK_DEFAULTS,
    # The screen reader and its voice, as on a Googlebook (#156).
    ("product/app/talkback/talkback.apk", "system/product/app/talkback/talkback.apk"),
    ("product/app/GoogleTTS/GoogleTTS.apk", "system/product/app/GoogleTTS/GoogleTTS.apk"),
    ("product/apex/com.google.android.gmssystem.prodvic.apex",
     "system/product/apex/com.google.android.gmssystem.apex"),
    ("system_ext/priv-app/GoogleServicesFramework/GoogleServicesFramework.apk",
     "system/system_ext/priv-app/GoogleServicesFramework/GoogleServicesFramework.apk"),
    ("product/priv-app/Phonesky/Phonesky.apk", "system/product/priv-app/Phonesky/Phonesky.apk"),
    ("product/priv-app/ConfigUpdater/ConfigUpdater.apk",
     "system/product/priv-app/ConfigUpdater/ConfigUpdater.apk"),
    # Digital Wellbeing (com.google.android.apps.wellbeing), privileged as on a Googlebook: its privileged
    # permissions are in privapp-permissions-google-p.xml below and wellbeing.xml declares its feature, as there.
    # The Google framework overlay (editions/PcGoogleViewerFrameworkOverlay) makes it the system wellbeing app,
    # which puts "Digital Wellbeing & parental controls" in Settings (#357).
    *_same_path("product/priv-app/WellbeingPrebuilt/WellbeingPrebuilt.apk",
                "product/etc/sysconfig/wellbeing.xml"),
    # Google's supervision app (com.google.android.gms.supervision, the Kids module of Play services), privileged as
    # on a Googlebook: Family Link sets a child account up through it. The Google framework overlay names it the
    # system supervision app (config_systemSupervision, the SYSTEM_SUPERVISION role, which only a system app may
    # hold) and names Play services' Kids receiver the supervision profile owner; without them supervision stays off
    # and the setup stalls on "Setting up supervision" (#445). Its privileged permissions are in
    # privapp-permissions-google-p.xml below.
    *_same_path("product/priv-app/KidsSupervisionStub/KidsSupervisionStub.apk"),
    ("product/etc/permissions/privapp-permissions-google-p.xml",
     "system/product/etc/permissions/privapp-permissions-google-p.xml"),
    ("product/etc/permissions/split-permissions-google.xml",
     "system/product/etc/permissions/split-permissions-google.xml"),
    ("system_ext/etc/permissions/privapp-permissions-google-se.xml",
     "system/system_ext/etc/permissions/privapp-permissions-google-se.xml"),
    ("product/etc/sysconfig/google.xml", "system/product/etc/sysconfig/google.xml"),
    ("product/etc/sysconfig/google-hiddenapi-package-whitelist.xml",
     "system/product/etc/sysconfig/google-hiddenapi-package-whitelist.xml"),
    ("product/etc/sysconfig/allowed_apex_com.google.android.gmssystem.xml",
     "system/product/etc/sysconfig/allowed_apex_com.google.android.gmssystem.xml"),
    ("product/etc/default-permissions/default-permissions-google.xml",
     "system/product/etc/default-permissions/default-permissions-google.xml"),
]

# What the Google apps edition hides from the system: microG, our Chromium, BackTalk and eSpeak NG, and the open
# apps the Googlebook's replace (the AOSP keyboard among them).
GAPPS_HIDDEN = MICROG_PATHS + CHROMIUM_PATHS + A11Y_PATHS + [path for app in GOOGLEBOOK_APPS.values() for path in app["hidden"]]

TITLES = {"google": "Google apps", "none": "No Google services", "google-apps": "Google apps"}

# The add-on "google-apps": everything the Google apps edition has beyond the microG edition, so the microG ISO plus
# this add-on is the Google apps edition (owner, 2026-12-16): Google Play services, the Play Store and the Services
# Framework with their permission files, the Googlebook's own apps (Camera, Photos, Clock, Calendar, Calculator,
# Text, Viewer, Gboard, TalkBack, Google's voice) with their default permissions, preferred apps, the edition overlay
# config and the Clock's and Gboard's privileged allowlists, and Chrome with its library, which hides our Chromium.
# Chrome also has its own add-on ("chrome", for microG users who only want the browser): pc-installd never keeps both, installing google-apps
# removes the chrome add-on and the chrome add-on is refused while google-apps is in. Destinations (the second column
# of GOOGLE_FILES and EDITION_FILES) so the source paths stay in one list.
GOOGLE_APPS_DESTS = {dest for _, dest in GOOGLE_FILES + EDITION_FILES}

# What the add-on hides: what the Google apps edition hides.
GOOGLE_APPS_HIDDEN = list(GAPPS_HIDDEN)

# The installer and the System updates app tell the edition by folders (pc-installd source.c FLAVOR_MARKS): with the
# Google apps over it the system is still the microG edition, so it keeps getting the microG update. This folder
# marks that, and holds the manifest for anyone who looks.
GOOGLE_APPS_MARK = "system/product/etc/pc-addons/google-apps/addon.json"

GOOGLE_APPS_DESCRIPTION = {
    "en": "Google Play services, the Play Store, Chrome and the other Google apps of the Google apps edition. Replaces microG and includes the Chrome add-on. Restart to finish.",
    "pt": "Serviços do Google Play, a Play Store, o Chrome e os outros apps do Google da edição com os apps do Google. Substitui o microG e inclui o add-on do Chrome. Reinicie para concluir.",
    "zh": "Google 应用版包含的 Google Play 服务、Play 商店、Chrome 及其他 Google 应用。将替换 microG 并包含 Chrome 附加组件。重启后完成安装。",
}


def none_entries():
    """(files to add, paths to hide) of the add-on without Google services."""
    return [], list(MICROG_PATHS)


def google_entries(reference):
    """(files to add, paths to hide) of the Google add-on: Google's files taken from reference, the edition's
    own from this tree."""
    sources = [(Path(reference) / source, dest) for source, dest in GOOGLE_FILES]
    sources += [(DEVICE / source, dest) for source, dest in EDITION_FILES]
    missing = [path for path, _ in sources if not path.is_file()]
    if missing:
        raise FileNotFoundError(missing[0])
    return sources, list(GAPPS_HIDDEN)


def google_apps_entries(reference):
    """(files to add, paths to hide) of the google-apps add-on: the Google apps edition's files, Google's
    taken from reference and the edition's own from this tree."""
    sources = [(Path(reference) / source, dest) for source, dest in GOOGLE_FILES if dest in GOOGLE_APPS_DESTS]
    sources += [(DEVICE / source, dest) for source, dest in EDITION_FILES]
    missing = [path for path, _ in sources if not path.is_file()]
    if missing:
        raise FileNotFoundError(missing[0])
    return sources, list(GOOGLE_APPS_HIDDEN)


def addon_manifest(name, version=None, build=None):
    manifest = {"format": FORMAT, "name": name, "title": TITLES[name], "android": ANDROID, "arch": ARCH}
    if name == "google-apps":
        manifest["description"] = GOOGLE_APPS_DESCRIPTION
    if version:
        manifest["version"] = version
    # The system it was made and checked for (ro.system.build.date.utc): an update that brings the add-on along
    # (the Google apps edition moving to the microG update) takes only the one made for its own build.
    if build:
        manifest["build"] = build
    return manifest


def _stage(staging, files, hidden, texts=()):
    for source, dest in files:
        (staging / dest).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, staging / dest)
    for dest, text in texts:
        (staging / dest).parent.mkdir(parents=True, exist_ok=True)
        (staging / dest).write_text(text)
    for path in hidden:
        (staging / path).parent.mkdir(parents=True, exist_ok=True)


def _debugfs_commands(staging, hidden):
    """Owner, mode and SELinux label of every staged entry (as the build sets them), then the whiteouts."""
    commands = []
    for entry in sorted(staging.rglob("*")):
        path = "/" + entry.relative_to(staging).as_posix()
        mode = "040755" if entry.is_dir() else "0100644"
        commands += [f"sif {path} uid 0", f"sif {path} gid 0", f"sif {path} mode {mode}",
                     f'ea_set {path} security.selinux "{LABEL}"']
    for path in hidden:  # debugfs' mknod only takes a name in the current directory
        parent, name = path.rsplit("/", 1)
        commands += [f"cd /{parent}", f"mknod {name} c 0 0", "cd /"]
    return commands


def build_image(image, files, hidden, texts=()):
    """An ext4 image with files (source, path), text files (path, content) and whiteouts at the hidden paths."""
    image = Path(image)
    with tempfile.TemporaryDirectory() as tmp:
        staging = Path(tmp) / "root"
        staging.mkdir()
        _stage(staging, files, hidden, texts)
        payload = sum(f.stat().st_size for f in staging.rglob("*") if f.is_file())
        size_kb = payload * 11 // 10 // 1024 + 16 * 1024
        image.unlink(missing_ok=True)
        subprocess.run(["mke2fs", "-q", "-t", "ext4", "-O", "^has_journal", "-d", str(staging),
                        str(image), f"{size_kb}K"], check=True)
        commands = Path(tmp) / "commands"
        commands.write_text("\n".join(_debugfs_commands(staging, hidden)) + "\n")
        subprocess.run(["debugfs", "-w", "-f", str(commands), str(image)], check=True,
                       capture_output=True)
    subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)


def write_zip(out, image, manifest):
    with zipfile.ZipFile(out, "w", zipfile.ZIP_STORED) as z:
        z.write(image, "addon.img")
        z.writestr("addon.json", json.dumps(manifest, indent=2) + "\n")


ENTRIES = {"google": google_entries, "google-apps": google_apps_entries, "none": lambda _reference: none_entries()}
ENTRIES_NEEDING_REFERENCE = ("google", "google-apps")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("name", choices=sorted(TITLES))
    ap.add_argument("--from", dest="reference", type=Path,
                    help="product/ and system_ext/ of a Google image (google only)")
    ap.add_argument("--version", help="the add-on's version, what the System updates app compares (google-apps)")
    ap.add_argument("--build", help="ro.system.build.date.utc of the system the add-on is made for (google-apps)")
    ap.add_argument("-o", "--out", type=Path, required=True)
    a = ap.parse_args()
    if a.build and not a.build.isdigit():
        ap.error("--build is ro.system.build.date.utc, digits only")
    if a.name in ENTRIES_NEEDING_REFERENCE and not a.reference:
        ap.error(f"{a.name} needs --from")
    if a.name == "google-apps" and not a.version:
        ap.error("google-apps needs --version")
    files, hidden = ENTRIES[a.name](a.reference)
    manifest = addon_manifest(a.name, a.version, a.build)
    texts = [(GOOGLE_APPS_MARK, json.dumps(manifest, indent=2) + "\n")] if a.name == "google-apps" else []
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / "addon.img"
        build_image(image, files, hidden, texts)
        write_zip(a.out, image, manifest)
    print(f"{a.out}: {a.out.stat().st_size // (1024 * 1024)} MiB")


if __name__ == "__main__":
    main()
