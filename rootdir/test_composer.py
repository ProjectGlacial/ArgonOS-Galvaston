"""drm_hwcomposer's settings in the product (device.mk); the Android build cannot run here."""

import re
import unittest
from pathlib import Path

MK = (Path(__file__).parent.parent / "device.mk").read_text()


def vendor_properties():
    blocks = re.findall(r"PRODUCT_VENDOR_PROPERTIES \+=((?:.*\\\n)*.*)", MK)
    return dict(p.split("=", 1) for block in blocks for p in block.replace("\\", " ").split())


class ComposerTest(unittest.TestCase):
    # On a second monitor (AMD Renoir) the taskbar on an overlay plane vanished whenever the screen
    # stood still; with the GPU composing everything it stayed. Only the panel alone uses overlay
    # planes (#351). The cursor keeps its own plane.
    def test_overlay_planes_only_on_the_panel_alone(self):
        self.assertEqual(vendor_properties().get("ro.vendor.hwc.use_overlay_planes"), "panel")


if __name__ == "__main__":
    unittest.main()
