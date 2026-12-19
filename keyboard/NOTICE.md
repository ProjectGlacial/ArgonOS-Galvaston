# Keyboard notices

`60-keyboard.hwdb` is systemd's keyboard hardware database, copied unchanged from systemd v262.1
(`hwdb.d/60-keyboard.hwdb`, https://github.com/systemd/systemd). It is part of systemd and is licensed under the
GNU Lesser General Public License 2.1 or later (`LGPL-2.1.txt`); its header is kept as it is. It is installed as a
data file in `/vendor/etc/hwdb` and read by `pc-keymap`; nothing of systemd is linked into our code.

To update it, copy the file of a newer systemd release over it, unchanged, and change the version above.
