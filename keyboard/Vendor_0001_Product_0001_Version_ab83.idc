# AT Translated Set 2 keyboard when atkbd does not translate its scancodes (version ab83): the built-in keyboard of a
# ChromeOS laptop with an i8042 controller, such as the Dell Latitude 7410 Chromebook Enterprise (#448). An IDC of
# vendor, product and version comes before the one of vendor and product, so it repeats that file's line.
keyboard.orientationAware = 0
# Its backlight is the LED the Wilco EC driver registers (wilco_ec), which sits under the ACPI device of the EC and not
# under the keyboard, so the input reader does not find it by itself (as applesmc's, touch/idc/apple-kbd-backlight.idc).
# Pointing the keyboard at it lets Android's keyboard backlight keys change the brightness. A PC with this keyboard
# and no such LED has a path that does not exist, so there is no brightness file to write.
device.additionalSysfsLedsNode = /sys/class/leds/platform::kbd_backlight
