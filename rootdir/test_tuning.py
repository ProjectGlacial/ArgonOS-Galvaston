"""Memory and scheduling tuning on the Android side: init.pc.tuning.rc and fstab.zram."""

import unittest
from pathlib import Path

ROOT = Path(__file__).parent
DEVICE = ROOT.parent
RC = (ROOT / "init.pc.tuning.rc").read_text()
FSTAB = [line.split() for line in (ROOT / "fstab.zram.auto").read_text().splitlines()
         if line.strip() and not line.startswith("#")]
MK = (DEVICE / "device.mk").read_text()


def block(trigger):
    """The commands of the init block that starts with trigger."""
    return RC.split(trigger + "\n", 1)[1].split("\n\n", 1)[0].rstrip("\n")


class ZramTest(unittest.TestCase):
    def test_one_swap_on_zram0_at_half_the_ram(self):
        self.assertEqual(FSTAB, [["/dev/block/zram0", "none", "swap", "defaults", "zramsize=50%"]])

    def test_init_turns_it_on_from_the_installed_fstab(self):
        self.assertEqual(block("on post-fs-data").splitlines()[-1],
                         "    swapon_all /vendor/etc/fstab.zram.${persist.sys.pc.zram:-auto}")
        for mode in ("auto", "25", "50"):
            self.assertIn("rootdir/fstab.zram.%s:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.zram.%s" % (mode, mode), MK)

    def test_custom_goes_through_the_same_swapon_all(self):
        # A block with a property condition on post-fs-data never runs: init checks it before
        # load_persist_props (#326).
        self.assertNotIn("on post-fs-data &&", RC)
        self.assertEqual(RC.count("\n    swapon_all "), 1)
        self.assertIn('    write /data/vendor/fstab.zram.custom "/dev/block/zram0 none swap defaults '
                      'zramsize=${persist.sys.pc.zram_percent:-50}%"\n    swapon_all', RC)
        bp = (ROOT / "Android.bp").read_text()
        self.assertIn('installed_location: "etc/fstab.zram.custom"', bp)
        self.assertIn('symlink_target: "/data/vendor/fstab.zram.custom"', bp)
        self.assertIn("PRODUCT_PACKAGES += pc_fstab_zram_custom", MK)

    def test_vold_fstab_is_left_as_it_is(self):
        self.assertNotIn("zram", (ROOT / "fstab.pc").read_text())

    def test_zram0_is_a_swap_device_for_selinux(self):
        contexts = (DEVICE / "sepolicy/vendor/file_contexts").read_text()
        self.assertIn("/dev/block/zram0 u:object_r:swap_block_device:s0", contexts)

    def test_the_kernel_has_zram_built_in(self):
        self.assertIn("CONFIG_ZRAM=y\n", (DEVICE / "kernel/config.d/zram.config").read_text())


class TcpBbrTest(unittest.TestCase):
    def test_opt_in_and_back(self):
        self.assertEqual(block("on property:persist.vendor.pc.tcp_bbr=1"),
                         "    write /proc/sys/net/ipv4/tcp_congestion_control bbr")
        self.assertEqual(block("on property:persist.vendor.pc.tcp_bbr=0"),
                         "    write /proc/sys/net/ipv4/tcp_congestion_control cubic")

    def test_nothing_else_switches_it(self):
        self.assertEqual(RC.count("tcp_congestion_control bbr"), 1)

    def test_the_kernel_has_bbr_built_in(self):
        self.assertIn("CONFIG_TCP_CONG_BBR=y\n", (DEVICE / "kernel/config.d/bbr.config").read_text())


class SysctlTest(unittest.TestCase):
    def test_the_three_switches_are_off_at_boot(self):
        for knob in ("nmi_watchdog", "sched_schedstats", "sched_autogroup_enabled"):
            self.assertIn("on boot\n    write /proc/sys/kernel/%s 0\n" % knob, RC)

    def test_games_get_a_million_memory_maps(self):
        # Where Winds Meet ran out of the default 65530 maps (#465).
        self.assertIn("on boot\n    write /proc/sys/vm/max_map_count 1048576\n", RC)


class InstallTest(unittest.TestCase):
    def test_init_reads_it_beside_init_pc_rc(self):
        # init reads every .rc in /vendor/etc/init; init.pc.rc (in init/hw) stays as it is.
        self.assertIn("device/pc/pc_x86_64/rootdir/init.pc.tuning.rc:"
                      "$(TARGET_COPY_OUT_VENDOR)/etc/init/init.pc.tuning.rc", MK)


if __name__ == "__main__":
    unittest.main()
