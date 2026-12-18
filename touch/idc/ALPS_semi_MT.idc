# ALPS DualPoint touchpad (psmouse ALPS protocol over i8042), semi-MT versions V3, V3 Rushmore, V4 and V5,
# as in the Dell Latitude E6430 (#403). The kernel reports these axes with fuzz 0 and libgestures' jitter
# filters are off by default, so the pointer shook while a finger rested on the pad. A 1.0 box filter and the
# stationary wiggle filter hold it still. Installed from device.mk as Vendor_0002_Product_0008_Version_<proto>.
gestureProp.Box_Width = 1.0
gestureProp.Box_Height = 1.0
gestureProp.Stationary_Wiggle_Filter_Enabled = 1
gestureProp.Integrated_Touchpad = 1
