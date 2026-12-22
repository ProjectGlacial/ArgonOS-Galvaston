#!/usr/bin/env python3
"""Build the live/installer ISO (BIOS and UEFI with Secure Boot, also bootable when written to a USB stick).

  build_iso.py OUT.iso [--kernel BZIMAGE] [--system SYSTEM_IMG]

The ISO holds the install folder /lineage (kernel, initrd.img with pc-init, system.img, install-live.id,
grubx64.efi: the GRUB the installer puts on the ESP, shimx64.efi and mmx64.efi for the installer too,
ENROLL_THIS_KEY_IN_MOKMANAGER.der and SECURE_BOOT.txt, and grub-pc/: boot.img, core.img and the i386-pc
modules it writes to a BIOS disk) and a GRUB menu that boots it live: user data stays in RAM (pc.live=1), or
with the persistent entry in LineageOS/userdata.img on the stick (pc.persist=1).

UEFI boots shim (signed by Microsoft) from the EFI system partition image efi.img; shim starts our GRUB,
which, like the kernel, is signed with the builder's key ($PC_SECUREBOOT_KEYS, secureboot/make_keys.sh).
Until that key is enrolled, shim opens MokManager, where the user enrolls the .der from efi.img once.
BIOS boots GRUB's El Torito image, also from a USB stick through GRUB's hybrid MBR.

Defaults come from the Lineage tree: out/kernel-pc (kernel/build_kernel.sh), out/target/product/pc_x86_64/
system.img and out/secureboot/shim ($PC_SHIM_DIR, secureboot/fetch_shim.sh).
"""
import argparse
import gzip
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[3]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / 'secureboot'))
from grub_theme import FONT_FAMILY, THEME_DIR, write_theme  # noqa: E402
from secureboot import (HELP_NAME, HELP_TEXT, ISO_ESP_FILES, LIVE_FOLDER_FILES,  # noqa: E402
                        esp_image_bytes, find_revoked, parse_sbat_level, require_keys, require_shim, sbat_csv,
                        sbsign_args, sbverify_args)

FOLDER = 'lineage'
LIVE_ID = 'live'
VOLUME_ID = 'LINEAGE_PC'

# The installed system's GRUB: loaded by shim from EFI/LineageOS on the ESP, it reads grub.cfg there
# (written by pc-installd) and must read every file system an install folder may live on. Under Secure
# Boot GRUB loads no module from disk, so every command its menus use is built in. sleep: the start check's message
# (an update that did not start, pc-installd's grubcfg.h) stays on screen; pc-installd only writes it for a GRUB
# that has it.
INSTALL_GRUB_PREFIX = '/EFI/LineageOS'
BASE_GRUB_MODULES = ('part_gpt', 'part_msdos', 'fat', 'ext2', 'f2fs', 'btrfs', 'ntfs', 'exfat', 'iso9660',
                        'search', 'search_fs_file', 'search_fs_uuid', 'normal', 'linux', 'configfile', 'echo',
                        'test', 'all_video', 'efi_gop', 'gfxterm', 'font', 'gzio', 'xzio', 'zstd', 'reboot',
                        'halt', 'chain', 'efifwsetup', 'loadenv', 'sleep')
# The installed GRUB also carries the menu's fonts in a memdisk (a tar built into the image): Secure Boot refuses a
# font read from the disk, but the image is signed, so what is inside it loads (#203).
INSTALL_GRUB_MODULES = BASE_GRUB_MODULES + ('memdisk', 'tar', 'gfxmenu', 'png')
# The live ISO's GRUB for UEFI: the same without the fonts, plus cat for the Secure Boot help entry.
ISO_GRUB_PREFIX = '/boot/grub'
ISO_GRUB_MODULES = BASE_GRUB_MODULES + ('cat', 'search_label')

# The menu's text sizes in pixels (pc-installd's GRUB_FONT_SIZES, installd/src/bootfiles.c), made from a font in
# this tree. Only these ranges: Basic Latin and Latin-1 up to Latin Extended-B keep each file small. The member
# names in the memdisk, fonts/pc-<px>.pf2, are also how pc-installd tells that a GRUB on the ESP has them.
GRUB_FONT_SIZES = (16, 24, 32, 40)
GRUB_FONT_RANGES = '0x20-0x7e,0xa0-0x24f'
GRUB_FONT_SOURCE = Path('external/roboto-fonts/RobotoStatic-Regular.ttf')
GRUB_FONT_DIR = 'fonts'
# The capybara of the theme (grub_theme.py): the boot screen's art.
GRUB_THEME_LOGO = Path('device/pc/pc_x86_64/bootlog/logo.png')

# The installed system's GRUB for BIOS: pc-installd writes boot.img to sector 0 and core.img before the
# first partition. core.img only finds /pc-grub/grub.cfg (the menu pc-installd keeps) and loads every other
# module from /pc-grub/i386-pc, so it stays small enough for the usual 1 MiB gap.
BIOS_GRUB_DIR = 'grub-pc'
BIOS_GRUB_PREFIX = '/pc-grub'
BIOS_GRUB_LIB = Path('/usr/lib/grub/i386-pc')
BIOS_CORE_MODULES = ('biosdisk', 'part_msdos', 'part_gpt', 'fat', 'exfat', 'ntfs', 'ext2', 'f2fs', 'btrfs', 'search',
                     'search_fs_file')
# The live ISO's GRUB for BIOS, as grub2-mkrescue makes it: an El Torito image that loads its modules from
# /boot/grub/i386-pc, and GRUB's hybrid MBR so a USB stick boots it too.
BIOS_ELTORITO = 'boot/grub/i386-pc/eltorito.img'
BIOS_HYBRID_MBR = BIOS_GRUB_LIB / 'boot_hybrid.img'
SPARSE_MAGIC = bytes.fromhex('3aff26ed')

# Arguments every boot needs; androidboot.selinux=permissive until the vendor policy is complete.
# printk.devkmsg=on: init and apexd log to the kernel before logd runs, and the rate limit dropped the
# lines that said why a boot stopped.
BASE_CMDLINE = ('androidboot.hardware=pc androidboot.selinux=permissive firmware_class.path=/vendor/firmware '
                'console=tty0 loglevel=4 printk.devkmsg=on')

# (title, extra kernel arguments)
# pc.id=live: pc-init only accepts a folder holding install-live.id, so an installed system on the same
# computer (same folder name) is never booted as the live one.
BOOT_ENTRIES = (
    ('LineageOS', f'pc.live=1 pc.id={LIVE_ID} quiet'),
    # Apps, settings and files kept on the stick in LineageOS/userdata.img; the first boot asks its size.
    ('LineageOS (persistent: keep data on the USB stick)', f'pc.live=1 pc.id={LIVE_ID} pc.persist=1 quiet'),
    ('LineageOS (safe graphics)', f'pc.live=1 pc.id={LIVE_ID} nomodeset'),
    # Laptops with an NVIDIA card next to the integrated GPU: NVIDIA is not supported yet, and with
    # nouveau on it the system could start on that card and keep restarting its graphics.
    ('LineageOS (NVIDIA)', f'pc.live=1 pc.id={LIVE_ID} nouveau.modeset=0 quiet'),
    # Experimental, MacBooks with a Radeon: the panel goes to the integrated GPU and the Radeon is switched off.
    # Off by default: on a MacBookPro11,5 it left the screen black (#189).
    ('LineageOS (MacBook: Intel GPU, experimental)', f'pc.live=1 pc.id={LIVE_ID} apple_gmux.igd=1 quiet'),
    # KernelSU's root: pc-init loads its module (kernel/build_kernelsu.sh) only with pc.ksu=1 (or Settings' switch
    # on an install); every other entry starts without it. Off by default since it killed init on Intel CPUs with
    # IBT (#494).
    ('LineageOS (KernelSU)', f'pc.live=1 pc.id={LIVE_ID} pc.ksu=1 quiet'),
    ('LineageOS (debug: serial console, kernel log)',
     f'pc.live=1 pc.id={LIVE_ID} loglevel=7 8250.nr_uarts=4 console=ttyS0,115200'),
    # A PC without serial port: adb over the network (TCP 5555) from boot, without Settings.
    ('LineageOS (debug: adb over network)', f'pc.live=1 pc.id={LIVE_ID} androidboot.pc.adb=1'),
)
HELP_ENTRY = 'Secure Boot: help (ajuda)'


def kernel_cmdline(folder, extra):
    return ' '.join(filter(None, [BASE_CMDLINE, f'pc.src={folder}', extra]))


def grub_cfg(folder, extra_args=''):
    menu = ''.join(
        f'menuentry "{title}" {{\n'
        f'    linux /{folder}/kernel {kernel_cmdline(folder, " ".join(filter(None, [extra, extra_args])))}\n'
        f'    initrd /{folder}/initrd.img\n'
        f'}}\n\n'
        for title, extra in BOOT_ENTRIES)
    help_entry = f'menuentry "{HELP_ENTRY}" {{\n    cat /{folder}/{HELP_NAME}\n}}\n'
    return 'set timeout=5\nset default=0\n\n' + menu + help_entry


def loopback_cfg(folder):
    """boot/grub/loopback.cfg: the menu for loaders that boot the ISO as a file (Ventoy's GRUB2 mode and
    others set ${iso_path}); pc-init finds that file through iso-scan/filename=."""
    return grub_cfg(folder, 'iso-scan/filename=${iso_path}')


def live_id_file(folder):
    return f'{folder}/install-{LIVE_ID}.id'


# With a memdisk, GRUB takes (memdisk) as its root and (memdisk)/boot/grub as its prefix, whatever -p says, and
# never reads the ESP's menu. This embedded config finds our folder on the disks first.
INSTALL_GRUB_EARLY = f"""search --no-floppy --file --set=root {INSTALL_GRUB_PREFIX}/grub.cfg
set prefix=($root){INSTALL_GRUB_PREFIX}
"""


def write_install_early_cfg(work):
    early = Path(work) / 'install-early.cfg'
    early.write_text(INSTALL_GRUB_EARLY)
    return early


def grub_mkimage_args(out, sbat, memdisk=None, early=None):
    memory = ['-m', str(memdisk)] if memdisk else []
    config = ['-c', str(early)] if early else []
    return ['grub2-mkimage', '-O', 'x86_64-efi', '--sbat', str(sbat), '-p', INSTALL_GRUB_PREFIX, *memory, *config,
            '-o', str(out), *INSTALL_GRUB_MODULES]


def grub_font_name(size):
    return f'{GRUB_FONT_DIR}/pc-{size}.pf2'


def grub_mkfont_args(out, size, source):
    return ['grub2-mkfont', '-s', str(size), '-r', GRUB_FONT_RANGES, '-n', FONT_FAMILY, '-o', str(out),
            str(source)]


def build_font_memdisk(work, source=None, logo=None):
    """menu.tar for grub2-mkimage -m: the pf2 files of GRUB_FONT_SIZES as fonts/pc-<px>.pf2 and the theme
    (theme/pc-<px>.txt, its pictures and icons: grub_theme.py)."""
    source = source or TOP / GRUB_FONT_SOURCE
    logo = logo or TOP / GRUB_THEME_LOGO
    for need in (source, logo):
        if not need.exists():
            raise SystemExit(f'missing {need}: the startup menu needs it')
    staged = work / 'memdisk'
    (staged / GRUB_FONT_DIR).mkdir(parents=True)
    for size in GRUB_FONT_SIZES:
        subprocess.run(grub_mkfont_args(staged / grub_font_name(size), size, source), check=True, capture_output=True)
    write_theme(staged / THEME_DIR, logo, GRUB_FONT_SIZES)
    out = work / 'menu.tar'
    with tarfile.open(out, 'w', format=tarfile.USTAR_FORMAT) as tar:
        for path in sorted(p for p in staged.rglob('*') if p.is_file()):
            info = tar.gettarinfo(str(path), arcname=str(path.relative_to(staged)))
            info.uid = info.gid = 0
            info.uname = info.gname = ''
            with open(path, 'rb') as f:
                tar.addfile(info, f)
    shutil.rmtree(staged)
    return out


# ---- the live ISO's own GRUB ---------------------------------------------------------------------------

def make_stamp(when):
    """xorriso's --modification-date: it also becomes the ISO's UUID, which the UEFI GRUB searches for."""
    return when.strftime('%Y%m%d%H%M%S') + '00'


def iso_uuid(stamp):
    return '-'.join([stamp[0:4], *(stamp[i:i + 2] for i in range(4, 16, 2))])


def iso_grub_early_cfg(uuid):
    """A stick with the ISO's files copied to it (Rufus's ISO mode) has another UUID: its own file finds it.
    The UUID comes last, so the ISO itself wins; there is no "if" before normal mode."""
    return (f'search --no-floppy --set=root --file /{live_id_file(FOLDER)}\n'
            f'search --no-floppy --set=root --fs-uuid {uuid}\n'
            f'set prefix=($root){ISO_GRUB_PREFIX}\n')


def iso_grub_mkimage_args(out, sbat, early_cfg):
    return ['grub2-mkimage', '-O', 'x86_64-efi', '--sbat', str(sbat), '-p', ISO_GRUB_PREFIX, '-c', str(early_cfg),
            '-o', str(out), *ISO_GRUB_MODULES]


def bios_eltorito_args(out):
    return ['grub2-mkimage', '-O', 'i386-pc-eltorito', '-p', ISO_GRUB_PREFIX, '-o', str(out), 'biosdisk', 'iso9660']


def esp_image_commands(image, size, files):
    """mtools commands that make the FAT image and put each (destination, source) file in it."""
    dirs = sorted({str(parent) for dest, _ in files for parent in Path(dest).parents if str(parent) != '.'})
    make_dirs = [['mmd', '-i', str(image), *(f'::/{d}' for d in dirs)]] if dirs else []
    return [['mkfs.vfat', '-C', '-n', VOLUME_ID, str(image), str(size // 1024)], *make_dirs,
            *(['mcopy', '-i', str(image), str(src), f'::/{dest}'] for dest, src in files)]


def xorriso_args(out, tree, stamp):
    return ['xorriso', '-as', 'mkisofs', '-graft-points', f'--modification-date={stamp}',
            '-b', BIOS_ELTORITO, '-no-emul-boot', '-boot-load-size', '4', '-boot-info-table', '--grub2-boot-info',
            '--grub2-mbr', str(BIOS_HYBRID_MBR),
            '--efi-boot', 'efi.img', '-efi-boot-part', '--efi-boot-image', '--protective-msdos-label',
            '-r', '-iso-level', '3', '-volid', VOLUME_ID, '-o', str(out), str(tree)]


# ---- BIOS GRUB -----------------------------------------------------------------------------------------

def bios_early_cfg():
    return (f'search --no-floppy --set=root --file {BIOS_GRUB_PREFIX}/grub.cfg\n'
            f'set prefix=($root){BIOS_GRUB_PREFIX}\n')


def grub_bios_mkimage_args(out, early_cfg):
    return ['grub2-mkimage', '-O', 'i386-pc', '-p', BIOS_GRUB_PREFIX, '-c', str(early_cfg), '-o', str(out),
            *BIOS_CORE_MODULES]


def copy_bios_modules(out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    for module in [*BIOS_GRUB_LIB.glob('*.mod'), *BIOS_GRUB_LIB.glob('*.lst')]:
        shutil.copy(module, out_dir)


def build_bios_grub(out_dir, work):
    """grub-pc/: core.img, boot.img and the modules core.img loads from /pc-grub/i386-pc."""
    early = work / 'bios-early.cfg'
    early.write_text(bios_early_cfg())
    copy_bios_modules(out_dir / 'i386-pc')
    subprocess.run(grub_bios_mkimage_args(out_dir / 'core.img', early), check=True)
    shutil.copy(BIOS_GRUB_LIB / 'boot.img', out_dir / 'boot.img')


def build_bios_eltorito(tree):
    copy_bios_modules(tree / 'boot/grub/i386-pc')
    subprocess.run(bios_eltorito_args(tree / BIOS_ELTORITO), check=True)


# ---- Secure Boot ---------------------------------------------------------------------------------------

def grub_package_version():
    """Fedora's grub2 version-release (the modules grub2-mkimage builds from), for the SBAT vendor lines."""
    rpm = subprocess.run(['rpm', '-q', '--qf', '%{VERSION}-%{RELEASE}', 'grub2-efi-x64-modules'],
                         capture_output=True, text=True)
    return rpm.stdout.strip() if rpm.returncode == 0 else '2.12'


def read_sbat_level(shim, work):
    section = work / 'sbatlevel.bin'
    subprocess.run(['objcopy', '-O', 'binary', '--only-section=.sbatlevel', str(shim), str(section)], check=True)
    return parse_sbat_level(section.read_bytes().replace(b'\0', b'\n').decode('ascii', 'replace'))


def write_sbat(out, shim, work):
    csv = sbat_csv(grub_package_version())
    revoked = find_revoked(csv, read_sbat_level(shim, work))
    if revoked:
        raise SystemExit(f'{shim} revokes this GRUB ({", ".join(revoked)}): update grub2 and the SBAT lines in '
                         'secureboot/secureboot.py')
    out.write_text(csv)


def sign(keys, src, out):
    subprocess.run(sbsign_args(keys, src, out), check=True, capture_output=True)
    subprocess.run(sbverify_args(keys, out), check=True, capture_output=True)


def build_install_grub(keys, shim, out, work):
    """The installed system's GRUB, with its fonts, SBAT and signed (also what an update carries)."""
    sbat = work / 'sbat.csv'
    write_sbat(sbat, shim, work)
    subprocess.run(grub_mkimage_args(work / 'install-grub.efi', sbat, build_font_memdisk(work),
                                     write_install_early_cfg(work)), check=True)
    sign(keys, work / 'install-grub.efi', out)


def build_signed_grubs(keys, shim, tree, work, uuid):
    """The installer's GRUB in the live folder and the ISO's own GRUB, both with SBAT and signed."""
    sbat = work / 'sbat.csv'
    write_sbat(sbat, shim, work)
    early = work / 'iso-early.cfg'
    early.write_text(iso_grub_early_cfg(uuid))
    subprocess.run(iso_grub_mkimage_args(work / 'iso-grub.efi', sbat, early), check=True)
    build_install_grub(keys, shim, tree / FOLDER / 'grubx64.efi', work)
    sign(keys, work / 'iso-grub.efi', work / 'iso-grubx64.efi')
    return work / 'iso-grubx64.efi'


def build_esp_image(sources, image):
    files = [(dest, sources[role]) for dest, role in ISO_ESP_FILES]
    size = esp_image_bytes([src.stat().st_size for _, src in files])
    for command in esp_image_commands(image, size, files):
        subprocess.run(command, check=True, capture_output=True)


def copy_esp_files(sources, tree):
    """The EFI partition's files in the ISO itself too: Rufus's ISO mode copies files, not efi.img."""
    for dest, role in ISO_ESP_FILES:
        (tree / dest).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(sources[role], tree / dest)


def build_secure_boot(keys, shim, tree, work, uuid):
    """Signed GRUBs, shim, MokManager, the builder's key and its help in the live folder, in efi.img and in
    the ISO's own EFI folder."""
    sources = {**shim, 'der': keys['der'], 'help': work / HELP_NAME,
               'iso_grub': build_signed_grubs(keys, shim['shim'], tree, work, uuid)}
    sources['help'].write_text(HELP_TEXT)
    for name, role in LIVE_FOLDER_FILES:
        shutil.copy(sources[role], tree / FOLDER / name)
    build_esp_image(sources, tree / 'efi.img')
    copy_esp_files(sources, tree)


# ---- the rest ------------------------------------------------------------------------------------------

def is_android_sparse(image):
    with open(image, 'rb') as f:
        return f.read(4) == SPARSE_MAGIC


EROFS_MAGIC = bytes.fromhex('e2e1f5e0')
IMAGE_MODULES = '/system/vendor/lib/modules'


def image_module_names(image):
    """The .ko files in the image's /system/vendor/lib/modules (an EROFS or an ext4 image)."""
    with open(image, 'rb') as f:
        f.seek(1024)
        is_erofs = f.read(4) == EROFS_MAGIC
    if is_erofs:
        listing = subprocess.run(['dump.erofs', '--ls', f'--path={IMAGE_MODULES}', str(image)],
                                 text=True, capture_output=True, check=True).stdout
        return {line.split()[-1] for line in listing.splitlines() if line.strip().endswith('.ko')}
    listing = subprocess.run(['debugfs', '-R', f'ls -p {IMAGE_MODULES}', str(image)],
                             text=True, capture_output=True, check=True).stdout
    return {line.split('/')[5] for line in listing.splitlines() if line.count('/') >= 6 and line.split('/')[5].endswith('.ko')}


def require_modules_of_kernel(kernel, system):
    """The kernel and the modules in system.img come from different build steps. A kernel rebuilt after the
    system image, with other options (CIFS built in took arc4 into the kernel), sits beside modules it cannot
    load: libarc4.ko stopped iwlmvm, and with it the Wi-Fi of the live ISO (#290)."""
    built = kernel.parents[3] / 'modules-install/lib/modules'
    releases = sorted(built.glob('*')) if built.is_dir() else []
    if not releases:
        return
    wanted = {path.name for path in releases[0].rglob('*.ko')}
    have = image_module_names(system)
    if have == wanted:
        return
    raise SystemExit(f'{system} has other kernel modules than the kernel build ({kernel}). '
                     f'Only in the image: {", ".join(sorted(have - wanted)) or "none"}. '
                     f'Only in the kernel build: {", ".join(sorted(wanted - have)) or "none"}. '
                     'Build the system image again (m systemimage) before the ISO.')


# The persistent data's template (pc-init's PERSIST_TEMPLATE): an empty ext4 of this size that pc-init
# grows online to the size the user picks. 4 KiB blocks and the usual inode ratio, so the inode tables
# stay in proportion once it grows.
PERSIST_TEMPLATE = 'persist/userdata.pcx'
PERSIST_FS_BYTES = 256 << 20
PERSIST_BLOCK = 4096
PERSIST_RECORD_MAX = 1 << 20
# /metadata of an install on FAT, exFAT or NTFS (pc-init's METADATA_TEMPLATE): pc-init makes metadata.img from it, at
# this size, when the install folder has none (#410). Pixels have 16 MB of /metadata.
METADATA_TEMPLATE = 'persist/metadata.pcx'
METADATA_FS_BYTES = 64 << 20


def ext4_template(work, size, options):
    """A template's bytes: b'PCX1', the size (u64), then (offset u64, length u32, bytes) for each run of
    non-zero blocks, up to a zero length. pc-init writes the records into a new file and leaves the rest
    as zeros."""
    img = work / 'template.ext4'
    with open(img, 'wb') as f:
        f.truncate(size)
    subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext4', '-b', str(PERSIST_BLOCK), '-i', '16384', '-I', '256',
                    *options, '-E', 'lazy_itable_init=1,lazy_journal_init=1', str(img)], check=True)
    data = img.read_bytes()
    img.unlink()
    zero = bytes(PERSIST_BLOCK)
    out = [b'PCX1', struct.pack('<Q', size)]
    runs, start = [], None
    for off in range(0, len(data), PERSIST_BLOCK):
        is_data = data[off:off + PERSIST_BLOCK] != zero
        if start is not None and (not is_data or off - start >= PERSIST_RECORD_MAX):
            runs.append((start, off))
            start = None
        if is_data and start is None:
            start = off
    if start is not None:
        runs.append((start, len(data)))
    for begin, end in runs:
        out += [struct.pack('<QI', begin, end - begin), data[begin:end]]
    out.append(struct.pack('<QI', 0, 0))
    return b''.join(out)


def persist_template(work):
    return ext4_template(work, PERSIST_FS_BYTES, ['-L', 'data', '-O', 'encrypt'])


def metadata_template(work):
    return ext4_template(work, METADATA_FS_BYTES, ['-L', 'metadata'])


MICROCODE_PATH = 'kernel/x86/microcode'
# The early loader reads these two names from the first, uncompressed segment of the initrd.
MICROCODE_FILES = ('GenuineIntel.bin', 'AuthenticAMD.bin')


def microcode_dir():
    return Path(os.environ.get('PC_MICROCODE_DIR') or TOP / 'out/microcode')


def build_microcode(work):
    """The early microcode cpio (uncompressed newc) for the kernel's loader (#422): kernel/x86/microcode/GenuineIntel.bin
    and AuthenticAMD.bin, from kernel/fetch_microcode.sh. Without them the CPU runs the firmware's old microcode."""
    src = microcode_dir()
    missing = [name for name in MICROCODE_FILES if not (src / name).is_file()]
    if missing:
        raise SystemExit(f'missing {", ".join(str(src / name) for name in missing)} '
                         '(device/pc/pc_x86_64/kernel/fetch_microcode.sh)')
    root = work / 'microcode'
    target = root / MICROCODE_PATH
    target.mkdir(parents=True)
    for name in MICROCODE_FILES:
        shutil.copyfile(src / name, target / name)
    names = ['kernel', 'kernel/x86', MICROCODE_PATH] + [f'{MICROCODE_PATH}/{name}' for name in MICROCODE_FILES]
    return subprocess.run(['cpio', '-o', '-H', 'newc', '--quiet', '-R', '0:0'], cwd=root, input=''.join(
        f'{name}\n' for name in names).encode(), capture_output=True, check=True).stdout


def build_initrd(out, work):
    """initrd.img: the early microcode cpio (build_microcode) followed by a gzip'd newc cpio with the static pc-init as /pc-init and a one-line /init script that runs
    it, the update screen's images in /update (initrd/update_screen.py) and the templates of the persistent data and
    of metadata.img.

    /init is a script on purpose: Ventoy 1.1.19 takes any kernel whose version text holds "android.google" (the
    compiler's URL) for Android-x86 and runs `sed -i` on /init to add a line after its first one. That line goes
    after the shebang and does no harm to a script; in a binary it shifted the ELF and the boot died with
    "/init: not found".

    The microcode comes first and uncompressed on purpose: the kernel's early loader looks only at the start of the
    initrd, and the kernel unpacks the segments one after the other. GRUB, the installer and the updates handle
    initrd.img as one opaque file, so nothing else changes."""
    root = work / 'initrd'
    root.mkdir()
    (root / PERSIST_TEMPLATE).parent.mkdir()
    (root / PERSIST_TEMPLATE).write_bytes(persist_template(work))
    (root / METADATA_TEMPLATE).write_bytes(metadata_template(work))
    subprocess.run(['cc', '-static', '-O2', '-Wall', '-Wextra', '-Werror', '-o', str(root / 'pc-init'),
                    str(HERE.parent / 'initrd/pc_init.c')], check=True)
    (root / 'init').write_text('#!/pc-init\n')
    (root / 'init').chmod(0o755)
    sys.path.insert(0, str(HERE.parent / 'initrd'))
    from update_screen import write_assets  # noqa: E402 (PIL is only needed here)
    templates = [str(Path(PERSIST_TEMPLATE).parent), PERSIST_TEMPLATE, METADATA_TEMPLATE]
    names = ['init', 'pc-init', 'update'] + write_assets(root / 'update') + templates
    cpio = subprocess.run(['cpio', '-o', '-H', 'newc', '--quiet'], cwd=root, input=''.join(
        f'{name}\n' for name in names).encode(), capture_output=True, check=True).stdout
    out.write_bytes(build_microcode(work) + gzip.compress(cpio))


def main():
    product = TOP / 'out/target/product/pc_x86_64'
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('out', type=Path)
    ap.add_argument('--kernel', type=Path, default=TOP / 'out/kernel-pc/arch/x86/boot/bzImage')
    ap.add_argument('--system', type=Path, default=product / 'system.img')
    a = ap.parse_args()
    keys = require_keys(os.environ, TOP)
    shim = require_shim(os.environ, TOP)
    for need in (a.kernel, a.system):
        if not need.exists():
            raise SystemExit(f'missing {need}')
    if is_android_sparse(a.system):
        raise SystemExit(f'{a.system} is an Android sparse image; pc-init needs a raw one '
                         '(TARGET_USERIMAGES_SPARSE_EXT_DISABLED := true)')

    require_modules_of_kernel(a.kernel, a.system)
    stamp = make_stamp(datetime.now(timezone.utc))
    work = Path(tempfile.mkdtemp(prefix='pc-iso-', dir=a.out.parent))
    try:
        tree = work / 'iso'
        (tree / FOLDER).mkdir(parents=True)
        (tree / 'boot/grub').mkdir(parents=True)
        sign(keys, a.kernel, tree / FOLDER / 'kernel')
        build_initrd(tree / FOLDER / 'initrd.img', work)
        os.link(a.system, tree / FOLDER / 'system.img')
        (tree / live_id_file(FOLDER)).write_text(LIVE_ID + '\n')
        build_secure_boot(keys, shim, tree, work, iso_uuid(stamp))
        build_bios_grub(tree / FOLDER / BIOS_GRUB_DIR, work)
        build_bios_eltorito(tree)
        (tree / 'boot/grub/grub.cfg').write_text(grub_cfg(FOLDER))
        (tree / 'boot/grub/loopback.cfg').write_text(loopback_cfg(FOLDER))
        subprocess.run(xorriso_args(a.out, tree, stamp), check=True, capture_output=True)
    finally:
        shutil.rmtree(work)
    print(f'{a.out}: {a.out.stat().st_size >> 20} MiB')


if __name__ == '__main__':
    main()
