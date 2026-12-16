# Updates and patches

An installed system updates from one file the person downloads and picks in the "System updates" app
(PcInstaller in installed mode, also reachable from Settings > System). Two kinds of file, one format:

- **Update** (`lineage-pc-update-VERSION-FLAVOR.tar`, published on SourceForge): a whole new system, kernel
  and initrd. Replaces the system on the next boot; the previous one stays as `system.old*` with its kernel
  (`kernel.old`, `initrd.old.img`) behind the GRUB entry "previous system". When the new system does not finish
  starting twice in a row, GRUB starts the previous one by itself and the System updates app offers to try again or
  keep it (the start check: PcInstaller's README, "The start check").
- **Patch** (`lineage-pc-patch-NAME.tar`, published on GitHub for an issue): a few files laid over the
  system (an overlay image), and optionally a kernel and/or initrd. Made for one build: it applies only to
  the build it names (`build`, the system's `ro.system.build.date.utc`). An update removes every patch (their fixes are in the new base).

## The package file

A POSIX ustar tar. Members, in this order:

1. `manifest.json`
2. `manifest.sig`: RSA-SHA256 (PKCS#1 v1.5) signature of the exact bytes of `manifest.json`, made with the
   builder's Secure Boot key (`$PC_SECUREBOOT_KEYS/pc-secureboot.key`). It is verified with the builder's
   certificate that every install has on the ESP: `EFI/LineageOS/ENROLL_THIS_KEY_IN_MOKMANAGER.der`
   (written by pc-installd, `efifiles.c`). A package signed by another key is refused.
3. The files the manifest lists, in its order.

`manifest.json`:

```json
{
  "format": 1,
  "type": "update",                    // "update" or "patch"
  "version": "20261127-1200",          // update: the build's stamp; patch: the patch's own version
  "name": "",                          // patch: short id, [a-z0-9-]+, also its file name in patches/
  "description": "",                   // patch: one line for the app (English)
  "flavor": "gapps",                   // update only: gapps, microg or none (no Google services)
  "build": "1795757098",               // update: the new system's ro.system.build.date.utc
                                       // patch: the build (ro.system.build.date.utc) it applies to
  "fingerprint": "...",                // ro.system.build.fingerprint, shown only (the same for every
                                       // build of a tree: it does not tell builds apart)
  "files": [
    {"name": "kernel", "role": "kernel", "size": 0, "sha256": "..."},
    {"name": "initrd.img", "role": "initrd", "size": 0, "sha256": "..."},
    {"name": "system.img.zst", "role": "system", "size": 0, "sha256": "...",
     "image_size": 0, "image_sha256": "..."},             // update: zstd of the raw ext4 system.img
    {"name": "overlay.img.zst", "role": "overlay", "size": 0, "sha256": "...",
     "image_size": 0, "image_sha256": "..."},              // patch: zstd of an ext4 image
    {"name": "bootloader.tar", "role": "bootloader", "size": 0, "sha256": "..."}
                                                           // optional, update or patch: the ESP's loaders
  ]
}
```

The `bootloader` member is a ustar of exactly `shimx64.efi`, `mmx64.efi`, `grubx64.efi` and
`ENROLL_THIS_KEY_IN_MOKMANAGER.der` (`make_update.py ... --bootloader`, last in the list). Installers up to
20261208-0310 do not know the role and refuse the package as `bad_package`, so a package with it is only for installs
whose installer has it (see "The loaders on the ESP").

`size`/`sha256` describe the member as stored in the tar; `image_size`/`image_sha256` the decompressed
image (system or overlay). An update has exactly kernel, initrd and system; a patch has an overlay and/or a kernel
and/or an initrd.

`image_size` is never an exact multiple of 256 KiB: the installers up to 20261201 refuse such a package as damaged
(fixed in PcInstaller df48a0d). `make_update.py` grows an overlay by one block and refuses a system image of that
size; grow it (`truncate -s +4K`, `resize2fs`) before making both the ISO and the update.

The overlay image's root mirrors the Android root: a file at `system/vendor/bin/hw/x` replaces
`/system/vendor/bin/hw/x` (and `/vendor/bin/hw/x`). A patch that brings a kernel also brings that kernel's
modules (`system/vendor/lib/modules/...`).

A character device 0/0 in the overlay is an overlayfs whiteout: it hides the base's file or folder of the same
path (`make_update.py patch --remove system/product/app/Jelly`). The patches are lower layers, so a whiteout
only hides what is below it.

The installed flavor: `microg` when the running system has the google-apps add-on's folder
(`product/etc/pc-addons/google-apps`), `gapps` when it has the Play Store (`Phonesky`), `microg` when it has microG's
GmsCore without it, `none` otherwise. An update of another flavor is refused, except the case below.

## One update for every edition (from the release after 20261216-1540)

There is one OTA, the microG edition. `updates.json` has it under `system`, which only updaters from 20261216-1540 on
read:

```json
"system": {
  "version": "20261217-1200", "build": "1797...", "url": "https://download.capivapp.com.br/OTA/...-microg.tar",
  "size": 0, "sha256": "...",
  "flavor": "microg",                       // the OTA's edition: installs of it take it alone
  "requires": {"gapps": "google-apps"}      // another edition takes it only with this add-on
},
"addons": [{"name": "google-apps", "build": "1797...", "flavors": ["microg"], ...}]
```

The per-edition `updates` object stays frozen at 20261216-1540 (the cut-off): updaters before it read only that, update
up to the cut-off, and continue from there with the new rule. No bridge package.

A Google apps edition install is offered `system` only when the list has the `google-apps` add-on with the same
`build`. The app checks that both files fit in its download folder, downloads the OTA and then the add-on, and sends
both on one `APPLY_PACKAGE` (two descriptors). pc-installd accepts the microG update on a `gapps` system only then, after
checking that the add-on's `addon.json` `build` is the manifest's `build` (`wrong_base`). The room checked is the
update's plus the add-on image. The add-on is copied as `addons/<NN>-google-apps.img.tmp` (pc-init reads only `.img`)
after the package; right after `system.new*` is staged it is renamed into place. A failure at any point removes the
staged files and the copy, so the install keeps starting the old system unchanged. The new system's first start has the
add-on, and from then on the install is `microg` with the add-on: the OTA alone, and add-on updates in Add-ons. When GRUB
falls back to the previous system (the Google apps edition), the add-on is laid over it too; it hides only microG
(absent there) and carries the same Google apps, so that system still starts.

## The install folder (`<partition>/<pc.src>/`)

| Path | Written by | Meaning |
| --- | --- | --- |
| `system.new.img` or `system.new/` | pc-installd (update) | the update, complete; written as `*.tmp` then renamed |
| `update-locale` | pc-installd (update) | the app's language (`pt-BR`, `en`...) for the boot screen |
| `system.old.img` / `system.old/` | pc-init | the previous system, after the boot that applied an update |
| `kernel.old`, `initrd.old.img` | pc-installd | the kernel/initrd before the last update or kernel patch |
| `boot/` | pc-installd (update, patch) | the last `bootloader` member kept as it came (shim, MokManager, GRUB, `.der`; only the latest copy), so "Reinstall startup menu" can put the loaders back |
| `patches/NAME.img` | pc-installd (patch) | a patch's overlay image |
| `patches/NAME.json` | pc-installd (patch) | that patch's manifest, plus `"replaced_kernel"`/`"replaced_initrd"` |

pc-init lays `patches/*.img` (name order, the first on top) over the add-ons and the system, except a patch whose
`NAME.json` names another build than the system's `ro.system.build.date.utc`: that one stays on disk and is left out
(#232). The previous system never gets the patches, and pc-installd refuses a patch while it runs (`wrong_base`): the
patch would land on the newer system. On the boot
after an update it shows the update screen while it renames `system.new*` into place (`pc_init.c`,
`apply_staged_update`).

## The loaders on the ESP

Updates replace the system, never the GRUB on the ESP, so an install keeps the GRUB it was made with (an old one has
no `loadenv`, no fonts, no theme: #200, #203). A package with the `bootloader` member makes pc-installd refresh
`EFI/LineageOS` (and `EFI/BOOT` when it holds our loader) right after the update is committed, on every ESP with our
menu:

1. nothing is touched unless `EFI/LineageOS` has our `grubx64.efi` and `.der`; other systems' files are never read or
   written;
2. the member's `.der` must equal the one on the ESP (the key enrolled in the firmware): another key leaves the ESP as
   it is, because that GRUB would not start;
3. shim, MokManager and GRUB must be x86-64 PE files with a certificate table;
4. each file that differs is written to `NAME.tmp`, read back, renamed over the old one; the old one is kept in
   `EFI/LineageOS/backup/` (`BOOT-` prefix for EFI/BOOT); a failure puts every replaced file back;
5. `grub.cfg` is rebuilt afterwards from what the GRUB can do, read from its binary: `save_env` (remember the last
   choice), `fonts/pc-<px>.pf2` (text size) and `theme/icons/lineage.png` (theme).

The result is `loaders=` in the final `OK` of `APPLY_PACKAGE`; the update stands whatever it is.

Rolling it out: a package with the member is refused by the installers up to 20261208-0310. First a package that
those installers accept (an update without `--bootloader`, or a patch made for 0310 whose overlay brings the new
`pc-installd` and PcInstaller), then the packages with `--bootloader`. A fresh install from an ISO already has the new
GRUB: the installer copies it from the live folder.

## The protocol (app <-> pc-installd)

Same line protocol as the rest (`installd/src/proto.h`). A command that reads a package carries the
package's file descriptor with the line: the app sends it with `SCM_RIGHTS` on the same `sendmsg` as the
line (`LocalSocket.setFileDescriptorsForSend`). Only on an installed system (not live): elsewhere
`not_installed`.

| Command | Fields | Reply |
| --- | --- | --- |
| `PACKAGE_INFO` (+fd) | | `OK type= version= name= description= flavor= build= current_build= current_flavor= kernel=0/1 initrd=0/1 system=0/1 overlay=0/1 bootloader=0/1 size=` |
| `APPLY_PACKAGE` (+fd, +fd) | `locale=` | progress lines as `INSTALL` sends them, then `OK reboot=1` (+ `loaders=` when the package carried the `bootloader` member); the optional second descriptor, with an update, is the add-on zip that goes in with it (above) |
| `PATCHES` | | one `PATCH name= version= description= kernel=0/1 initrd=0/1` line each, then `OK` |
| `REMOVE_PATCH` | `name=` | `OK reboot=1` (restores `kernel.old`/`initrd.old.img` when that patch replaced them) |

Errors (`ERR` lines, as the rest of the protocol): `not_installed`, `bad_package` (not a tar, missing or extra members, a size or
sha256 that does not match), `bad_signature`, `no_certificate` (no `.der` on the ESP), `wrong_flavor`,
`wrong_base` (a patch for another build: its `build` is not the running system's
`ro.system.build.date.utc`), `no_room`, `io`.
